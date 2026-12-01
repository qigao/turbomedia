#include "turbo_media_server.h"

#ifdef TURBO_MEDIA_HAS_RTSP

#include "turbo_rtsp_sdp.h"
#include "turbo_rtsp_rtp.h"
#include <turbo_rtcp_cname.h>
#include "core/uuid.h"
#include <core/clock.h>
#include <core/error_codes.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TURBO_MEDIA_RTSP_ADAPTER_MAX_SESSIONS 64
#define TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS TURBO_RTSP_SDP_MAX_MEDIA
#define TURBO_MEDIA_RTSP_ADAPTER_DEFAULT_SESSION_ID "00000001"
#define TURBO_MEDIA_RTSP_ADAPTER_MAX_SDP 2048
#define TURBO_MEDIA_RTSP_SR_INTERVAL_MS 5000u

typedef enum {
    TURBO_MEDIA_RTSP_SESSION_INIT = 0,
    TURBO_MEDIA_RTSP_SESSION_ANNOUNCED,
    TURBO_MEDIA_RTSP_SESSION_DESCRIBED,
    TURBO_MEDIA_RTSP_SESSION_SETUP,
    TURBO_MEDIA_RTSP_SESSION_RECORDING,
    TURBO_MEDIA_RTSP_SESSION_PLAYING
} turbo_media_rtsp_adapter_state_t;

typedef struct {
    turbo_media_track_info_t info;
    char control[TURBO_RTSP_SDP_MAX_CONTROL];
    int rtp_channel;
    int rtcp_channel;
    int setup;
    /* Media owner only, from accepted RTP records for this subscription. */
    uint32_t send_ssrc;
    uint32_t send_packets;
    uint32_t send_octets;
    uint64_t last_sr_ms;
    int has_send_ssrc;
    int sr_sent;
} turbo_media_rtsp_adapter_track_t;

typedef struct {
    int active;
    turbo_rtsp_session_t *rtsp_session;
    turbo_media_rtsp_adapter_state_t state;
    turbo_rtsp_transport_mode_t mode;
    char presentation_uri[TURBO_RTSP_MAX_URI_LEN];
    char session_id[TURBO_RTSP_MAX_HEADER_VALUE_LEN];
    char cname[SALTS_UUID_STRING_SIZE];
    char transport[TURBO_RTSP_MAX_HEADER_VALUE_LEN];
    char sdp[TURBO_MEDIA_RTSP_ADAPTER_MAX_SDP];
    turbo_media_rtsp_adapter_track_t tracks[TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS];
    size_t track_count;
    size_t setup_count;
    uint32_t source_generation;
    turbo_rtsp_session_identity_t identity;
    /* Written by the media owner. Only read after an unsuccessful synchronous
     * PLAY admission, when no live subscription can still access this binding. */
    int delivery_admitted;
    turbo_media_protocol_session_t *publisher;
    turbo_media_protocol_session_t *player;
} turbo_media_rtsp_adapter_session_t;

struct turbo_media_rtsp_server_adapter_s {
    turbo_media_server_runtime_t *runtime;
    turbo_rtsp_server_t *rtsp_server;
    turbo_rtsp_server_handlers_t handlers;
    turbo_media_rtsp_server_adapter_config_t config;
    char vhost[TURBO_MEDIA_MAX_VHOST_LEN];
    char session_id[TURBO_RTSP_MAX_HEADER_VALUE_LEN];
    turbo_media_rtsp_adapter_session_t sessions[TURBO_MEDIA_RTSP_ADAPTER_MAX_SESSIONS];
};

static const char *turbo_media_rtsp_adapter_vhost(
    const turbo_media_rtsp_server_adapter_t *adapter) {
    return adapter->vhost[0] ? adapter->vhost : NULL;
}

static int turbo_media_rtsp_adapter_status_from_result(int rc) {
    switch (rc) {
    case TURBO_MEDIA_OK:
        return 200;
    case TURBO_MEDIA_ERR_NOT_FOUND:
        return 404;
    case TURBO_MEDIA_ERR_FULL:
        return 453;
    case TURBO_MEDIA_ERR_EXISTS:
    case TURBO_MEDIA_ERR_STATE:
        return 455;
    case TURBO_MEDIA_ERR_NOMEM:
        return 500;
    case TURBO_MEDIA_ERR_INVALID:
    default:
        return 400;
    }
}

static void turbo_media_rtsp_adapter_close_binding(
    turbo_media_rtsp_adapter_session_t *binding) {
    if (!binding) return;

    if (binding->player) {
        turbo_media_server_protocol_session_close(binding->player);
        binding->player = NULL;
    }
    if (binding->publisher) {
        turbo_media_server_protocol_session_close(binding->publisher);
        binding->publisher = NULL;
    }
    memset(binding, 0, sizeof(*binding));
}

