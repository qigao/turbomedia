#include "gateway.h"
#include "rtc_leg.h"
#include "trunk_tls.h"
#include "video_relay.h"
#include "rtp.h"
#include "turbo_rtp_packet.h"
#include "sip-message.h"
#include "turbo_sip_client.h"
#include "turbo_srtp.h"

#include <cnet/cnet.h>
#include <core/clock.h>
#include <core/fmt.h>
#include <core/platform.h>
#include <core/tlog.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
    SETUP_TIMEOUT_MS = 30000, RECEIVE_CREDITS = 8, UDP_SEND_CAPACITY = 16,
    UDP_STOP_TIMEOUT_MS = 2000, RTP_PORT_ATTEMPTS = 8, RTP_BYTES = 1500,
    SRTCP_TRAILER_BYTES = SRTP_AUTH_TAG_LEN + 4,
    SRTP_WIRE_BYTES = RTP_BYTES + SRTCP_TRAILER_BYTES,
    VIDEO_RTCP_BANDWIDTH_BYTES = 128000
};

enum call_stage { IDLE, INCOMING, NEGOTIATING_RTC, INVITING, ANSWERING, CONNECTED, ENDING };

typedef struct sip_media_security {
    srtp_session_t *session;
    uint32_t source_ssrc;
    int have_source;
} sip_media_security;

typedef struct sip_video_leg {
    cnet_datagram rtp_socket;
    cnet_datagram rtcp_socket;
    cnet_datagram_peer remote;
    sip_media_security security;
    void *rtp;
    uint64_t next_rtcp;
    uint32_t ssrc;
    uint32_t source_ssrc;
    unsigned send_failures;
    uint16_t sequence;
    uint16_t port;
    uint8_t payload_type;
    int have_source;
    int keyframe_pending;
} sip_video_leg;

typedef struct gateway_call {
    turbo_sip_call_t *sip_call;
    gateway_rtc_leg *rtc;
    cnet_datagram rtp_socket;
    cnet_datagram rtcp_socket;
    cnet_datagram_peer rtp_remote;
    cnet_datagram_peer rtcp_remote;
    uint16_t rtp_port;
    sip_media_security audio_security;
    sip_video_leg video;
    enum call_stage stage;
    uint64_t browser_id;
    uint64_t call_id;
    uint64_t deadline;
    int incoming;
    int hangup_pending;
    int sip_ended;
    int sip_code;
    int media_open;
    int media_error;
} gateway_call;

struct sip_gateway {
    gateway_config config;
    turbo_sip_client_t *client;
    cnet_datagram sip_socket;
    gateway_trunk_tls *tls;
    cnet_datagram_peer trunk;
    cnet_datagram_peer local;
    tstr sip_address;
    tstr contact;
    tstr target;
    uint16_t sip_port;
    uint64_t next_call_id;
    unsigned call_capacity;
    gateway_call calls[GATEWAY_MAX_CALLS];
    uint64_t sessions[GATEWAY_MAX_CALLS];
    gateway_call *preparing;
    int shutting_down;
    int io_error;
    unsigned udp_send_failures;
    unsigned sip_progress_errors;
};

static int ipv4(const char *address, cnet_datagram_peer *peer)
{
    if (!address)
        return 0;
    for (size_t i = 0; i < 4; ++i) {
        unsigned value = 0;
        unsigned digits = 0;
        while (*address >= '0' && *address <= '9' && digits < 3) {
            value = value * 10u + (unsigned)(*address++ - '0');
            ++digits;
        }
        if (!digits || value > 255 || *address != (i == 3 ? '\0' : '.'))
            return 0;
        peer->address[i] = (uint8_t)value;
        if (i != 3)
            ++address;
    }
    peer->family = CNET_DATAGRAM_ADDRESS_IPV4;
    return 1;
}

static int number_valid(const char *number)
{
    if (!number)
        return 0;
    size_t len = strlen(number);
    if (!len || len > 20u)
        return 0;
    if (*number == '+')
        ++number;
    return *number && number[strspn(number, "0123456789")] == '\0';
}

static int same_address(const cnet_datagram_peer *left, const cnet_datagram_peer *right)
{
    return left->family == right->family && memcmp(left->address, right->address, 4) == 0;
}

static int same_endpoint(const cnet_datagram_peer *left, const cnet_datagram_peer *right)
{
    return left->port == right->port && same_address(left, right);
}

static gateway_call *find_sip_call(sip_gateway *gateway, const turbo_sip_call_t *sip_call)
{
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        if (gateway->calls[i].sip_call == sip_call)
            return &gateway->calls[i];
    return NULL;
}

static gateway_call *find_browser_call(sip_gateway *gateway, uint64_t browser_id)
{
    if (!browser_id)
        return NULL;
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        if (gateway->calls[i].browser_id == browser_id)
            return &gateway->calls[i];
    return NULL;
}

static gateway_call *free_call(sip_gateway *gateway)
{
    if (gateway->shutting_down || gateway->next_call_id == UINT64_MAX)
        return NULL;
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        if (gateway->calls[i].stage == IDLE && !gateway->calls[i].media_error)
            return &gateway->calls[i];
    return NULL;
}

static uint64_t idle_browser(sip_gateway *gateway)
{
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i)
        if (gateway->sessions[i] && !find_browser_call(gateway, gateway->sessions[i]))
            return gateway->sessions[i];
    return 0;
}

static int browser_available(const sip_gateway *gateway, uint64_t browser_id)
{
    if (!browser_id)
        return 0;
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i)
        if (gateway->sessions[i] == browser_id)
            return 1;
    return 0;
}

