#include "preview_udp.h"
#include "rtp.h"
#include "turbo_rtp_packet.h"
#include "wire.h"

#include <core/error.h>
#include <errno.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <winerror.h>
#endif

enum {
    PAIR_ATTEMPTS = 16, MIN_MTU = 64,
    MAX_SEND_CAPACITY = 4096, RTCP_BYTES = 512, RTP_CLOCK = 90000,
    BANDWIDTH_BYTES_PER_SECOND = 2500000
};

struct gb28181_preview_udp {
    cnet_datagram rtp;
    cnet_datagram rtcp;
    cnet_datagram_peer remote;
    gb28181_preview_tx_t* tx;
    gb28181_preview_rx_t* rx;
    void* reports;
    gb28181_preview_udp_config_t config;
    uint64_t now;
    uint64_t report_at;
    unsigned outstanding;
    uint32_t ssrc;
    uint32_t remote_report_ssrc;
    uint16_t port;
    uint8_t payload_type;
    uint8_t local_address[4];
    int started;
    int closing;
    int active_media;
    int error;
};

static int same_peer(const gb28181_preview_udp_t* leg, const cnet_datagram_peer* peer,
                     int rtcp)
{
    return peer->family == CNET_DATAGRAM_ADDRESS_IPV4 &&
           peer->port == (uint16_t)(leg->remote.port + rtcp) &&
           !memcmp(peer->address, leg->remote.address, 4);
}

static void first_error(gb28181_preview_udp_t* leg, int result)
{
    if (result && !leg->error) leg->error = result;
}

static int recoverable_datagram_error(int status)
{
    if (status == SALTS_EMSGSIZE || status == SALTS_ECONNRESET || status == SALTS_ECONNREFUSED)
        return 1;
#if defined(_WIN32)
    if (status == -(int)ERROR_MORE_DATA || status == -(int)WSAEMSGSIZE ||
        status == -(int)ERROR_PORT_UNREACHABLE || status == -(int)WSAECONNRESET ||
        status == -(int)WSAECONNREFUSED)
        return 1;
#else
    /* NativeIO reports MSG_TRUNC as a negative errno on POSIX. */
    if (status == -EMSGSIZE) return 1;
#endif
    return 0;
}

static int on_frame(void* context, const gb28181_preview_frame_t* frame)
{
    gb28181_preview_udp_t* leg = context;
    int result = leg->config.receive(leg->config.context, frame);
    first_error(leg, result > 0 ? -EIO : result);
    return result;
}

static void receive_report(gb28181_preview_udp_t* leg, const uint8_t* bytes, size_t size)
{
    /* With two admitted endpoints, process only the first SR/RR, with at
     * most one report block. Do not admit arbitrary RTCP member SSRCs. */
    if (size < 8 || (bytes[0] & 0xe0) != 0x80 || (bytes[0] & 31) > 1) return;
    int sender_report = bytes[1] == RTCP_SR;
    if (sender_report != (leg->rx != NULL) || (!sender_report && bytes[1] != RTCP_RR)) return;
    size_t length = (((size_t)bytes[2] << 8) + bytes[3] + 1) * 4;
    if (length > size || length != (sender_report ? 28u : 8u) + 24u * (bytes[0] & 31u)) return;
    uint32_t sender = ((uint32_t)bytes[4] << 24) | ((uint32_t)bytes[5] << 16) |
                      ((uint32_t)bytes[6] << 8) | bytes[7];
    if (!sender || (sender_report && sender != leg->ssrc) ||
        (!sender_report && sender == leg->ssrc) ||
        (leg->remote_report_ssrc && leg->remote_report_ssrc != sender)) return;
    leg->remote_report_ssrc = sender;
    rtp_onreceived_rtcp(leg->reports, bytes, (int)length);
}

static void receive_datagram(void* context, cnet_datagram* socket, const cnet_datagram_peer* peer,
                             const cnet_receive_view* view)
{
    gb28181_preview_udp_t* leg = context;
    if (leg->closing || leg->error) return;
    int rtcp = socket == &leg->rtcp;
    if (same_peer(leg, peer, rtcp)) {
        if (rtcp) receive_report(leg, view->data, view->size);
        else if (leg->rx) {
            rtp_packet_t packet;
            if (!rtp_packet_parse(&packet, view->data, view->size) &&
                packet.header.ssrc == leg->ssrc && packet.header.payload_type == leg->payload_type &&
                packet.payload_len) {
                rtp_onreceived(leg->reports, view->data, (int)view->size);
                leg->active_media = 1;
                gb28181_preview_rx_input(leg->rx, view->data, view->size);
            }
        }
    }
    if (!leg->error) {
        int rearm = cnet_datagram_receive(socket, 1);
        if (!rtcp && rearm && !recoverable_datagram_error(rearm))
            first_error(leg, rearm);
    }
}