static turbo_media_rtsp_adapter_session_t *turbo_media_rtsp_adapter_find_binding(
    turbo_media_rtsp_server_adapter_t *adapter,
    turbo_rtsp_session_t *session) {
    size_t i;

    if (!adapter || !session) return NULL;

    for (i = 0; i < TURBO_MEDIA_RTSP_ADAPTER_MAX_SESSIONS; ++i) {
        turbo_media_rtsp_adapter_session_t *binding = &adapter->sessions[i];
        if (binding->active && binding->rtsp_session == session) {
            return binding;
        }
    }

    return NULL;
}

static turbo_media_rtsp_adapter_session_t *turbo_media_rtsp_adapter_get_binding(
    turbo_media_rtsp_server_adapter_t *adapter,
    turbo_rtsp_session_t *session,
    const char *uri) {
    size_t i;
    turbo_media_rtsp_adapter_session_t *binding;
    uuid_t uuid;

    binding = turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (binding) return binding;

    for (i = 0; i < TURBO_MEDIA_RTSP_ADAPTER_MAX_SESSIONS; ++i) {
        binding = &adapter->sessions[i];
        if (!binding->active) {
            memset(binding, 0, sizeof(*binding));
            binding->active = 1;
            binding->rtsp_session = session;
            binding->identity = turbo_rtsp_session_capture(session);
            if (uri && uri[0]) {
                snprintf(binding->presentation_uri,
                         sizeof(binding->presentation_uri),
                         "%s",
                         uri);
            }
            if (uuid_v4_generate(uuid) != SALTS_OK ||
                uuid_format(uuid, binding->cname, sizeof(binding->cname)) != SALTS_OK) {
                memset(binding, 0, sizeof(*binding));
                return NULL;
            }
            {
                int written = snprintf(
                    binding->session_id,
                    sizeof(binding->session_id),
                    "%s-%s",
                    adapter->session_id[0]
                        ? adapter->session_id
                        : TURBO_MEDIA_RTSP_ADAPTER_DEFAULT_SESSION_ID,
                    binding->cname);
                if (written < 0 || (size_t)written >= sizeof(binding->session_id)) {
                    memset(binding, 0, sizeof(*binding));
                    return NULL;
                }
            }
            return binding;
        }
    }

    return NULL;
}

static int turbo_media_rtsp_adapter_session_matches(
    const turbo_media_rtsp_adapter_session_t *binding,
    const turbo_rtsp_request_t *request) {
    return binding && request && request->session_id[0] != '\0' &&
           strcmp(binding->session_id, request->session_id) == 0;
}

static int turbo_media_rtsp_adapter_track_type(const char *media) {
    if (strcmp(media, "audio") == 0) return TURBO_MEDIA_TRACK_AUDIO;
    if (strcmp(media, "video") == 0) return TURBO_MEDIA_TRACK_VIDEO;
    return TURBO_MEDIA_TRACK_DATA;
}