static void emit(sip_gateway *gateway, const gateway_call *call, gateway_event_type type,
                 int sip_code, tstr sdp)
{
    if (!call->browser_id)
        return;
    gateway_event event = {
        .type = type, .browser_id = call->browser_id, .call_id = call->call_id, .sip_code = sip_code,
        .sdp = vstr_from_buf(sdp, sdp ? tstr_len(sdp) : 0u)
    };
    if (type == GATEWAY_INCOMING) {
        turbo_sip_caller_id_t caller;
        if (turbo_sip_call_caller_id(call->sip_call, gateway->tls != NULL, &caller) == 0) {
            event.caller_number = caller.number;
            event.caller_name = caller.name;
            event.caller_restricted = caller.restricted;
        }
    }
    gateway->config.event(gateway->config.user, &event);
}

static int copy_string(char *out, size_t capacity, const char *value)
{
    const size_t size = strlen(value) + 1u;
    if (size > capacity)
        return -E2BIG;
    memcpy(out, value, size);
    return 0;
}

static int request_via(void *user, const char *destination, char protocol[16],
                       char local[128], char dns[128])
{
    sip_gateway *gateway = user;
    (void)destination;
    memcpy(protocol, gateway->tls ? "TLS" : "UDP", sizeof("UDP"));
    int status = copy_string(local, 128, gateway->sip_address);
    return status ? status : copy_string(dns, 128, gateway->sip_address);
}

static int request_send(void *user, const void *data, size_t bytes)
{
    sip_gateway *gateway = user;
    if (gateway->tls)
        return gateway_trunk_tls_send(gateway->tls, 0, data, bytes);
    return cnet_datagram_send(&gateway->sip_socket, &gateway->trunk, data, bytes, 0);
}

static int reply_stream(void *user, uint64_t route, const void *data, size_t bytes)
{
    sip_gateway *gateway = user;
    return gateway_trunk_tls_send(gateway->tls, route, data, bytes);
}

static int reply_send(void *user, const vstr *protocol, const vstr *sent_by,
                      const vstr *received, int rport, const void *data, int bytes)
{
    /* Replies stay on the UDP trunk on which the request was admitted. */
    (void)protocol;
    (void)sent_by;
    (void)received;
    (void)rport;
    if (((sip_gateway *)user)->tls)
        return -EPROTO;
    if (bytes <= 0)
        return -EINVAL;
    return request_send(user, data, (size_t)bytes);
}

static int prepare_media(void *user, turbo_sip_call_t *sip_call, int offerer, sdp_media_t *local)
{
    sip_gateway *gateway = user;
    gateway_call *call = offerer ? gateway->preparing : find_sip_call(gateway, sip_call);
    if (!call)
        return -ENOENT;
    local->port = call->rtp_port;
    local->rtcp_mux = 0;
    return copy_string(local->connection_addr, sizeof(local->connection_addr),
                       gateway->config.sip_host);
}

static const char *trunk_media_profile(const sip_gateway *gateway)
{
    return gateway->config.require_sdes ? "RTP/SAVP" : "RTP/AVP";
}

static int install_media_keys(void *user, turbo_sip_call_t *sip_call, sdp_media_type_t media,
                              const uint8_t *local, const uint8_t *remote)
{
    gateway_call *call = find_sip_call(user, sip_call);
    if (!call || (media != SDP_MEDIA_AUDIO && media != SDP_MEDIA_VIDEO)) return -EINVAL;
    sip_media_security *security = media == SDP_MEDIA_AUDIO ? &call->audio_security : &call->video.security;
    if (security->session) return -EINVAL;
    security->session = srtp_session_create_keyed(SRTP_PROFILE_AES128_CM_SHA1_80,
                                                  local, remote, TURBO_SIP_SDES_KEY_BYTES);
    return security->session ? 0 : -EIO;
}

static int send_trunk_media(const sip_media_security *security, cnet_datagram *socket,
                            const cnet_datagram_peer *peer, int rtcp, const void *packet, size_t bytes)
{
    if (!security->session) return cnet_datagram_send(socket, peer, packet, bytes, 0);
    _Alignas(uint32_t) uint8_t wire[SRTP_WIRE_BYTES];
    if (bytes > RTP_BYTES) return -E2BIG;
    memcpy(wire, packet, bytes);
    int status = rtcp ? turbo_srtcp_protect(security->session, wire, &bytes, sizeof(wire)) :
                        turbo_srtp_protect(security->session, wire, &bytes, sizeof(wire));
    return status ? -EIO : cnet_datagram_send(socket, peer, wire, bytes, 0);
}

/* Reject mismatched SSRCs before libsrtp can allocate another stream. SRTCP
 * follows the RTP source and carries the encrypted bit in its packet index. */
static int receive_trunk_media(sip_media_security *security, int rtcp, cnet_receive_view *view,
                               uint8_t wire[SRTP_WIRE_BYTES])
{
    if (!security->session) return 1;
    const uint8_t *packet = view->data;
    const size_t trailer = rtcp ? SRTCP_TRAILER_BYTES : SRTP_AUTH_TAG_LEN;
    if (view->size < (rtcp ? 8u : RTP_HEADER_SIZE) + trailer || view->size > RTP_BYTES + trailer ||
        (packet[0] >> 6) != 2u ||
        (rtcp && (!security->have_source || !(packet[view->size - trailer] & 0x80u))))
        return 0;
    const uint8_t *source = packet + (rtcp ? 4u : 8u);
    const uint32_t ssrc = (uint32_t)source[0] << 24 | (uint32_t)source[1] << 16 |
                          (uint32_t)source[2] << 8 | source[3];
    if (security->have_source && security->source_ssrc != ssrc) return 0;
    size_t size = view->size;
    memcpy(wire, packet, size);
    int status = rtcp ? turbo_srtcp_unprotect(security->session, wire, &size) :
                        turbo_srtp_unprotect(security->session, wire, &size);
    if (status) return 0;
    security->source_ssrc = ssrc;
    security->have_source = 1;
    view->data = wire;
    view->size = size;
    return 1;
}

