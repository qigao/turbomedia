#include "turbo_rtp_ice.h"

#include <core/error.h>
#include <turbo_rtp_packet.h>
#include <stdlib.h>
#include <string.h>

enum {
    RTP_ICE_COMPONENT = 1,
    RTP_ICE_RTCP_FIRST_TYPE = 192,
    RTP_ICE_RTCP_LAST_TYPE = 223,
    RTP_ICE_RTCP_HEADER_SIZE = 4
};

struct turbo_rtp_ice {
    salts_ice_agent_t *agent;
    turbo_rtp_ice_receive_fn on_receive;
    void *receive_context;
    int remote_set;
    int closing;
    int in_callback;
};

static int ice_transport_status(const turbo_rtp_ice_t *transport)
{
    if (!transport) return SALTS_EINVAL;
    if (transport->in_callback) return SALTS_EBUSY;
    return transport->closing ? ICE_AGENT_ERROR_CLOSED : SALTS_OK;
}

static int ice_connected(turbo_rtp_ice_t *transport)
{
    ice_state_t state = ice_agent_get_state(transport->agent);
    return state == ICE_STATE_CONNECTED || state == ICE_STATE_COMPLETED;
}

static int packet_kind(const uint8_t *packet, size_t size)
{
    if (!packet || size < RTP_ICE_RTCP_HEADER_SIZE || size > TURBO_RTP_ICE_MAX_PACKET_BYTES ||
        (packet[0] >> 6) != RTP_VERSION) return -1;
    if (packet[1] >= RTP_ICE_RTCP_FIRST_TYPE && packet[1] <= RTP_ICE_RTCP_LAST_TYPE)
        return TURBO_RTP_ICE_RTCP;
    return size >= RTP_HEADER_SIZE ? TURBO_RTP_ICE_RTP : -1;
}

static void ice_receive(salts_ice_agent_t *agent, const void *data, size_t size, void *context)
{
    (void)agent;
    turbo_rtp_ice_t *transport = context;
    int kind = packet_kind(data, size);
    if (kind >= 0 && !transport->closing) {
        transport->in_callback = 1;
        transport->on_receive(transport->receive_context, (turbo_rtp_ice_packet_t)kind, data, size);
        transport->in_callback = 0;
    }
}

turbo_rtp_ice_t *turbo_rtp_ice_create(const ice_config_t *config,
                                      turbo_rtp_ice_receive_fn on_receive, void *context)
{
    if (!config || !on_receive || config->lite_mode ||
        config->stun_server_count < 0 || config->stun_server_count > ICE_MAX_STUN_SERVERS ||
        config->turn_server_count < 0 || config->turn_server_count > ICE_MAX_TURN_SERVERS)
        return NULL;

    turbo_rtp_ice_t *transport = calloc(1, sizeof(*transport));
    if (!transport) return NULL;
    transport->agent = ice_agent_create(config);
    if (!transport->agent) {
        free(transport);
        return NULL;
    }
    transport->on_receive = on_receive;
    transport->receive_context = context;
    const ice_callbacks_t callbacks = {.on_data = ice_receive, .user_data = transport};
    ice_agent_set_callbacks(transport->agent, &callbacks);
    return transport;
}

int turbo_rtp_ice_gather(turbo_rtp_ice_t *transport)
{
    int status = ice_transport_status(transport);
    if (status != 0) return status;
    if (ice_agent_get_gathering_state(transport->agent) != ICE_GATHERING_NEW)
        return SALTS_EBUSY;
    return ice_agent_gather_candidates(transport->agent);
}

static int media_shape(const sdp_media_t *media)
{
    if (!media || (media->type != SDP_MEDIA_AUDIO && media->type != SDP_MEDIA_VIDEO) ||
        media->codec_count <= 0 || media->codec_count > SDP_MAX_CODECS)
        return SALTS_EINVAL;
    for (int i = 0; i < media->codec_count; ++i) {
        int pt = media->codecs[i].payload_type;
        /* These payload types overlap the RTCP type range when the RTP M bit is set. */
        if (pt < 0 || pt > 127 || (pt >= 64 && pt <= 95)) return SALTS_EPROTO;
    }
    return 0;
}

int turbo_rtp_ice_write_local(turbo_rtp_ice_t *transport, sdp_media_t *media)
{
    int status = ice_transport_status(transport);
    if (status == 0) status = media_shape(media);
    if (status != 0) return status;
    if (ice_agent_get_gathering_state(transport->agent) != ICE_GATHERING_COMPLETE)
        return SALTS_EBUSY;

    char candidates[SDP_MAX_CANDIDATES][SDP_CANDIDATE_CAPACITY];
    ice_candidate_t default_candidate = {0};
    int used = 0;
    int count = ice_agent_get_local_candidate_count(transport->agent);
    if (count < 1 || count > SDP_MAX_CANDIDATES) return SALTS_EPROTO;

    for (int i = 0; i < count; ++i) {
        ice_candidate_t ice;
        status = ice_agent_get_local_candidate(transport->agent, i, &ice);
        if (status != 0) return status;
        if (ice.component_id != RTP_ICE_COMPONENT || ice.transport != ICE_TRANSPORT_UDP) continue;
        if (!ice.ip[0] || !ice.port) return SALTS_EPROTO;
        int length = ice_candidate_to_sdp(&ice, candidates[used], sizeof(candidates[used]));
        if (length <= 0 || (size_t)length >= sizeof(candidates[used])) return SALTS_EPROTO;
        /* Advertise a relay by default where present and prefer the lower-priority
         * reachable candidate across types. ICE still checks the full set. */
        if (used == 0 || ice.priority < default_candidate.priority)
            default_candidate = ice;
        ++used;
    }
    if (used == 0) return SALTS_EPROTO;
    const char *ip_end = memchr(default_candidate.ip, '\0', sizeof(default_candidate.ip));
    size_t ip_len = ip_end ? (size_t)(ip_end - default_candidate.ip) : sizeof(default_candidate.ip);
    if (!ip_end || ip_len == 0 || ip_len >= sizeof(media->connection_addr))
        return SALTS_EPROTO;
    ice_agent_get_local_credentials(transport->agent, media->ice_ufrag, sizeof(media->ice_ufrag),
                                     media->ice_pwd, sizeof(media->ice_pwd));
    memcpy(media->candidates, candidates, (size_t)used * sizeof(candidates[0]));
    media->candidate_count = used;
    media->end_of_candidates = 1;
    media->rtcp_mux = 1;
    media->port = default_candidate.port;
    memcpy(media->connection_addr, default_candidate.ip, ip_len);
    media->connection_addr[ip_len] = '\0';
    return SALTS_OK;
}