static int turbo_media_rtsp_adapter_parse_announce(
    turbo_rtsp_session_t *session,
    turbo_media_rtsp_adapter_session_t *binding) {
    const turbo_rtsp_message_t *message = turbo_rtsp_session_get_last_message(session);
    turbo_rtsp_sdp_description_t description;
    size_t i;

    if (!message || !message->body || message->body_len == 0 ||
        turbo_rtsp_sdp_parse(message->body, message->body_len, &description) != 0 ||
        description.media_count == 0 ||
        description.media_count > TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    binding->track_count = description.media_count;
    for (i = 0; i < description.media_count; ++i) {
        turbo_media_rtsp_adapter_track_t *track = &binding->tracks[i];
        const turbo_rtsp_sdp_media_desc_t *media = &description.media[i];

        if (!media->encoding_name[0] || !media->control[0] ||
            media->payload_type < 0 || media->payload_type > 127 ||
            media->clock_rate <= 0 ||
            strlen(media->encoding_name) >= sizeof(track->info.codec_name) ||
            strlen(media->control) >= sizeof(track->control)) {
            return TURBO_MEDIA_ERR_INVALID;
        }

        memset(track, 0, sizeof(*track));
        track->info.track_id = (int)i;
        track->info.type = (turbo_media_track_type_t)
            turbo_media_rtsp_adapter_track_type(media->media);
        track->info.payload_type = media->payload_type;
        track->info.clock_rate = media->clock_rate;
        track->rtp_channel = -1;
        track->rtcp_channel = -1;
        if (track->info.type == TURBO_MEDIA_TRACK_AUDIO) {
            track->info.sample_rate = media->clock_rate;
            track->info.channels = media->encoding_parameters;
        }
        strcpy(track->info.codec_name, media->encoding_name);
        strcpy(track->control, media->control);
    }
    return TURBO_MEDIA_OK;
}

static turbo_media_rtsp_adapter_track_t *turbo_media_rtsp_adapter_find_setup_track(
    turbo_media_rtsp_adapter_session_t *binding,
    const char *uri) {
    size_t i;

    if (!binding || !uri) return NULL;
    for (i = 0; i < binding->track_count; ++i) {
        turbo_media_rtsp_adapter_track_t *track = &binding->tracks[i];
        if (track->setup) continue;
        if (strcmp(uri, track->control) == 0) return track;
        const size_t base_len = strlen(binding->presentation_uri);
        if (strncmp(uri, binding->presentation_uri, base_len) != 0) continue;
        const char *relative = uri + base_len;
        if (base_len && binding->presentation_uri[base_len - 1] == '/') {
            if (strcmp(relative, track->control) == 0) return track;
        } else if (*relative == '/' && strcmp(relative + 1, track->control) == 0) {
            return track;
        }
    }
    return NULL;
}

static int turbo_media_rtsp_adapter_format_transport(
    turbo_media_rtsp_adapter_session_t *binding,
    turbo_media_rtsp_adapter_track_t *track,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_transport_mode_t mode) {
    const char *mode_name = mode == TURBO_RTSP_TRANSPORT_MODE_RECORD ? "RECORD" : "PLAY";
    int rtp_channel;
    int rtcp_channel;
    int written;
    size_t i;

    if (!binding || !track || !request ||
        request->transport_spec.kind != TURBO_RTSP_TRANSPORT_RTP_AVP_TCP) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    rtp_channel = request->transport_spec.interleaved_rtp_channel >= 0
                      ? request->transport_spec.interleaved_rtp_channel
                      : 0;
    rtcp_channel = request->transport_spec.interleaved_rtcp_channel >= 0
                       ? request->transport_spec.interleaved_rtcp_channel
                       : rtp_channel + 1;
    if (rtp_channel < 0 || rtp_channel > UINT8_MAX || rtcp_channel < 0 ||
        rtcp_channel > UINT8_MAX || rtp_channel == rtcp_channel) {
        return TURBO_MEDIA_ERR_INVALID;
    }
    for (i = 0; i < binding->track_count; ++i) {
        const turbo_media_rtsp_adapter_track_t *configured = &binding->tracks[i];
        if (configured == track || !configured->setup) continue;
        if (configured->rtp_channel == rtp_channel ||
            configured->rtp_channel == rtcp_channel ||
            configured->rtcp_channel == rtp_channel ||
            configured->rtcp_channel == rtcp_channel) {
            return TURBO_MEDIA_ERR_INVALID;
        }
    }

    written = snprintf(
        binding->transport,
        sizeof(binding->transport),
        "RTP/AVP/TCP;unicast;interleaved=%d-%d;mode=%s",
        rtp_channel,
        rtcp_channel,
        mode_name);
    if (written < 0 || (size_t)written >= sizeof(binding->transport)) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    track->rtp_channel = rtp_channel;
    track->rtcp_channel = rtcp_channel;
    track->setup = 1;
    binding->setup_count++;
    return TURBO_MEDIA_OK;
}

/* Both RTP and RTCP records consume the same bounded native transport
 * budget. A report failure follows the existing endpoint retirement path;
 * it is not silently dropped, retried or counted as publisher failure. */
static int turbo_media_rtsp_adapter_send_record(
    turbo_media_rtsp_adapter_session_t *binding, uint8_t channel,
    const uint8_t *data, size_t size) {
    const int status = turbo_rtsp_session_send_interleaved_frame(
        binding->rtsp_session, channel, data, size);
    switch (status) {
    case SALTS_OK:
        binding->delivery_admitted = 1;
        return TURBO_MEDIA_OK;
    case SALTS_ENOBUFS:
    case SALTS_EBUSY:
    case SALTS_EMSGSIZE: return TURBO_MEDIA_ERR_FULL;
    case SALTS_ENOMEM: return TURBO_MEDIA_ERR_NOMEM;
    case SALTS_EINVAL: return TURBO_MEDIA_ERR_INVALID;
    default: return TURBO_MEDIA_ERR_STATE;
    }
}

static int turbo_media_rtsp_adapter_send_media(
    turbo_media_rtsp_adapter_session_t *binding,
    turbo_media_rtsp_adapter_track_t *track, const turbo_media_frame_t *frame) {
    turbo_rtsp_rtp_header_t rtp;
    size_t header_len;
    if (frame->size > UINT16_MAX) return TURBO_MEDIA_ERR_FULL;
    if (turbo_rtsp_rtp_parse_header(frame->data, frame->size, &rtp, &header_len) != 0)
        return TURBO_MEDIA_ERR_INVALID;

    int rc = turbo_media_rtsp_adapter_send_record(
        binding, (uint8_t)track->rtp_channel, frame->data, frame->size);
    if (rc != TURBO_MEDIA_OK) return rc;

    /* RTSP preserves the wire SSRC. A new primary SSRC starts a new
     * report/counter namespace. Auxiliary packets cannot switch it. */
    const int primary = rtp.payload_type == track->info.payload_type;
    if (primary && (!track->has_send_ssrc || track->send_ssrc != rtp.ssrc)) {
        track->has_send_ssrc = 1;
        track->send_ssrc = rtp.ssrc;
        track->send_packets = 0;
        track->send_octets = 0;
        track->sr_sent = 0;
    }
    if (!track->has_send_ssrc || track->send_ssrc != rtp.ssrc)
        return TURBO_MEDIA_OK;
    ++track->send_packets;
    track->send_octets += (uint32_t)rtp.payload_len;
    if (!primary || !frame->has_sender_ntp) return TURBO_MEDIA_OK;

    const uint64_t now = monotonic_ms();
    if (track->sr_sent && now - track->last_sr_ms < TURBO_MEDIA_RTSP_SR_INTERVAL_MS)
        return TURBO_MEDIA_OK;

    /* Emit an exact source-clock pair for the admitted packet, not an
     * arrival-time estimate. The per-player UUID CNAME is shared by every
     * track of this subscription. Counts describe admitted RTP records. */
    const turbo_rtsp_rtcp_sender_info_t sr = {
        .ssrc = rtp.ssrc, .ntp_timestamp = frame->sender_ntp,
        .rtp_timestamp = rtp.timestamp, .packet_count = track->send_packets,
        .octet_count = track->send_octets
    };
    uint8_t report[128];
    const int sr_len = turbo_rtsp_rtcp_write_sender_report(report, sizeof(report), &sr, NULL, 0);
    if (sr_len < 0) return TURBO_MEDIA_ERR_INVALID;
    const int sdes_len = rtcp_sdes_write_cname(
        report + sr_len, sizeof(report) - (size_t)sr_len,
        rtp.ssrc, binding->cname, strlen(binding->cname));
    if (sdes_len < 0) return TURBO_MEDIA_ERR_INVALID;
    rc = turbo_media_rtsp_adapter_send_record(
        binding, (uint8_t)track->rtcp_channel, report, (size_t)sr_len + (size_t)sdes_len);
    if (rc == TURBO_MEDIA_OK) {
        track->sr_sent = 1;
        track->last_sr_ms = now;
    }
    return rc;
}

static int turbo_media_rtsp_adapter_frame_to_rtsp(
    const turbo_media_frame_t *frame,
    void *user_data) {
    turbo_media_rtsp_adapter_session_t *binding = user_data;
    if (!binding || !binding->active || !binding->rtsp_session || !frame)
        return TURBO_MEDIA_ERR_INVALID;
    for (size_t i = 0; i < binding->track_count; ++i) {
        turbo_media_rtsp_adapter_track_t *track = &binding->tracks[i];
        if (track->setup && track->info.track_id == frame->track_id)
            return turbo_media_rtsp_adapter_send_media(binding, track, frame);
    }
    return TURBO_MEDIA_OK;
}

static void turbo_media_rtsp_adapter_delivery_terminal(int status_code, void *context) {
    turbo_media_rtsp_adapter_session_t *binding = context;
    /* Both live source end and delivery rejection retire this wire
     * generation. A live stream has no resumable EOF/replay contract. */
    (void)status_code;
    const int status = turbo_rtsp_session_abort(&binding->identity);
    /* A transport retirement or server stop may have already won. All other
     * failures violate the captured-live-identity contract of this void
     * endpoint. Never retry, block on the RTSP owner, or reenter Runtime. */
    if (status != SALTS_OK && status != SALTS_EALREADY &&
        status != SALTS_ENOENT && status != SALTS_ESHUTDOWN)
        abort();
}

static int turbo_media_rtsp_adapter_write_sdp(
    turbo_media_rtsp_server_adapter_t *adapter,
    turbo_media_rtsp_adapter_session_t *binding,
    const turbo_media_source_key_t *key) {
    turbo_media_track_metadata_t tracks[TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS];
    turbo_media_source_description_t description;
    size_t offset = 0;
    size_t i;
    int rc = turbo_media_server_runtime_describe_source(
        adapter->runtime, key, tracks, TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS, &description);
    if (rc != TURBO_MEDIA_OK) return rc;

#define APPEND_SDP(...)                                                         \
    do {                                                                       \
        int written__ = snprintf(binding->sdp + offset,                         \
                                 sizeof(binding->sdp) - offset,                 \
                                 __VA_ARGS__);                                  \
        if (written__ < 0 || (size_t)written__ >= sizeof(binding->sdp) - offset) \
            return TURBO_MEDIA_ERR_FULL;                                        \
        offset += (size_t)written__;                                            \
    } while (0)

    APPEND_SDP("v=0\r\n");
    APPEND_SDP("o=- 0 0 IN IP4 127.0.0.1\r\n");
    APPEND_SDP("s=TurboMedia\r\n");
    APPEND_SDP("t=0 0\r\n");
    APPEND_SDP("a=control:*\r\n");

    memset(binding->tracks, 0, sizeof(binding->tracks));
    binding->track_count = 0;
    binding->setup_count = 0;
    binding->source_generation = description.generation;
    for (i = 0; i < description.track_count; ++i) {
        const turbo_media_track_metadata_t track = tracks[i];
        const char *media = "application";
        const char *codec = track.codec_name;
        const int payload_type = track.payload_type;
        const int clock_rate = track.clock_rate;
        turbo_media_rtsp_adapter_track_t *mapped = &binding->tracks[i];

        if (!codec[0] || payload_type < 0 || payload_type > 127 || clock_rate <= 0)
            return TURBO_MEDIA_ERR_INVALID;
        if (track.type == TURBO_MEDIA_TRACK_AUDIO) {
            media = "audio";
        } else if (track.type == TURBO_MEDIA_TRACK_VIDEO) {
            media = "video";
        }
        APPEND_SDP("m=%s 0 RTP/AVP %d\r\n", media, payload_type);
        if (track.type == TURBO_MEDIA_TRACK_AUDIO && track.channels > 0) {
            APPEND_SDP("a=rtpmap:%d %s/%d/%d\r\n", payload_type, codec, clock_rate, track.channels);
        } else {
            APPEND_SDP("a=rtpmap:%d %s/%d\r\n", payload_type, codec, clock_rate);
        }
        APPEND_SDP("a=control:trackID=%d\r\n", track.track_id);

        memset(mapped, 0, sizeof(*mapped));
        mapped->info = (turbo_media_track_info_t){
            .track_id = track.track_id, .type = track.type,
            .payload_type = track.payload_type, .clock_rate = track.clock_rate,
            .width = track.width, .height = track.height, .framerate = track.framerate,
            .sample_rate = track.sample_rate, .channels = track.channels
        };
        memcpy(mapped->info.codec_name, track.codec_name, sizeof(track.codec_name));
        mapped->rtp_channel = -1;
        mapped->rtcp_channel = -1;
        snprintf(mapped->control,
                 sizeof(mapped->control),
                 "trackID=%d",
                 track.track_id);
        binding->track_count++;
    }

#undef APPEND_SDP
    return TURBO_MEDIA_OK;
}

static int turbo_media_rtsp_adapter_on_options(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    (void)session;
    (void)request;
    (void)user_data;
    return turbo_rtsp_response_options(response, NULL);
}

static int turbo_media_rtsp_adapter_on_announce(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding;
    int rc;

    binding = turbo_media_rtsp_adapter_get_binding(adapter, session, request->uri);
    if (!binding) {
        return turbo_rtsp_response_status(response, 453, "Not Enough Bandwidth");
    }
    if (binding->state != TURBO_MEDIA_RTSP_SESSION_INIT) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }
    rc = turbo_media_rtsp_adapter_parse_announce(session, binding);
    if (rc != TURBO_MEDIA_OK) {
        return turbo_rtsp_response_status(response, 400, "Bad Request");
    }
    binding->state = TURBO_MEDIA_RTSP_SESSION_ANNOUNCED;

    return turbo_rtsp_response_announce(response);
}