static int start_media(void *user, turbo_sip_call_t *sip_call,
                       const sdp_media_t *local, const sdp_media_t *remote)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    cnet_datagram_peer rtp = { .port = remote->port };
    (void)local;
    if (!call || call->media_error || call->stage == ENDING)
        return -ENOTCONN;
    if (!rtp.port || rtp.port == UINT16_MAX || remote->rtcp_mux ||
        strcmp(remote->protocol, trunk_media_profile(gateway)) != 0 ||
        (gateway->config.require_sdes && !call->audio_security.session) ||
        remote->direction != SDP_DIRECTION_SENDRECV ||
        !ipv4(remote->connection_addr, &rtp) || !same_address(&rtp, &gateway->trunk)) {
        TLOG_WARN("SIP gateway rejected SDP outside the configured RTP profile");
        return -EPROTO;
    }
    call->rtp_remote = rtp;
    call->rtcp_remote = rtp;
    ++call->rtcp_remote.port;
    call->media_open = 1;
    return 0;
}

static int prepare_video(void *user, turbo_sip_call_t *sip_call, int offerer,
                         const sdp_media_t *remote, sdp_media_t *local)
{
    sip_gateway *gateway = user;
    gateway_call *call = offerer ? gateway->preparing : find_sip_call(gateway, sip_call);
    if (!call) return -ENOENT;
    if (!gateway_rtc_has_video(call->rtc)) return 0;
    sdp_codec_t codec = gateway_h264_codec;
    if (!offerer) {
        const sdp_codec_t *offered = gateway_video_codec(remote);
        if (!offered || remote->rtcp_mux || strcmp(remote->protocol, trunk_media_profile(gateway)) != 0)
            return -ENOTSUP;
        codec.payload_type = offered->payload_type;
    }
    local->port = call->video.port;
    local->rtcp_mux = 0;
    int status = copy_string(local->connection_addr, sizeof(local->connection_addr),
                             gateway->config.sip_host);
    if (status) return status;
    return sdp_media_add_codec(local, &codec) == 0 ? 0 : -EINVAL;
}

static int apply_video(void *user, turbo_sip_call_t *sip_call,
                       const sdp_media_t *local, const sdp_media_t *remote)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    if (!call || call->video.rtp) return -EINVAL;
    const sdp_codec_t *offered = gateway_video_codec(local);
    const sdp_codec_t *selected = gateway_video_codec(remote);
    cnet_datagram_peer peer = {.port = remote->port};
    if (!offered || !selected || selected->payload_type != offered->payload_type ||
        remote->rtcp_mux || remote->port == UINT16_MAX ||
        strcmp(remote->protocol, trunk_media_profile(gateway)) != 0 ||
        (gateway->config.require_sdes && !call->video.security.session) ||
        !ipv4(remote->connection_addr, &peer) || !same_address(&peer, &gateway->trunk))
        return -ENOTSUP;

    uint32_t identity[2];
    if (secure_random(identity, sizeof(identity)) != 0) return -EIO;
    const uint32_t ssrc = identity[0] ? identity[0] : 1u;
    sip_video_leg *video = &call->video;
    video->rtp = rtp_create(NULL, NULL, ssrc, 0, gateway_h264_codec.clock_rate,
                            VIDEO_RTCP_BANDWIDTH_BYTES, 1);
    if (!video->rtp) return -ENOMEM;
    if (rtp_set_info(video->rtp, gateway->sip_address, "TurboMedia") != 0) {
        rtp_destroy(video->rtp);
        video->rtp = NULL;
        return -ENOMEM;
    }
    video->remote = peer;
    video->payload_type = (uint8_t)selected->payload_type;
    video->ssrc = ssrc;
    video->sequence = (uint16_t)identity[1];
    video->have_source = 0;
    video->keyframe_pending = 0;
    video->next_rtcp = monotonic_ms() + (uint64_t)rtp_rtcp_interval(video->rtp);
    return 0;
}