static int token_size(const char *data, size_t capacity)
{
    const char *end = memchr(data, '\0', capacity);
    if (!end) return -1;
    for (const char *p = data; p < end; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c >= 127) return -1;
    }
    return (int)(end - data);
}

int turbo_rtp_ice_set_remote(turbo_rtp_ice_t *transport, const sdp_media_t *media)
{
    int status = ice_transport_status(transport);
    if (status == 0) status = media_shape(media);
    if (status != 0) return status;
    if (transport->remote_set) return SALTS_EBUSY;
    if (!media->rtcp_mux || !media->port) return SALTS_ENOTSUP;
    if (token_size(media->ice_ufrag, sizeof(media->ice_ufrag)) < ICE_UFRAG_LEN ||
        token_size(media->ice_pwd, sizeof(media->ice_pwd)) < ICE_PWD_LEN ||
        media->candidate_count <= 0 || media->candidate_count > SDP_MAX_CANDIDATES)
        return SALTS_EPROTO;

    const char *lines[SDP_MAX_CANDIDATES];
    int used = 0;
    for (int i = 0; i < media->candidate_count; ++i) {
        ice_candidate_t candidate;
        const char *line = media->candidates[i];
        if (!memchr(line, '\0', sizeof(media->candidates[i])) ||
            ice_candidate_parse(line, &candidate) != 0) return SALTS_EPROTO;
        if (candidate.component_id != RTP_ICE_COMPONENT ||
            candidate.transport != ICE_TRANSPORT_UDP) continue;
        lines[used++] = line;
    }
    if (used == 0 || used > ICE_MAX_CANDIDATES) return SALTS_ENOTSUP;

    /* This SIP/RTP transport accepts a complete non-trickle description.
     * Preserve the original candidate attributes, including explicit ufrag,
     * and let SaltsNet validate and commit the entire generation together. */
    status = ice_agent_apply_remote_ice(transport->agent, media->ice_ufrag,
        media->ice_pwd, 0, ICE_ADMISSION_ROLE_KEEP, lines, (size_t)used, 1);
    if (status != 0) {
        if (status == ICE_AGENT_ERROR_CLOSED) transport->closing = 1;
        return status;
    }
    transport->remote_set = 1;
    return SALTS_OK;
}

int turbo_rtp_ice_connect(turbo_rtp_ice_t *transport)
{
    int status = ice_transport_status(transport);
    if (status != 0) return status;
    if (!transport->remote_set || ice_agent_get_gathering_state(transport->agent) != ICE_GATHERING_COMPLETE)
        return SALTS_EBUSY;
    if (ice_connected(transport)) return SALTS_OK;
    status = ice_agent_start_checks(transport->agent);
    if (status != 0) return status;
    return ice_connected(transport) ? SALTS_OK : SALTS_ENOTCONN;
}

int turbo_rtp_ice_poll(turbo_rtp_ice_t *transport, uint32_t timeout_ms)
{
    int status = ice_transport_status(transport);
    if (status != 0) return status;
    if (!ice_connected(transport)) return SALTS_ENOTCONN;
    ice_agent_poll_selected_pair(transport->agent, timeout_ms);
    return ice_connected(transport) ? SALTS_OK : SALTS_ENOTCONN;
}

int turbo_rtp_ice_send(turbo_rtp_ice_t *transport, turbo_rtp_ice_packet_t kind,
                       const void *data, size_t size)
{
    int status = ice_transport_status(transport);
    if (status != 0) return status;
    int actual = packet_kind(data, size);
    if (actual < 0 || actual != (int)kind) return SALTS_EINVAL;
    if (!ice_connected(transport)) return SALTS_ENOTCONN;
    return ice_agent_send(transport->agent, data, size);
}

int turbo_rtp_ice_get_selected_pair(turbo_rtp_ice_t *transport, ice_candidate_t *local,
                                    ice_candidate_t *remote)
{
    int status = ice_transport_status(transport);
    if (status != 0) return status;
    if (!local || !remote) return SALTS_EINVAL;
    if (!ice_connected(transport)) return SALTS_ENOTCONN;
    return ice_agent_get_selected_pair(transport->agent, local, remote);
}

int turbo_rtp_ice_destroy(turbo_rtp_ice_t **transport, uint32_t timeout_ms)
{
    if (!transport) return SALTS_EINVAL;
    turbo_rtp_ice_t *owner = *transport;
    if (!owner) return SALTS_OK;
    if (owner->in_callback) return SALTS_EBUSY;
    owner->closing = 1;
    int status = ice_agent_destroy_checked(&owner->agent, timeout_ms);
    if (status == 0) {
        free(owner);
        *transport = NULL;
    }
    return status;
}