static int turbo_media_rtsp_adapter_on_setup(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding;
    turbo_media_rtsp_adapter_track_t *track;
    turbo_rtsp_transport_mode_t mode;
    int rc;

    binding = turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (!binding) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }
    if ((binding->setup_count > 0 || request->session_id[0] != '\0') &&
        !turbo_media_rtsp_adapter_session_matches(binding, request)) {
        return turbo_rtsp_response_status(response, 454, "Session Not Found");
    }

    mode = request->transport_spec.mode;
    if (mode == TURBO_RTSP_TRANSPORT_MODE_UNSPECIFIED) {
        mode = binding->mode != TURBO_RTSP_TRANSPORT_MODE_UNSPECIFIED
                   ? binding->mode
                   : (binding->state == TURBO_MEDIA_RTSP_SESSION_ANNOUNCED
                          ? TURBO_RTSP_TRANSPORT_MODE_RECORD
                          : TURBO_RTSP_TRANSPORT_MODE_PLAY);
    }
    if ((mode == TURBO_RTSP_TRANSPORT_MODE_RECORD &&
         binding->state != TURBO_MEDIA_RTSP_SESSION_ANNOUNCED &&
         binding->state != TURBO_MEDIA_RTSP_SESSION_SETUP) ||
        (mode == TURBO_RTSP_TRANSPORT_MODE_PLAY &&
         binding->state != TURBO_MEDIA_RTSP_SESSION_DESCRIBED &&
         binding->state != TURBO_MEDIA_RTSP_SESSION_SETUP) ||
        (binding->mode != TURBO_RTSP_TRANSPORT_MODE_UNSPECIFIED &&
         binding->mode != mode)) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }
    track = turbo_media_rtsp_adapter_find_setup_track(binding, request->uri);
    if (!track) {
        return turbo_rtsp_response_status(response, 404, "Not Found");
    }
    rc = turbo_media_rtsp_adapter_format_transport(binding, track, request, mode);
    if (rc != TURBO_MEDIA_OK) {
        return turbo_rtsp_response_status(response, 461, "Unsupported Transport");
    }
    binding->mode = mode;
    binding->state = TURBO_MEDIA_RTSP_SESSION_SETUP;

    return turbo_rtsp_response_setup(
        response,
        binding->session_id,
        binding->transport);
}