static void receive_video(gateway_call *call, int rtcp, const cnet_datagram_peer *source,
                          cnet_receive_view packet_view)
{
    sip_video_leg *video = &call->video;
    if (call->stage != CONNECTED || !video->rtp || !same_address(source, &video->remote) ||
        source->port != (unsigned)video->remote.port + (unsigned)rtcp)
        return;
    _Alignas(uint32_t) uint8_t wire[SRTP_WIRE_BYTES];
    if (!receive_trunk_media(&video->security, rtcp, &packet_view, wire)) return;
    const cnet_receive_view *view = &packet_view;
    if (rtcp) {
        /* Feed only the first SR/RR from the admitted RTP source. Its
         * reports can update timing without admitting other participants. */
        const uint8_t *data = view->data;
        if (!video->have_source || view->size < 8u || (data[0] >> 6) != 2u ||
            (data[1] != RTCP_SR && data[1] != RTCP_RR))
            return;
        const uint32_t ssrc = (uint32_t)data[4] << 24 | (uint32_t)data[5] << 16 |
                              (uint32_t)data[6] << 8 | data[7];
        const size_t bytes = (((size_t)data[2] << 8 | data[3]) + 1u) * 4u;
        const size_t minimum = (data[1] == RTCP_SR ? 28u : 8u) + (data[0] & 0x1fu) * 24u;
        if (ssrc != video->source_ssrc || bytes < minimum || bytes > view->size)
            return;
        if ((data[0] & 0x20u) && (!data[bytes - 1u] || data[bytes - 1u] > bytes - minimum))
            return;
        (void)rtp_onreceived_rtcp(video->rtp, data, (int)bytes);
        return;
    }
    rtp_packet_t packet;
    if (view->size > GATEWAY_VIDEO_PACKET_BYTES || rtp_packet_parse(&packet, view->data, view->size) != 0 ||
        packet.header.payload_type != video->payload_type || !packet.payload_len ||
        packet.header.ssrc == video->ssrc ||
        (video->have_source && video->source_ssrc != packet.header.ssrc))
        return;
    video->source_ssrc = packet.header.ssrc;
    video->have_source = 1;
    if (rtp_onreceived(video->rtp, view->data, (int)view->size) >= 0)
        gateway_rtc_push_video(call->rtc, view->data, view->size, video->payload_type);
}

static void send_video(gateway_call *call, uint64_t now)
{
    sip_video_leg *video = &call->video;
    if (!video->rtp) return;
    const gateway_video_frame *frame = gateway_rtc_take_video(call->rtc);
    if (frame) {
        unsigned i = 0;
        for (; i < frame->count; ++i) {
            const gateway_video_packet *packet = &frame->packets[i];
            rtp_packet_t parsed, outgoing;
            uint8_t wire[GATEWAY_VIDEO_PACKET_BYTES];
            if (rtp_packet_parse(&parsed, packet->wire, packet->size) != 0) break;
            int bytes = rtp_packet_build(&outgoing, video->payload_type, video->sequence++,
                                          parsed.header.timestamp, video->ssrc, parsed.header.marker,
                                          parsed.payload, parsed.payload_len, wire, sizeof(wire));
            if (bytes <= 0 || send_trunk_media(&video->security, &video->rtp_socket, &video->remote,
                                               0, wire, (size_t)bytes) != SALTS_OK)
                break;
            (void)rtp_onsend(video->rtp, wire, bytes);
        }
        if (i < frame->count)
            ++video->send_failures;
        gateway_rtc_release_video(call->rtc);
    }
    if (gateway_rtc_take_keyframe_request(call->rtc))
        video->keyframe_pending = 1;
    const int send_pli = video->keyframe_pending && video->have_source;
    if (send_pli || now >= video->next_rtcp) {
        uint8_t report[GATEWAY_VIDEO_PACKET_BYTES];
        int bytes = rtp_rtcp_report(video->rtp, report, sizeof(report));
        if (bytes > 0 && send_pli && bytes + 12 <= (int)sizeof(report)) {
            const rtcp_psfb_t feedback = { .media = video->source_ssrc };
            const int pli_bytes = rtp_rtcp_psfb(video->rtp, report + bytes,
                                                (int)sizeof(report) - bytes,
                                                RTCP_PSFB_PLI, &feedback);
            if (pli_bytes > 0)
                bytes += pli_bytes;
            video->keyframe_pending = 0;
        }
        cnet_datagram_peer peer = video->remote;
        ++peer.port;
        if (bytes > 0)
            (void)send_trunk_media(&video->security, &video->rtcp_socket, &peer, 1, report, (size_t)bytes);
        video->next_rtcp = now + (uint64_t)rtp_rtcp_interval(video->rtp);
    }
}

static int send_media(void *user, turbo_sip_call_t *sip_call, turbo_sip_packet_kind_t kind,
                      const void *packet, size_t bytes)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    if (!call || !call->media_open)
        return -ENOTCONN;
    if (kind == TURBO_SIP_RTP)
        return send_trunk_media(&call->audio_security, &call->rtp_socket, &call->rtp_remote, 0, packet, bytes);
    return send_trunk_media(&call->audio_security, &call->rtcp_socket, &call->rtcp_remote, 1, packet, bytes);
}

static void close_media(void *user, turbo_sip_call_t *sip_call)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    if (call) {
        call->media_open = 0;
        srtp_session_destroy(call->audio_security.session);
        srtp_session_destroy(call->video.security.session);
        call->audio_security = (sip_media_security){0};
        call->video.security = (sip_media_security){0};
        if (call->video.rtp) {
            rtp_destroy(call->video.rtp);
            call->video.rtp = NULL;
        }
        call->video.keyframe_pending = 0;
    }
}

static void receive_pcm(void *user, turbo_sip_call_t *sip_call, const int16_t *samples, size_t count)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    if (call && call->stage == CONNECTED)
        gateway_rtc_push_pcm(call->rtc, samples, count);
}

static void receive_dtmf(void *user, turbo_sip_call_t *sip_call, char digit)
{
    sip_gateway *gateway = user;
    gateway_call *call = find_sip_call(gateway, sip_call);
    if (!call || call->stage != CONNECTED)
        return;
    if (!call->browser_id) {
        gateway_rtc_desk_digit(call->rtc, digit);
        return;
    }
    const gateway_event event = {
        .type = GATEWAY_DTMF, .browser_id = call->browser_id, .call_id = call->call_id, .digit = digit
    };
    gateway->config.event(gateway->config.user, &event);
}

static void end_call(gateway_call *call, int sip_code)
{
    if (call->stage == IDLE || call->stage == ENDING)
        return;
    if (sip_code)
        call->sip_code = sip_code;
    call->stage = ENDING;
    call->media_open = 0;
    call->hangup_pending = call->sip_call && !call->sip_ended;
    gateway_rtc_stop(call->rtc);
}