static void datagram_sent(void* context, cnet_datagram* socket, const cnet_datagram_peer* peer,
                           size_t bytes, int result, uint64_t tag)
{
    (void)peer;
    (void)bytes;
    (void)tag;
    gb28181_preview_udp_t* leg = context;
    if (socket == &leg->rtp) {
        if (leg->outstanding) --leg->outstanding;
        if (!leg->closing && result && !recoverable_datagram_error(result))
            first_error(leg, result);
    }
}

static int open_socket(gb28181_preview_udp_t* leg, cnet_datagram* socket, uint16_t port,
                        size_t max_bytes, unsigned slots)
{
    cnet_datagram_config config = CNET_DATAGRAM_CONFIG_INIT;
    config.backend = leg->config.backend;
    config.host = leg->config.address;
    config.port = port;
    config.send_capacity = slots;
    config.request_capacity = (size_t)slots + 1;
    config.completion_batch_capacity = config.request_capacity;
    config.max_datagram_bytes = max_bytes;
    config.receive_buffer_bytes = max_bytes;
    config.observer = (cnet_datagram_observer){receive_datagram, datagram_sent, leg};
    return cnet_datagram_init(socket, &config);
}

static int close_socket(cnet_datagram* socket, uint32_t timeout)
{
    if (!socket->impl) return 0;
    int result = cnet_datagram_stop(socket, timeout);
    if (result == SALTS_ETIMEDOUT) return result;
    int destroyed = cnet_datagram_destroy(socket);
    return result ? result : destroyed;
}

int gb28181_preview_udp_close(gb28181_preview_udp_t** handle, uint32_t timeout)
{
    if (!handle || !*handle) return -EINVAL;
    gb28181_preview_udp_t* leg = *handle;
    leg->closing = 1;
    int result = close_socket(&leg->rtp, timeout);
    int report_result = close_socket(&leg->rtcp, timeout);
    if (leg->rtp.impl || leg->rtcp.impl) return result ? result : report_result;
    gb28181_preview_rx_destroy(leg->rx);
    gb28181_preview_tx_destroy(leg->tx);
    if (leg->reports) rtp_destroy(leg->reports);
    free(leg);
    *handle = NULL;
    return result ? result : report_result;
}

int gb28181_preview_udp_bind(const gb28181_preview_udp_config_t* config,
                             gb28181_preview_udp_t** out, uint16_t* port)
{
    uint8_t address[4];
    if (!config || !out || !port || !config->address ||
        !gb28181_ipv4(vstr_from_cstr(config->address), address) || (config->port & 1) ||
        !config->max_au_bytes || config->max_au_bytes > GB28181_PREVIEW_MAX_AU_BYTES ||
        config->mtu < MIN_MTU || config->mtu > GB28181_PREVIEW_MAX_RTP_BYTES ||
        !config->send_capacity || config->send_capacity > MAX_SEND_CAPACITY) return -EINVAL;
    *out = NULL;
    gb28181_preview_udp_t* leg = calloc(1, sizeof(*leg));
    if (!leg) return -ENOMEM;
    leg->config = *config;
    memcpy(leg->local_address, address, sizeof(address));
    unsigned attempts = config->port ? 1u : PAIR_ATTEMPTS;
    int result = -EADDRINUSE;
    for (unsigned i = 0; i < attempts; ++i) {
        result = open_socket(leg, &leg->rtp, config->port, GB28181_PREVIEW_MAX_RTP_BYTES,
                             config->send_capacity);
        if (result) break;
        result = cnet_datagram_port(&leg->rtp, &leg->port);
        if (!result && (leg->port & 1)) result = -EADDRINUSE;
        if (!result)
            result = open_socket(leg, &leg->rtcp, (uint16_t)(leg->port + 1), RTCP_BYTES, 1);
        if (!result) {
            leg->config.address = NULL;
            *out = leg;
            *port = leg->port;
            return 0;
        }
        if (close_socket(&leg->rtp, 0) || close_socket(&leg->rtcp, 0)) break;
    }
    gb28181_preview_udp_close(&leg, 0);
    *out = leg;
    return result;
}

static int send_rtp(void* context, const uint8_t* packet, size_t bytes)
{
    gb28181_preview_udp_t* leg = context;
    int result = cnet_datagram_send(&leg->rtp, &leg->remote, packet, bytes, 0);
    if (!result) {
        ++leg->outstanding;
        rtp_onsend(leg->reports, packet, (int)bytes);
        leg->active_media = 1;
    } else first_error(leg, result);
    return result;
}