static int turbo_media_rtsp_adapter_on_record(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding;
    int rc;

    binding = turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (!binding) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }
    if (!turbo_media_rtsp_adapter_session_matches(binding, request)) {
        return turbo_rtsp_response_status(response, 454, "Session Not Found");
    }
    if (binding->state != TURBO_MEDIA_RTSP_SESSION_SETUP ||
        binding->mode != TURBO_RTSP_TRANSPORT_MODE_RECORD ||
        binding->setup_count == 0 || binding->track_count == 0) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }

    if (!binding->publisher) {
        turbo_media_track_info_t tracks[TURBO_MEDIA_RTSP_ADAPTER_MAX_TRACKS];
        size_t i;
        for (i = 0; i < binding->track_count; ++i) {
            tracks[i] = binding->tracks[i].info;
        }
        rc = turbo_media_server_rtsp_open_record_tracks(
            adapter->runtime,
            turbo_media_rtsp_adapter_vhost(adapter),
            binding->presentation_uri,
            tracks,
            binding->track_count,
            &binding->publisher);
        if (rc != TURBO_MEDIA_OK) {
            return turbo_rtsp_response_status(
                response,
                turbo_media_rtsp_adapter_status_from_result(rc),
                NULL);
        }
    }
    binding->state = TURBO_MEDIA_RTSP_SESSION_RECORDING;

    return turbo_rtsp_response_record(response, request->range[0] ? request->range : NULL);
}