static int admit_incoming(void *user, vstr number)
{
    sip_gateway *gateway = user;
    if (!vstr_eq(number, vstr_from_cstr(gateway->config.did)))
        return 404;
    if (!free_call(gateway))
        return 503;
    return gateway->config.desk.room || idle_browser(gateway) ? 0 : 480;
}

static void sip_event(void *user, const turbo_sip_event_t *event)
{
    sip_gateway *gateway = user;
    if (event->type != TURBO_SIP_CALL_CHANGED)
        return;
    if (event->call_state == TURBO_SIP_CALL_INCOMING) {
        /* admit_incoming and this event run on the same owner. No other
         * operation can take the call or browser slot between them. */
        gateway_call *call = free_call(gateway);
        const int desk = gateway->config.desk.room != NULL;
        const uint64_t browser_id = desk ? 0 : idle_browser(gateway);
        if (!call || (!desk && !browser_id)) {
            TLOG_ERROR("SIP gateway incoming call arrived without an available slot");
            return;
        }
        call->browser_id = browser_id;
        call->sip_call = event->call;
        call->call_id = ++gateway->next_call_id;
        call->incoming = 1;
        call->stage = INCOMING;
        call->deadline = monotonic_ms() + SETUP_TIMEOUT_MS;
        if (desk) {
            turbo_sip_caller_id_t caller = {0};
            if (gateway->config.desk.caller_lookup &&
                turbo_sip_call_caller_id(call->sip_call, gateway->tls != NULL, &caller) != 0) {
                end_call(call, 500);
                return;
            }
            call->rtc = gateway_rtc_start_desk(&gateway->config.desk, (unsigned)(call - gateway->calls),
                                                caller.restricted ? (vstr){0} : caller.number);
            if (call->rtc)
                call->stage = NEGOTIATING_RTC;
            else
                end_call(call, 500);
        } else {
            emit(gateway, call, GATEWAY_INCOMING, event->sip_code, NULL);
        }
        return;
    }
    gateway_call *call = find_sip_call(gateway, event->call);
    if (!call)
        return;
    if (event->error)
        TLOG_WARNF("SIP gateway call {} SIP status {} failed with {}", call->call_id,
                   event->sip_code, event->error);
    if (event->call_state == TURBO_SIP_CALL_ENDED) {
        call->sip_ended = 1;
        end_call(call, event->sip_code);
    } else if (event->call_state == TURBO_SIP_CALL_ENDING && event->error) {
        end_call(call, 488);
    } else if (call->stage != ENDING && event->call_state == TURBO_SIP_CALL_ACTIVE) {
        call->stage = CONNECTED;
        gateway_rtc_enable_media(call->rtc);
        emit(gateway, call, GATEWAY_CONNECTED, event->sip_code, NULL);
    } else if (call->stage == INVITING && event->call_state == TURBO_SIP_CALL_RINGING) {
        emit(gateway, call, GATEWAY_RINGING, event->sip_code, NULL);
    }
}

static void receive_datagram(void *user, cnet_datagram *socket, const cnet_datagram_peer *peer,
                             const cnet_receive_view *view)
{
    sip_gateway *gateway = user;
    const int rearm = cnet_datagram_receive(socket, 1);
    if (socket == &gateway->sip_socket) {
        if (rearm != SALTS_OK)
            gateway->io_error = 1;
        if (same_endpoint(peer, &gateway->trunk))
            (void)turbo_sip_client_input(gateway->client, view->data, view->size,
                                         gateway->config.trunk_host, peer->port);
        return;
    }
    for (unsigned i = 0; i < gateway->call_capacity; ++i) {
        gateway_call *call = &gateway->calls[i];
        if (socket == &call->video.rtp_socket || socket == &call->video.rtcp_socket) {
            if (rearm != SALTS_OK)
                call->media_error = 1;
            if (!call->media_error)
                receive_video(call, socket == &call->video.rtcp_socket, peer, *view);
            break;
        }
        const int rtcp = socket == &call->rtcp_socket;
        if (!rtcp && socket != &call->rtp_socket)
            continue;
        if (rearm != SALTS_OK)
            call->media_error = 1;
        if (!call->media_error && call->stage == CONNECTED && call->media_open &&
            same_endpoint(peer, rtcp ? &call->rtcp_remote : &call->rtp_remote)) {
            _Alignas(uint32_t) uint8_t wire[SRTP_WIRE_BYTES];
            cnet_receive_view media = *view;
            if (receive_trunk_media(&call->audio_security, rtcp, &media, wire))
                (void)turbo_sip_call_input_media(call->sip_call, rtcp ? TURBO_SIP_RTCP : TURBO_SIP_RTP,
                                                 media.data, media.size);
        }
        break;
    }
}

static void datagram_sent(void *user, cnet_datagram *socket, const cnet_datagram_peer *peer,
                          size_t size, int status, uint64_t tag)
{
    sip_gateway *gateway = user;
    (void)socket;
    (void)peer;
    (void)size;
    (void)tag;
    if (status != SALTS_OK)
        ++gateway->udp_send_failures;
}

static native_io_backend_kind gateway_backend(void)
{
#if defined(_WIN32)
    return NATIVE_IO_BACKEND_IOCP;
#else
    return NATIVE_IO_BACKEND_EPOLL;
#endif
}