int gb28181_preview_udp_start(gb28181_preview_udp_t* leg, const gb28181_live_sdp_t* local,
                              const gb28181_live_sdp_t* remote)
{
    uint8_t address[4];
    if (!leg || !local || !remote || leg->started || leg->closing || local->port != leg->port ||
        !remote->port || (remote->port & 1) || (local->send_only != 0 && local->send_only != 1) ||
        (remote->send_only != 0 && remote->send_only != 1) || local->send_only == remote->send_only ||
        !local->ssrc || local->ssrc != remote->ssrc || local->payload_type != remote->payload_type ||
        local->payload_type < 96 || local->payload_type > 127 ||
        !memchr(local->address, 0, sizeof(local->address)) ||
        !gb28181_ipv4(vstr_from_cstr(local->address), address) ||
        memcmp(address, leg->local_address, sizeof(address)) ||
        !memchr(remote->address, 0, sizeof(remote->address)) ||
        !gb28181_ipv4(vstr_from_cstr(remote->address), address) ||
        address[0] == 0 || address[0] >= 224 ||
        (address[0] == 127 && leg->local_address[0] != 127) ||
        (!local->send_only && (!leg->config.receive || !leg->config.receiver_ssrc ||
                               leg->config.receiver_ssrc == local->ssrc))) return -EINVAL;
    leg->remote = (cnet_datagram_peer){.family = CNET_DATAGRAM_ADDRESS_IPV4, .port = remote->port};
    memcpy(leg->remote.address, address, sizeof(address));
    leg->ssrc = local->ssrc;
    leg->payload_type = local->payload_type;
    leg->reports = rtp_create(NULL, NULL, local->send_only ? local->ssrc : leg->config.receiver_ssrc,
                              0, RTP_CLOCK, BANDWIDTH_BYTES_PER_SECOND, local->send_only);
    if (!leg->reports) return -ENOMEM;
    int result;
    if (local->send_only) {
        leg->tx = gb28181_preview_tx_create(local, leg->config.max_au_bytes, leg->config.mtu,
                                            leg->config.first_sequence, send_rtp, leg);
        result = leg->tx ? 0 : -ENOMEM;
    } else {
        leg->rx = gb28181_preview_rx_create(local, leg->config.max_au_bytes, on_frame, leg);
        result = leg->rx ? cnet_datagram_receive(&leg->rtp, 1) : -ENOMEM;
    }
    if (!result) result = cnet_datagram_receive(&leg->rtcp, 1);
    if (result) leg->closing = 1;
    else leg->started = 1;
    return result;
}

int gb28181_preview_udp_send(gb28181_preview_udp_t* leg, const gb28181_preview_frame_t* frame)
{
    if (!leg || !leg->tx || leg->closing || !leg->started || !frame ||
        !frame->annexb || !frame->bytes) return -EINVAL;
    if (leg->error) return leg->error;
    if (frame->bytes > leg->config.max_au_bytes) {
        gb28181_preview_tx_reset(leg->tx);
        return -E2BIG;
    }
    /* Account for the pack/system/map headers, generated AUD, and bounded PES
     * continuation headers. No packet is emitted when the slots are full. */
    size_t upper = frame->bytes + 55 + (frame->bytes / 65000 + 1) * 19;
    size_t payload = leg->config.mtu - RTP_HEADER_SIZE;
    size_t slots = (upper + payload - 1) / payload;
    if (slots > leg->config.send_capacity) {
        gb28181_preview_tx_reset(leg->tx);
        return -E2BIG;
    }
    if (slots > leg->config.send_capacity - leg->outstanding) return GB28181_PREVIEW_UDP_BACKPRESSURE;
    return gb28181_preview_tx_frame(leg->tx, frame);
}

int gb28181_preview_udp_poll(gb28181_preview_udp_t* leg, uint64_t now)
{
    if (!leg || !leg->started || leg->closing || now < leg->now) return -EINVAL;
    leg->now = now;
    size_t events;
    int rtp_status = cnet_datagram_poll(&leg->rtp, 0, &events);
    if (rtp_status) {
        if (recoverable_datagram_error(rtp_status)) {
            if (leg->rx) {
                int rearm = cnet_datagram_receive(&leg->rtp, 1);
                if (rearm && !recoverable_datagram_error(rearm)) first_error(leg, rearm);
            }
        } else {
            first_error(leg, rtp_status);
        }
    }
    int rtcp_status = cnet_datagram_poll(&leg->rtcp, 0, &events);
    if (rtcp_status && recoverable_datagram_error(rtcp_status))
        (void)cnet_datagram_receive(&leg->rtcp, 1);
    if (leg->error) return leg->error;
    if (leg->active_media && now >= leg->report_at) {
        uint8_t report[RTCP_BYTES];
        int bytes = rtp_rtcp_report(leg->reports, report, sizeof(report));
        if (bytes <= 0 || (size_t)bytes > sizeof(report)) return -EIO;
        cnet_datagram_peer peer = leg->remote;
        ++peer.port;
        (void)cnet_datagram_send(&leg->rtcp, &peer, report, (size_t)bytes, 0);
        int interval = rtp_rtcp_interval(leg->reports);
        if (interval <= 0 || (uint64_t)interval > UINT64_MAX - now) return -EOVERFLOW;
        leg->report_at = now + (uint64_t)interval;
    }
    return 0;
}