static int turbo_media_rtsp_adapter_on_describe(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding;
    turbo_media_source_key_t key;
    int rc;

    binding = turbo_media_rtsp_adapter_get_binding(adapter, session, request->uri);
    if (!binding) {
        return turbo_rtsp_response_status(response, 453, "Not Enough Bandwidth");
    }
    if (binding->state != TURBO_MEDIA_RTSP_SESSION_INIT) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }

    rc = turbo_media_server_rtsp_source_key(
        turbo_media_rtsp_adapter_vhost(adapter),
        request->uri,
        &key);
    if (rc == TURBO_MEDIA_OK) {
        rc = turbo_media_rtsp_adapter_write_sdp(adapter, binding, &key);
    }
    if (rc != TURBO_MEDIA_OK) {
        return turbo_rtsp_response_status(
            response,
            turbo_media_rtsp_adapter_status_from_result(rc),
            NULL);
    }
    snprintf(binding->presentation_uri,
             sizeof(binding->presentation_uri),
             "%s",
             request->uri);
    binding->state = TURBO_MEDIA_RTSP_SESSION_DESCRIBED;

    return turbo_rtsp_response_describe(response, binding->sdp, strlen(binding->sdp));
}

static int turbo_media_rtsp_adapter_on_play(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding;
    int rc;

    binding = turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (!binding) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }
    if (!turbo_media_rtsp_adapter_session_matches(binding, request)) {
        return turbo_rtsp_response_status(response, 454, "Session Not Found");
    }
    if (binding->state != TURBO_MEDIA_RTSP_SESSION_SETUP ||
        binding->mode != TURBO_RTSP_TRANSPORT_MODE_PLAY ||
        binding->setup_count == 0) {
        return turbo_rtsp_response_status(response, 455, "Method Not Valid in This State");
    }

    if (!binding->player) {
        binding->delivery_admitted = 0;
        const turbo_media_delivery_endpoint_t endpoint = {
            .enqueue = turbo_media_rtsp_adapter_frame_to_rtsp,
            .terminal = turbo_media_rtsp_adapter_delivery_terminal,
            .context = binding
        };
        rc = turbo_media_server_rtsp_open_play(
            adapter->runtime,
            turbo_media_rtsp_adapter_vhost(adapter),
            binding->presentation_uri,
            binding->source_generation,
            &endpoint,
            adapter->config.replay_cached,
            &binding->player);
        if (rc != TURBO_MEDIA_OK) {
            /* Source removes a failed replay before returning the original
             * error; no live failure callback runs. A partial replay may have
             * admitted copied records that must not survive a failed PLAY. */
            if (binding->delivery_admitted)
                turbo_media_rtsp_adapter_delivery_terminal(rc, binding);
            return turbo_rtsp_response_status(
                response,
                turbo_media_rtsp_adapter_status_from_result(rc),
                NULL);
        }
    }
    binding->state = TURBO_MEDIA_RTSP_SESSION_PLAYING;

    return turbo_rtsp_response_play(response, request->range[0] ? request->range : NULL, NULL);
}