static int open_socket(sip_gateway *gateway, cnet_datagram *socket, uint16_t port, size_t bytes,
                       unsigned send_capacity)
{
    cnet_datagram_config config = CNET_DATAGRAM_CONFIG_INIT;
    config.backend = gateway_backend();
    config.host = gateway->config.sip_host;
    config.port = port;
    config.send_capacity = send_capacity;
    config.request_capacity = send_capacity + RECEIVE_CREDITS;
    config.completion_batch_capacity = config.request_capacity;
    config.max_datagram_bytes = bytes;
    config.receive_buffer_bytes = bytes;
    config.observer.on_receive = receive_datagram;
    config.observer.on_send = datagram_sent;
    config.observer.user = gateway;
    int status = cnet_datagram_init(socket, &config);
    return status != SALTS_OK ? status : cnet_datagram_receive(socket, RECEIVE_CREDITS);
}

static int close_socket(cnet_datagram *socket)
{
    if (!socket->impl)
        return 0;
    int status = cnet_datagram_stop(socket, UDP_STOP_TIMEOUT_MS);
    if (status == SALTS_OK)
        status = cnet_datagram_destroy(socket);
    return status;
}

static int open_media_sockets(sip_gateway *gateway, cnet_datagram *rtp_socket,
                              cnet_datagram *rtcp_socket, uint16_t port, uint16_t *rtp_port,
                              unsigned send_capacity)
{
    const unsigned attempts = port ? 1u : RTP_PORT_ATTEMPTS;
    const size_t capacity = gateway->config.require_sdes ? SRTP_WIRE_BYTES : RTP_BYTES;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (open_socket(gateway, rtp_socket, port, capacity, send_capacity) == SALTS_OK &&
            cnet_datagram_port(rtp_socket, rtp_port) == SALTS_OK && *rtp_port < UINT16_MAX &&
            open_socket(gateway, rtcp_socket, (uint16_t)(*rtp_port + 1u),
                        capacity, UDP_SEND_CAPACITY) == SALTS_OK)
            return 0;
        int rtp_status = close_socket(rtp_socket);
        int rtcp_status = close_socket(rtcp_socket);
        if (rtp_status || rtcp_status)
            break;
    }
    return -EADDRINUSE;
}

sip_gateway *gateway_create(const gateway_config *config)
{
    if (!config || !config->event || !config->trunk_port ||
        (config->trunk_codec != GATEWAY_TRUNK_PCMU && config->trunk_codec != GATEWAY_TRUNK_PCMA) ||
        !number_valid(config->did) || !number_valid(config->dial_number))
        return NULL;
    const unsigned capacity = config->call_capacity ? config->call_capacity : 1u;
    const unsigned ports_per_call = config->enable_video ? 4u : 2u;
    if (capacity > GATEWAY_MAX_CALLS || !gateway_desk_config_valid(&config->desk, capacity) ||
        (unsigned)config->rtp_port + ports_per_call * capacity - 1u > UINT16_MAX)
        return NULL;
    sip_gateway *gateway = calloc(1, sizeof(*gateway));
    if (!gateway)
        return NULL;
    gateway->config = *config;
    gateway->call_capacity = capacity;
    if (!ipv4(config->trunk_host, &gateway->trunk) || !ipv4(config->sip_host, &gateway->local) ||
        !gateway->trunk.address[0] || gateway->trunk.address[0] >= 224 ||
        !gateway->local.address[0] || gateway->local.address[0] >= 224)
        goto fail;
    gateway->trunk.port = config->trunk_port;
    const gateway_trunk_tls_config *tls = &config->trunk_tls;
    if (tls->cert || tls->key || tls->ca || tls->peer_name || tls->peer_sha256 || tls->version) {
        gateway->tls = gateway_trunk_tls_open(config, &gateway->trunk, gateway_backend(), &gateway->sip_port);
        if (!gateway->tls)
            goto fail;
    } else if (config->require_sdes) {
        TLOG_ERROR("SIP trunk SDES requires authenticated TLS credentials");
        goto fail;
    } else if (open_socket(gateway, &gateway->sip_socket, config->sip_port, SIP_DATAGRAM_MAX_BYTES,
                           UDP_SEND_CAPACITY) != SALTS_OK ||
               cnet_datagram_port(&gateway->sip_socket, &gateway->sip_port) != SALTS_OK) {
        goto fail;
    }
    for (unsigned i = 0; i < gateway->call_capacity; ++i) {
        gateway_call *call = &gateway->calls[i];
        uint16_t port = config->rtp_port ? (uint16_t)(config->rtp_port + ports_per_call * i) : 0;
        if (open_media_sockets(gateway, &call->rtp_socket, &call->rtcp_socket, port, &call->rtp_port,
                               UDP_SEND_CAPACITY) != 0)
            goto fail;
        if (config->enable_video &&
            open_media_sockets(gateway, &call->video.rtp_socket, &call->video.rtcp_socket,
                               port ? (uint16_t)(port + 2u) : 0, &call->video.port,
                               GATEWAY_VIDEO_FRAME_PACKETS) != 0)
            goto fail;
    }

    gateway->sip_address = tstr_format("{}:{}", config->sip_host, (unsigned)gateway->sip_port);
    const char *scheme = gateway->tls ? "sips" : "sip";
    gateway->contact = tstr_format("{}:{}@{}:{}", scheme, config->did, config->sip_host,
                                   (unsigned)gateway->sip_port);
    gateway->target = tstr_format("{}:{}@{}:{}", scheme, config->dial_number, config->trunk_host,
                                  (unsigned)config->trunk_port);
    if (!gateway->sip_address || !gateway->contact || !gateway->target)
        goto fail;

    const turbo_sip_client_config_t client_config = {
        .address_of_record = gateway->contact, .contact = gateway->contact,
        .audio_codec = config->trunk_codec == GATEWAY_TRUNK_PCMA ? "pcma" : "pcmu",
        .signaling = {.request = {request_via, request_send}, .reply = reply_send, .context = gateway},
        .media = {.prepare = prepare_media, .start = start_media, .send = send_media,
                  .close = close_media, .context = gateway},
        .on_event = sip_event, .on_pcm = receive_pcm, .context = gateway
    };
    gateway->client = turbo_sip_client_create(&client_config);
    if (!gateway->client || turbo_sip_client_poll(gateway->client, monotonic_ms()) != 0 ||
        turbo_sip_client_set_call_policy(gateway->client, capacity, admit_incoming) != 0 ||
        turbo_sip_client_set_dtmf_handler(gateway->client, receive_dtmf) != 0)
        goto fail;
    if (gateway->tls && turbo_sip_client_set_stream_reply(gateway->client, reply_stream))
        goto fail;
    if (config->require_sdes && turbo_sip_client_require_sdes(gateway->client, install_media_keys) != 0)
        goto fail;
    if (config->enable_video) {
        const turbo_sip_video_t video = {.prepare = prepare_video, .apply = apply_video};
        if (turbo_sip_client_set_video(gateway->client, &video) != 0)
            goto fail;
    }
    return gateway;

fail:
    if (gateway_destroy(gateway) != 0)
        TLOG_ERROR("SIP gateway transport cleanup did not settle");
    return NULL;
}

uint16_t gateway_sip_port(const sip_gateway *gateway)
{
    return gateway->sip_port;
}

static void progress_call(sip_gateway *gateway, gateway_call *call, uint64_t now)
{
    if (call->stage == IDLE)
        return;
    if (call->media_error)
        end_call(call, 500);
    if (gateway_rtc_desk_finished(call->rtc))
        end_call(call, call->stage == CONNECTED ? 0 : 503);
    else if (gateway_rtc_ended(call->rtc))
        end_call(call, 488);
    if (call->stage != CONNECTED && now >= call->deadline)
        end_call(call, 408);
    if (call->stage == NEGOTIATING_RTC) {
        tstr answer = gateway_rtc_take_answer(call->rtc);
        if (answer) {
            emit(gateway, call, GATEWAY_ANSWER, 0, answer);
            tstr_free(answer);
        }
        if (gateway_rtc_ready(call->rtc)) {
            call->stage = call->incoming ? ANSWERING : INVITING;
            int status;
            if (call->incoming) {
                status = turbo_sip_call_answer(call->sip_call);
            } else {
                gateway->preparing = call;
                status = turbo_sip_client_dial(gateway->client, gateway->target, &call->sip_call);
                gateway->preparing = NULL;
            }
            if (status)
                end_call(call, 500);
        }
    }
    if (call->stage == CONNECTED) {
        int16_t pcm[GATEWAY_PCM_SAMPLES];
        if (gateway_rtc_pop_pcm(call->rtc, pcm))
            (void)turbo_sip_call_send_pcm(call->sip_call, pcm, GATEWAY_PCM_SAMPLES);
        send_video(call, now);
    }
    if (call->stage != ENDING)
        return;
    if (call->hangup_pending && !call->sip_ended) {
        int status = turbo_sip_call_hangup(call->sip_call);
        if (status == 0 || status == -EALREADY)
            call->hangup_pending = 0;
    }
    if (call->sip_ended && turbo_sip_call_release(call->sip_call) == 0) {
        call->sip_call = NULL;
        call->sip_ended = 0;
        call->hangup_pending = 0;
    }
    if (gateway_rtc_ended(call->rtc)) {
        unsigned drops = gateway_rtc_drops(call->rtc);
        if (drops)
            TLOG_INFOF("SIP gateway call {} dropped {} PCM frames", call->call_id, drops);
        const unsigned video_drops = gateway_rtc_video_drops(call->rtc) + call->video.send_failures;
        if (video_drops)
            TLOG_INFOF("SIP gateway call {} dropped {} video frames", call->call_id, video_drops);
        call->video.send_failures = 0;
        gateway_rtc_destroy(call->rtc);
        call->rtc = NULL;
    }
    if (!call->sip_call && !call->rtc) {
        emit(gateway, call, GATEWAY_ENDED, call->sip_code, NULL);
        call->stage = IDLE;
        call->sip_code = 0;
        call->incoming = 0;
        call->call_id = 0;
        call->browser_id = 0;
    }
}

int gateway_poll(sip_gateway *gateway)
{
    size_t events = 0;
    const uint64_t now = monotonic_ms();
    if (turbo_sip_client_poll(gateway->client, now) != 0)
        ++gateway->sip_progress_errors;
    const int sip_status = gateway->tls ? gateway_trunk_tls_poll(gateway->tls, gateway->client) :
        cnet_datagram_poll(&gateway->sip_socket, 0, &events);
    if (sip_status != SALTS_OK || gateway->io_error)
        return -EIO;
    for (unsigned i = 0; i < gateway->call_capacity; ++i) {
        gateway_call *call = &gateway->calls[i];
        if (!call->media_error) {
            const int rtp_status = cnet_datagram_poll(&call->rtp_socket, 0, &events);
            const int rtcp_status = cnet_datagram_poll(&call->rtcp_socket, 0, &events);
            if (rtp_status != SALTS_OK || rtcp_status != SALTS_OK || call->media_error ||
                (gateway->config.enable_video &&
                 (cnet_datagram_poll(&call->video.rtp_socket, 0, &events) != SALTS_OK ||
                  cnet_datagram_poll(&call->video.rtcp_socket, 0, &events) != SALTS_OK))) {
                call->media_error = 1;
                TLOG_ERRORF("SIP gateway RTP port {} is unavailable", (unsigned)call->rtp_port);
            }
        }
        progress_call(gateway, call, now);
    }
    return 0;
}