static int turbo_media_rtsp_adapter_on_get_parameter(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter = user_data;
    turbo_media_rtsp_adapter_session_t *binding =
        turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (!binding || !turbo_media_rtsp_adapter_session_matches(binding, request))
        return turbo_rtsp_response_status(response, 454, "Session Not Found");
    if (turbo_rtsp_session_get_last_message(session)->body_len)
        return turbo_rtsp_response_status(response, 451, "Parameter Not Understood");
    return turbo_rtsp_response_get_parameter(response, NULL, NULL, 0);
}

static int turbo_media_rtsp_adapter_on_teardown(
    turbo_rtsp_session_t *session,
    const turbo_rtsp_request_t *request,
    turbo_rtsp_response_t *response,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding =
        turbo_media_rtsp_adapter_find_binding(adapter, session);
    if (!binding || !turbo_media_rtsp_adapter_session_matches(binding, request)) {
        return turbo_rtsp_response_status(response, 454, "Session Not Found");
    }
    turbo_media_rtsp_adapter_close_binding(binding);
    return turbo_rtsp_response_teardown(response);
}

/* Reuse the native RTCP framing and sender-info parser. Each valid SR
 * is submitted synchronously in wire order; other RTCP feedback remains
 * protocol-local. The publisher channel identifies the negotiated track. */
static int turbo_media_rtsp_adapter_sender_reports(
    turbo_media_protocol_session_t *publisher, int track_id,
    const uint8_t *payload, size_t payload_len) {
    if (!payload || !payload_len) return TURBO_MEDIA_ERR_INVALID;
    for (size_t offset = 0; offset < payload_len;) {
        turbo_rtsp_rtcp_header_t header;
        size_t consumed;
        const uint8_t *packet = payload + offset;
        if (turbo_rtsp_rtcp_next_packet(packet, payload_len - offset,
                &header, &consumed) != 0 ||
            (header.padding && consumed != payload_len - offset))
            return TURBO_MEDIA_ERR_INVALID;
        if (header.packet_type == TURBO_RTSP_RTCP_SR) {
            turbo_rtsp_rtcp_sender_info_t info;
            const size_t required = TURBO_RTSP_RTCP_SENDER_INFO_SIZE +
                (size_t)header.count * TURBO_RTSP_RTCP_REPORT_BLOCK_SIZE;
            if (header.payload_len < required ||
                turbo_rtsp_rtcp_parse_sender_info(packet + TURBO_RTSP_RTCP_HEADER_SIZE,
                    header.payload_len, &info) != 0)
                return TURBO_MEDIA_ERR_INVALID;
            const int rc = turbo_media_server_protocol_session_sender_report(
                publisher, track_id, info.ssrc, info.ntp_timestamp, info.rtp_timestamp);
            if (rc != TURBO_MEDIA_OK) return rc;
        }
        offset += consumed;
    }
    return TURBO_MEDIA_OK;
}