int gateway_set_session(sip_gateway *gateway, uint64_t browser_id, int available)
{
    if (!browser_id)
        return -EINVAL;
    int free_slot = -1;
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i) {
        if (gateway->sessions[i] == browser_id) {
            if (!available) {
                gateway->sessions[i] = 0;
                gateway_call *call = find_browser_call(gateway, browser_id);
                if (call)
                    end_call(call, 0);
            }
            return 0;
        }
        if (!gateway->sessions[i] && free_slot < 0)
            free_slot = (int)i;
    }
    if (!available)
        return 0;
    if (gateway->shutting_down || free_slot < 0)
        return -EBUSY;
    gateway->sessions[free_slot] = browser_id;
    return 0;
}

int gateway_dial(sip_gateway *gateway, uint64_t browser_id, vstr number, vstr offer, uint64_t *call_id)
{
    if (!call_id || !number.data ||
        !vstr_eq(number, vstr_from_cstr(gateway->config.dial_number)))
        return -EACCES;
    if (gateway->tls && !gateway_trunk_tls_ready(gateway->tls))
        return -EAGAIN;
    gateway_call *call = free_call(gateway);
    if (!call || !browser_available(gateway, browser_id) || find_browser_call(gateway, browser_id))
        return -EBUSY;
    call->rtc = gateway_rtc_start(offer, gateway->local.address[0] == 127,
                                  gateway->config.stun_server, gateway->config.turn_server,
                                  gateway->config.enable_video);
    if (!call->rtc)
        return -EINVAL;
    call->stage = NEGOTIATING_RTC;
    call->browser_id = browser_id;
    call->call_id = ++gateway->next_call_id;
    call->deadline = monotonic_ms() + SETUP_TIMEOUT_MS;
    *call_id = call->call_id;
    return 0;
}

int gateway_accept(sip_gateway *gateway, uint64_t browser_id, uint64_t id, vstr offer)
{
    gateway_call *call = find_browser_call(gateway, browser_id);
    if (!call || call->stage != INCOMING || id != call->call_id || gateway->shutting_down)
        return -EINVAL;
    call->rtc = gateway_rtc_start(offer, gateway->local.address[0] == 127,
                                  gateway->config.stun_server, gateway->config.turn_server,
                                  gateway->config.enable_video);
    if (!call->rtc)
        return -EINVAL;
    call->stage = NEGOTIATING_RTC;
    return 0;
}

int gateway_hangup(sip_gateway *gateway, uint64_t browser_id, uint64_t id)
{
    gateway_call *call = find_browser_call(gateway, browser_id);
    if (!call || id != call->call_id)
        return -ENOENT;
    end_call(call, 0);
    return 0;
}

int gateway_dtmf(sip_gateway *gateway, uint64_t browser_id, uint64_t id, char digit)
{
    gateway_call *call = find_browser_call(gateway, browser_id);
    if (!call || call->stage != CONNECTED || id != call->call_id)
        return -ENOTCONN;
    return turbo_sip_call_send_dtmf(call->sip_call, digit);
}

void gateway_shutdown(sip_gateway *gateway)
{
    gateway->shutting_down = 1;
    if (gateway->tls)
        gateway_trunk_tls_stop_admission(gateway->tls);
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        end_call(&gateway->calls[i], 0);
}

uint32_t gateway_desk_input_window(const sip_gateway *gateway, unsigned slot)
{
    if (!gateway || slot >= gateway->call_capacity) return 0;
    const gateway_call *call = &gateway->calls[slot];
    return call->stage == CONNECTED && call->rtc && gateway->config.desk.control_url
        ? gateway_rtc_desk_input(call->rtc) : 0;
}

int gateway_idle(const sip_gateway *gateway)
{
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        if (gateway->calls[i].stage != IDLE)
            return 0;
    return 1;
}

int gateway_destroy(sip_gateway *gateway)
{
    if (!gateway)
        return 0;
    int failed = close_socket(&gateway->sip_socket) != 0;
    if (gateway_trunk_tls_close(gateway->tls))
        failed = 1;
    else
        gateway->tls = NULL;
    for (unsigned i = 0; i < gateway->call_capacity; ++i) {
        failed |= close_socket(&gateway->calls[i].rtp_socket) != 0;
        failed |= close_socket(&gateway->calls[i].rtcp_socket) != 0;
        failed |= close_socket(&gateway->calls[i].video.rtp_socket) != 0;
        failed |= close_socket(&gateway->calls[i].video.rtcp_socket) != 0;
    }
    if (failed)
        return -EIO;
    if (gateway->client)
        turbo_sip_client_destroy(gateway->client);
    if (gateway->udp_send_failures)
        TLOG_WARNF("SIP gateway UDP send failures {}", gateway->udp_send_failures);
    if (gateway->sip_progress_errors)
        TLOG_WARNF("SIP gateway transaction progress failures {}", gateway->sip_progress_errors);
    for (unsigned i = 0; i < gateway->call_capacity; ++i)
        gateway_rtc_destroy(gateway->calls[i].rtc);
    tstr_free(gateway->target);
    tstr_free(gateway->contact);
    tstr_free(gateway->sip_address);
    free(gateway);
    return 0;
}