static int turbo_media_rtsp_adapter_on_interleaved(
    turbo_rtsp_session_t *session,
    uint8_t channel,
    const uint8_t *payload,
    size_t payload_len,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding =
        turbo_media_rtsp_adapter_find_binding(adapter, session);

    size_t i;

    if (!binding || !binding->publisher ||
        binding->state != TURBO_MEDIA_RTSP_SESSION_RECORDING) return -1;
    for (i = 0; i < binding->track_count; ++i) {
        turbo_media_rtsp_adapter_track_t *track = &binding->tracks[i];
        if (!track->setup) continue;
        if (track->rtcp_channel == (int)channel)
            return turbo_media_rtsp_adapter_sender_reports(
                binding->publisher, track->info.track_id, payload, payload_len);
        if (track->rtp_channel == (int)channel) {
            return turbo_media_server_protocol_session_publish_rtp(
                binding->publisher, track->info.track_id, payload, payload_len);
        }
    }
    return -1;
}

static void turbo_media_rtsp_adapter_on_session_close(
    turbo_rtsp_session_t *session,
    void *user_data) {
    turbo_media_rtsp_server_adapter_t *adapter =
        (turbo_media_rtsp_server_adapter_t *)user_data;
    turbo_media_rtsp_adapter_session_t *binding =
        turbo_media_rtsp_adapter_find_binding(adapter, session);

    turbo_media_rtsp_adapter_close_binding(binding);
}

turbo_media_rtsp_server_adapter_t *turbo_media_server_rtsp_adapter_create(
    turbo_media_server_runtime_t *runtime,
    const turbo_rtsp_server_config_t *rtsp_config,
    const turbo_media_rtsp_server_adapter_config_t *adapter_config) {
    turbo_media_rtsp_server_adapter_t *adapter;

    if (!runtime) return NULL;

    adapter = (turbo_media_rtsp_server_adapter_t *)calloc(1, sizeof(*adapter));
    if (!adapter) return NULL;

    adapter->runtime = runtime;
    if (adapter_config) adapter->config = *adapter_config;
    if (adapter->config.vhost) {
        snprintf(adapter->vhost, sizeof(adapter->vhost), "%s", adapter->config.vhost);
    }
    if (adapter->config.session_id) {
        snprintf(adapter->session_id, sizeof(adapter->session_id), "%s", adapter->config.session_id);
    }

    adapter->handlers.on_options = turbo_media_rtsp_adapter_on_options;
    adapter->handlers.on_describe = turbo_media_rtsp_adapter_on_describe;
    adapter->handlers.on_setup = turbo_media_rtsp_adapter_on_setup;
    adapter->handlers.on_play = turbo_media_rtsp_adapter_on_play;
    adapter->handlers.on_get_parameter = turbo_media_rtsp_adapter_on_get_parameter;
    adapter->handlers.on_teardown = turbo_media_rtsp_adapter_on_teardown;
    adapter->handlers.on_announce = turbo_media_rtsp_adapter_on_announce;
    adapter->handlers.on_record = turbo_media_rtsp_adapter_on_record;
    adapter->handlers.on_interleaved_frame = turbo_media_rtsp_adapter_on_interleaved;
    adapter->handlers.on_session_close = turbo_media_rtsp_adapter_on_session_close;

    adapter->rtsp_server = turbo_rtsp_server_create(
        rtsp_config,
        &adapter->handlers,
        adapter);
    if (!adapter->rtsp_server) {
        free(adapter);
        return NULL;
    }

    return adapter;
}

void turbo_media_server_rtsp_adapter_destroy(
    turbo_media_rtsp_server_adapter_t *adapter) {
    size_t i;

    if (!adapter) return;

    turbo_media_server_rtsp_adapter_stop(adapter);
    turbo_rtsp_server_destroy(adapter->rtsp_server);
    for (i = 0; i < TURBO_MEDIA_RTSP_ADAPTER_MAX_SESSIONS; ++i) {
        turbo_media_rtsp_adapter_close_binding(&adapter->sessions[i]);
    }
    free(adapter);
}

int turbo_media_server_rtsp_adapter_start(
    turbo_media_rtsp_server_adapter_t *adapter) {
    if (!adapter || !adapter->rtsp_server) return TURBO_MEDIA_ERR_INVALID;
    return turbo_rtsp_server_start(adapter->rtsp_server) == 0
               ? TURBO_MEDIA_OK
               : TURBO_MEDIA_ERR_STATE;
}

int turbo_media_server_rtsp_adapter_stop(
    turbo_media_rtsp_server_adapter_t *adapter) {
    if (!adapter || !adapter->rtsp_server) return TURBO_MEDIA_ERR_INVALID;
    turbo_rtsp_server_stop(adapter->rtsp_server);
    return TURBO_MEDIA_OK;
}

turbo_rtsp_server_t *turbo_media_server_rtsp_adapter_rtsp_server(
    turbo_media_rtsp_server_adapter_t *adapter) {
    return adapter ? adapter->rtsp_server : NULL;
}

#endif /* TURBO_MEDIA_HAS_RTSP */
