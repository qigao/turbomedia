#include "turbo_media_webrtc.h"
#include "turbo_media_webrtc_backend.h"
#include <threads/threads.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define TURBO_MEDIA_WEBRTC_MAX_TRACKS 8
#define TURBO_MEDIA_WEBRTC_RTP_HEADER_SIZE 12

enum {
    RTC_DEFAULT_SEND_CAPACITY = 256,
    RTC_MAX_SEND_CAPACITY = 4096,
    RTC_DEFAULT_SEND_BYTES = 4 * 1024 * 1024,
    RTC_MAX_SEND_BYTES = 64 * 1024 * 1024,
    RTC_MAX_RTP_BYTES = 65535
};

typedef struct {
    turbo_media_webrtc_backend_track_t *track;
    uint8_t *data;
    size_t size;
} rtc_send_packet_t;

typedef struct {
    turbo_media_webrtc_backend_track_t *track;
    turbo_media_track_metadata_t info;
} turbo_media_webrtc_track_binding_t;

struct turbo_media_webrtc_session_s {
    turbo_media_server_runtime_t *runtime;
    turbo_media_webrtc_role_t role;
    turbo_media_source_key_t key;
    const turbo_media_webrtc_backend_ops_t *backend;
    turbo_media_webrtc_backend_peer_t *peer;
    turbo_media_protocol_session_t *protocol_session;
    turbo_media_webrtc_track_binding_t tracks[TURBO_MEDIA_WEBRTC_MAX_TRACKS];
    size_t track_count;
    turbo_media_webrtc_peer_state_t state;
    int last_error;
    int replay_cached;
    uint32_t source_generation;
    /* Only the media owner enqueues; only this session's owner pumps.
     * The byte budget includes an in-flight send until it settles. */
    sync_mutex_t send_mutex;
    rtc_send_packet_t *send_queue;
    size_t send_capacity;
    size_t send_max_bytes;
    size_t max_rtp_bytes;
    size_t send_head;
    size_t send_count;
    size_t send_bytes;
    int send_error;
    int closing;
    turbo_media_webrtc_ice_candidate_cb on_ice_candidate;
    turbo_media_webrtc_state_cb on_state;
    void *user_data;
};

static int rtc_backend_valid(const turbo_media_webrtc_backend_ops_t *backend) {
    return backend && backend->create && backend->destroy &&
           backend->add_send_track && backend->set_remote_offer &&
           backend->create_answer && backend->add_ice_candidate &&
           backend->start_track && backend->send_rtp && backend->pump;
}

static int rtc_role_valid(turbo_media_webrtc_role_t role) {
    return role == TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER ||
           role == TURBO_MEDIA_WEBRTC_ROLE_PLAYER;
}

static int rtc_codec_equal(const char *lhs, const char *rhs) {
    unsigned char a;
    unsigned char b;

    if (!lhs || !rhs) return 0;
    while (*lhs && *rhs) {
        a = (unsigned char)*lhs++;
        b = (unsigned char)*rhs++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return 0;
    }
    return *lhs == '\0' && *rhs == '\0';
}

static const uint8_t *rtc_rtp_payload(const uint8_t *packet,
                                      size_t packet_len,
                                      size_t *payload_len) {
    size_t offset;
    size_t extension_words;

    if (!packet || packet_len < TURBO_MEDIA_WEBRTC_RTP_HEADER_SIZE ||
        (packet[0] >> 6) != 2) {
        return NULL;
    }

    offset = TURBO_MEDIA_WEBRTC_RTP_HEADER_SIZE + (size_t)(packet[0] & 0x0F) * 4;
    if (offset > packet_len) return NULL;

    if ((packet[0] & 0x10) != 0) {
        if (packet_len - offset < 4) return NULL;
        extension_words = ((size_t)packet[offset + 2] << 8) | packet[offset + 3];
        if (extension_words > (SIZE_MAX - offset - 4) / 4) return NULL;
        offset += 4 + extension_words * 4;
        if (offset > packet_len) return NULL;
    }

    *payload_len = packet_len - offset;
    return packet + offset;
}

static int rtc_h264_keyframe(const uint8_t *payload, size_t payload_len) {
    uint8_t nal_type;
    size_t offset;

    if (!payload || payload_len == 0) return 0;
    nal_type = (uint8_t)(payload[0] & 0x1F);
    if (nal_type == 5) return 1;
    if (nal_type == 28 && payload_len > 1) {
        return (payload[1] & 0x80) != 0 && (payload[1] & 0x1F) == 5;
    }
    if (nal_type != 24) return 0;

    offset = 1;
    while (payload_len - offset >= 2) {
        size_t nal_size = ((size_t)payload[offset] << 8) | payload[offset + 1];
        offset += 2;
        if (nal_size > payload_len - offset) return 0;
        if (nal_size > 0 && (payload[offset] & 0x1F) == 5) return 1;
        offset += nal_size;
    }
    return 0;
}

static int rtc_h265_keyframe(const uint8_t *payload, size_t payload_len) {
    uint8_t nal_type;

    if (!payload || payload_len < 2) return 0;
    nal_type = (uint8_t)((payload[0] >> 1) & 0x3F);
    if (nal_type >= 19 && nal_type <= 21) return 1;
    if (nal_type == 49 && payload_len > 2) {
        nal_type = (uint8_t)(payload[2] & 0x3F);
        return (payload[2] & 0x80) != 0 && nal_type >= 19 && nal_type <= 21;
    }
    return 0;
}

static int rtc_vp8_keyframe(const uint8_t *payload, size_t payload_len) {
    size_t offset = 1;
    uint8_t descriptor;

    if (!payload || payload_len < 2) return 0;
    descriptor = payload[0];
    if ((descriptor & 0x80) != 0) {
        uint8_t extension;
        if (offset >= payload_len) return 0;
        extension = payload[offset++];
        if ((extension & 0x80) != 0) {
            if (offset >= payload_len) return 0;
            if ((payload[offset++] & 0x80) != 0) {
                if (offset >= payload_len) return 0;
                offset++;
            }
        }
        if ((extension & 0x40) != 0) {
            if (offset >= payload_len) return 0;
            offset++;
        }
        if ((extension & 0x30) != 0) {
            if (offset >= payload_len) return 0;
            offset++;
        }
    }
    if (offset >= payload_len) return 0;
    return (descriptor & 0x10) != 0 && (payload[offset] & 0x01) == 0;
}

static int rtc_packet_is_keyframe(const char *codec_name,
                                  const uint8_t *packet,
                                  size_t packet_len) {
    const uint8_t *payload;
    size_t payload_len;

    payload = rtc_rtp_payload(packet, packet_len, &payload_len);
    if (!payload) return 0;
    if (rtc_codec_equal(codec_name, "h264")) {
        return rtc_h264_keyframe(payload, payload_len);
    }
    if (rtc_codec_equal(codec_name, "h265") ||
        rtc_codec_equal(codec_name, "hevc")) {
        return rtc_h265_keyframe(payload, payload_len);
    }
    if (rtc_codec_equal(codec_name, "vp8")) {
        return rtc_vp8_keyframe(payload, payload_len);
    }
    if (rtc_codec_equal(codec_name, "vp9")) {
        return payload_len > 0 && (payload[0] & 0x48) == 0x08;
    }
    return 0;
}

static turbo_media_webrtc_track_binding_t *rtc_find_binding_by_track(
    turbo_media_webrtc_session_t *session,
    turbo_media_webrtc_backend_track_t *track) {
    size_t i;

    for (i = 0; i < session->track_count; ++i) {
        if (session->tracks[i].track == track) return &session->tracks[i];
    }
    return NULL;
}

static turbo_media_webrtc_track_binding_t *rtc_find_binding_by_id(
    turbo_media_webrtc_session_t *session,
    int track_id) {
    size_t i;

    for (i = 0; i < session->track_count; ++i) {
        if (session->tracks[i].info.track_id == track_id) return &session->tracks[i];
    }
    return NULL;
}

static int rtc_store_binding(turbo_media_webrtc_session_t *session,
                             turbo_media_webrtc_backend_track_t *track,
                             const turbo_media_track_metadata_t *info) {
    turbo_media_webrtc_track_binding_t *binding;

    if (!track || !info->codec_name[0]) {
        return TURBO_MEDIA_ERR_INVALID;
    }
    if (session->track_count >= TURBO_MEDIA_WEBRTC_MAX_TRACKS) {
        return TURBO_MEDIA_ERR_FULL;
    }
    if (rtc_find_binding_by_id(session, info->track_id)) return TURBO_MEDIA_ERR_EXISTS;

    binding = &session->tracks[session->track_count++];
    binding->track = track;
    binding->info = *info;
    return TURBO_MEDIA_OK;
}

static int rtc_backend_track_to_media(
    const turbo_media_webrtc_backend_track_info_t *backend_track,
    turbo_media_track_metadata_t *track) {
    if (!backend_track || !track || backend_track->track_id < 0 ||
        !backend_track->codec_name[0]) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    memset(track, 0, sizeof(*track));
    track->track_id = backend_track->track_id;
    if (backend_track->type == TURBO_MEDIA_WEBRTC_BACKEND_TRACK_AUDIO) {
        track->type = TURBO_MEDIA_TRACK_AUDIO;
    } else if (backend_track->type == TURBO_MEDIA_WEBRTC_BACKEND_TRACK_VIDEO) {
        track->type = TURBO_MEDIA_TRACK_VIDEO;
    } else {
        return TURBO_MEDIA_ERR_INVALID;
    }
    strncpy(track->codec_name, backend_track->codec_name,
            sizeof(track->codec_name) - 1);
    track->payload_type = backend_track->payload_type;
    track->clock_rate = backend_track->clock_rate;
    track->width = backend_track->width;
    track->height = backend_track->height;
    track->framerate = backend_track->framerate;
    track->sample_rate = backend_track->sample_rate;
    track->channels = backend_track->channels;
    return TURBO_MEDIA_OK;
}

static int rtc_media_track_to_backend(
    const turbo_media_track_metadata_t *track,
    turbo_media_webrtc_backend_track_info_t *backend_track) {
    if (!track || !backend_track || track->track_id < 0 || !track->codec_name[0]) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    memset(backend_track, 0, sizeof(*backend_track));
    backend_track->track_id = track->track_id;
    if (track->type == TURBO_MEDIA_TRACK_AUDIO) {
        backend_track->type = TURBO_MEDIA_WEBRTC_BACKEND_TRACK_AUDIO;
    } else if (track->type == TURBO_MEDIA_TRACK_VIDEO) {
        backend_track->type = TURBO_MEDIA_WEBRTC_BACKEND_TRACK_VIDEO;
    } else {
        return TURBO_MEDIA_ERR_INVALID;
    }
    strncpy(backend_track->codec_name, track->codec_name,
            sizeof(backend_track->codec_name) - 1);
    backend_track->payload_type = track->payload_type;
    backend_track->clock_rate = track->clock_rate;
    backend_track->width = track->width;
    backend_track->height = track->height;
    backend_track->framerate = track->framerate;
    backend_track->sample_rate = track->sample_rate;
    backend_track->channels = track->channels;
    return TURBO_MEDIA_OK;
}

static int rtc_open_publisher(turbo_media_webrtc_session_t *session) {
    turbo_media_track_info_t tracks[TURBO_MEDIA_WEBRTC_MAX_TRACKS];
    if (!session->track_count) return TURBO_MEDIA_ERR_INVALID;
    for (size_t i = 0; i < session->track_count; ++i) {
        const turbo_media_track_metadata_t *info = &session->tracks[i].info;
        tracks[i] = (turbo_media_track_info_t){
            .track_id = info->track_id, .type = info->type,
            .payload_type = info->payload_type, .clock_rate = info->clock_rate,
            .width = info->width, .height = info->height, .framerate = info->framerate,
            .sample_rate = info->sample_rate, .channels = info->channels
        };
        memcpy(tracks[i].codec_name, info->codec_name, sizeof(info->codec_name));
    }
    const turbo_media_protocol_session_config_t config = {
        .protocol = TURBO_MEDIA_PROTOCOL_WEBRTC,
        .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
        .key = session->key, .tracks = tracks, .track_count = session->track_count
    };
    return turbo_media_server_protocol_session_open(
        session->runtime, &config, &session->protocol_session);
}

static int rtc_enqueue_player_packet(const turbo_media_frame_t *frame, void *user_data) {
    turbo_media_webrtc_session_t *session = user_data;
    turbo_media_webrtc_track_binding_t *binding =
        rtc_find_binding_by_id(session, frame->track_id);
    if (!binding) return TURBO_MEDIA_ERR_NOT_FOUND;
    if (!frame->size || !frame->data) return TURBO_MEDIA_ERR_INVALID;
    if (frame->size > session->max_rtp_bytes) return TURBO_MEDIA_ERR_FULL;

    sync_mutex_lock(&session->send_mutex);
    if (session->send_error != TURBO_MEDIA_OK) {
        const int rc = session->send_error;
        sync_mutex_unlock(&session->send_mutex);
        return rc;
    }
    if (session->send_count == session->send_capacity ||
        frame->size > session->send_max_bytes - session->send_bytes) {
        sync_mutex_unlock(&session->send_mutex);
        return TURBO_MEDIA_ERR_FULL;
    }
    uint8_t *copy = malloc(frame->size);
    if (!copy) {
        sync_mutex_unlock(&session->send_mutex);
        return TURBO_MEDIA_ERR_NOMEM;
    }
    memcpy(copy, frame->data, frame->size);
    const size_t tail = (session->send_head + session->send_count) % session->send_capacity;
    session->send_queue[tail] = (rtc_send_packet_t){binding->track, copy, frame->size};
    ++session->send_count;
    session->send_bytes += frame->size;
    sync_mutex_unlock(&session->send_mutex);
    return TURBO_MEDIA_OK;
}

/* Caller holds send_mutex, or has settled unsubscription and owns the
 * entire queue. The active send is not in the ring; its bytes settle on
 * the player owner after send_rtp returns. */
static void rtc_cancel_pending_packets(turbo_media_webrtc_session_t *session) {
    while (session->send_count) {
        rtc_send_packet_t *packet = &session->send_queue[session->send_head];
        session->send_bytes -= packet->size;
        free(packet->data);
        session->send_head = (session->send_head + 1) % session->send_capacity;
        --session->send_count;
    }
}

static void rtc_player_delivery_terminal(int status, void *context) {
    turbo_media_webrtc_session_t *session = context;
    sync_mutex_lock(&session->send_mutex);
    if (session->send_error == TURBO_MEDIA_OK)
        session->send_error = status == TURBO_MEDIA_OK
            ? TURBO_MEDIA_ERR_SOURCE_ENDED : status;
    rtc_cancel_pending_packets(session);
    sync_mutex_unlock(&session->send_mutex);
}

/* Execute sends on the WebRTC owner only. A failed send is terminal, not a
 * retry or an ambiguous failure retroactively attributed to the publisher. */
static int rtc_drain_player_packets(turbo_media_webrtc_session_t *session) {
    for (size_t i = 0; i < session->send_capacity; ++i) {
        sync_mutex_lock(&session->send_mutex);
        if (session->send_error != TURBO_MEDIA_OK || !session->send_count) {
            const int error = session->send_error;
            sync_mutex_unlock(&session->send_mutex);
            return error;
        }
        rtc_send_packet_t packet = session->send_queue[session->send_head];
        session->send_head = (session->send_head + 1) % session->send_capacity;
        --session->send_count;
        sync_mutex_unlock(&session->send_mutex);

        int rc = session->backend->send_rtp(packet.track, packet.data, packet.size);
        free(packet.data);
        sync_mutex_lock(&session->send_mutex);
        session->send_bytes -= packet.size;
        if (rc != 0 && session->send_error == TURBO_MEDIA_OK) {
            session->send_error = TURBO_MEDIA_ERR_STATE;
            rtc_cancel_pending_packets(session);
        }
        const int error = session->send_error;
        sync_mutex_unlock(&session->send_mutex);
        if (error != TURBO_MEDIA_OK) return error;
    }
    return TURBO_MEDIA_OK;
}

static int rtc_initialize_send_queue(turbo_media_webrtc_session_t *session,
                                     const turbo_media_webrtc_session_config_t *config) {
    session->send_capacity = config->send_queue_capacity
        ? config->send_queue_capacity : RTC_DEFAULT_SEND_CAPACITY;
    session->send_max_bytes = config->send_queue_max_bytes
        ? config->send_queue_max_bytes : RTC_DEFAULT_SEND_BYTES;
    if (session->send_capacity > RTC_MAX_SEND_CAPACITY ||
        session->send_max_bytes > RTC_MAX_SEND_BYTES)
        return TURBO_MEDIA_ERR_INVALID;
    session->send_queue = calloc(session->send_capacity, sizeof(*session->send_queue));
    if (!session->send_queue) return TURBO_MEDIA_ERR_NOMEM;
    sync_mutex_init(&session->send_mutex);
    if (!session->send_mutex) return TURBO_MEDIA_ERR_NOMEM;
    return TURBO_MEDIA_OK;
}

static void rtc_release_send_queue(turbo_media_webrtc_session_t *session) {
    /* Unsubscription has settled before this runs, so no producer can
     * reference the queue. Cancel any unsent admissions; never replay them. */
    rtc_cancel_pending_packets(session);
    free(session->send_queue);
    sync_mutex_destroy(&session->send_mutex);
}

static int rtc_open_player(turbo_media_webrtc_session_t *session) {
    turbo_media_protocol_session_config_t config;

    if (session->protocol_session) return TURBO_MEDIA_OK;
    memset(&config, 0, sizeof(config));
    config.protocol = TURBO_MEDIA_PROTOCOL_WEBRTC;
    config.role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER;
    config.key = session->key;
    config.source_generation = session->source_generation;
    config.delivery = (turbo_media_delivery_endpoint_t){
        .enqueue = rtc_enqueue_player_packet,
        .terminal = rtc_player_delivery_terminal,
        .context = session
    };
    config.replay_cached = session->replay_cached;
    return turbo_media_server_protocol_session_open(
        session->runtime, &config, &session->protocol_session);
}

static void rtc_backend_state(void *user_data, int state_value) {
    turbo_media_webrtc_session_t *session = (turbo_media_webrtc_session_t *)user_data;
    turbo_media_webrtc_peer_state_t state;
    size_t i;
    int rc = TURBO_MEDIA_OK;

    if (!session || session->closing || state_value < TURBO_MEDIA_WEBRTC_PEER_NEW ||
        state_value > TURBO_MEDIA_WEBRTC_PEER_CLOSED) {
        return;
    }

    state = (turbo_media_webrtc_peer_state_t)state_value;
    if (state == TURBO_MEDIA_WEBRTC_PEER_CONNECTED &&
        session->role == TURBO_MEDIA_WEBRTC_ROLE_PLAYER) {
        for (i = 0; i < session->track_count; ++i) {
            if (session->backend->start_track(session->tracks[i].track) != 0) {
                rc = TURBO_MEDIA_ERR_STATE;
                break;
            }
        }
        if (rc == TURBO_MEDIA_OK) rc = rtc_open_player(session);
        if (rc != TURBO_MEDIA_OK) {
            session->last_error = rc;
            state = TURBO_MEDIA_WEBRTC_PEER_FAILED;
        }
    }

    session->state = state;
    if (session->on_state) session->on_state(session, state, session->user_data);
}

static void rtc_backend_ice_candidate(void *user_data, const char *candidate) {
    turbo_media_webrtc_session_t *session = (turbo_media_webrtc_session_t *)user_data;

    if (!session || session->closing || !candidate) return;
    if (session->on_ice_candidate) {
        session->on_ice_candidate(session, candidate, session->user_data);
    }
}

static int rtc_backend_remote_track(
    void *user_data,
    turbo_media_webrtc_backend_track_t *backend_track,
    const turbo_media_webrtc_backend_track_info_t *backend_info) {
    turbo_media_webrtc_session_t *session = (turbo_media_webrtc_session_t *)user_data;
    turbo_media_track_metadata_t track;
    int rc;

    if (!session || session->closing || session->protocol_session ||
        session->role != TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER) {
        return TURBO_MEDIA_ERR_STATE;
    }

    rc = rtc_backend_track_to_media(backend_info, &track);
    if (rc == TURBO_MEDIA_OK)
        rc = rtc_store_binding(session, backend_track, &track);
    if (rc != TURBO_MEDIA_OK) session->last_error = rc;
    return rc;
}

static int rtc_backend_rtp(void *user_data,
                           turbo_media_webrtc_backend_track_t *backend_track,
                           const uint8_t *packet,
                           size_t packet_len) {
    turbo_media_webrtc_session_t *session = (turbo_media_webrtc_session_t *)user_data;
    turbo_media_webrtc_track_binding_t *binding;
    turbo_media_frame_t frame;
    uint32_t timestamp;
    int rc;

    if (!session || session->closing || !session->protocol_session ||
        !packet || packet_len < TURBO_MEDIA_WEBRTC_RTP_HEADER_SIZE) {
        return TURBO_MEDIA_ERR_INVALID;
    }
    binding = rtc_find_binding_by_track(session, backend_track);
    if (!binding) return TURBO_MEDIA_ERR_NOT_FOUND;

    timestamp = ((uint32_t)packet[4] << 24) |
                ((uint32_t)packet[5] << 16) |
                ((uint32_t)packet[6] << 8) |
                packet[7];
    memset(&frame, 0, sizeof(frame));
    frame.track_id = binding->info.track_id;
    frame.data = packet;
    frame.size = packet_len;
    frame.pts = timestamp;
    frame.dts = timestamp;
    frame.is_keyframe = rtc_packet_is_keyframe(
        binding->info.codec_name, packet, packet_len);

    rc = turbo_media_server_protocol_session_publish(
        session->protocol_session, &frame);
    if (rc != TURBO_MEDIA_OK) session->last_error = rc;
    return rc;
}

static int rtc_add_player_tracks(turbo_media_webrtc_session_t *session) {
    turbo_media_track_metadata_t tracks[TURBO_MEDIA_WEBRTC_MAX_TRACKS];
    turbo_media_source_description_t description;
    size_t i;
    int added = 0;
    int rc = turbo_media_server_runtime_describe_source(
        session->runtime, &session->key, tracks, TURBO_MEDIA_WEBRTC_MAX_TRACKS,
        &description);
    if (rc != TURBO_MEDIA_OK) return rc;
    session->source_generation = description.generation;

    for (i = 0; i < description.track_count; ++i) {
        const turbo_media_track_metadata_t track = tracks[i];
        turbo_media_webrtc_backend_track_info_t backend_info;
        turbo_media_webrtc_backend_track_t *backend_track = NULL;
        rc = rtc_media_track_to_backend(&track, &backend_info);
        if (rc == TURBO_MEDIA_ERR_INVALID && track.type == TURBO_MEDIA_TRACK_DATA) {
            continue;
        }
        if (rc != TURBO_MEDIA_OK) return rc;
        if (session->backend->add_send_track(
                session->peer, &backend_info, &backend_track) != 0 ||
            !backend_track) {
            return TURBO_MEDIA_ERR_STATE;
        }
        rc = rtc_store_binding(session, backend_track, &track);
        if (rc != TURBO_MEDIA_OK) return rc;
        added++;
    }
    return added > 0 ? TURBO_MEDIA_OK : TURBO_MEDIA_ERR_NOT_FOUND;
}

int turbo_media_webrtc_session_create_with_backend(
    const turbo_media_webrtc_session_config_t *config,
    const turbo_media_webrtc_backend_ops_t *backend,
    char *answer_sdp,
    size_t answer_sdp_capacity,
    size_t *answer_sdp_length,
    turbo_media_webrtc_session_t **session) {
    turbo_media_webrtc_backend_config_t backend_config;
    turbo_media_webrtc_session_t *created;
    int rc;

    if (!config || !config->runtime || !rtc_role_valid(config->role) ||
        !config->remote_offer_sdp || !config->remote_offer_sdp[0] ||
        !answer_sdp || answer_sdp_capacity == 0 || !session ||
        !rtc_backend_valid(backend) ||
        config->stun_server_count > (size_t)INT_MAX ||
        config->turn_server_count > (size_t)INT_MAX ||
        config->max_rtp_packet_bytes > RTC_MAX_RTP_BYTES ||
        (config->role == TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER &&
         (config->send_queue_capacity || config->send_queue_max_bytes))) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    *session = NULL;
    if (answer_sdp_length) *answer_sdp_length = 0;
    created = (turbo_media_webrtc_session_t *)calloc(1, sizeof(*created));
    if (!created) return TURBO_MEDIA_ERR_NOMEM;

    created->runtime = config->runtime;
    created->role = config->role;
    created->backend = backend;
    created->state = TURBO_MEDIA_WEBRTC_PEER_NEW;
    created->replay_cached = config->replay_cached;
    created->on_ice_candidate = config->on_ice_candidate;
    created->on_state = config->on_state;
    created->user_data = config->user_data;
    created->max_rtp_bytes = config->max_rtp_packet_bytes
        ? config->max_rtp_packet_bytes : RTC_MAX_RTP_BYTES;

    if (created->role == TURBO_MEDIA_WEBRTC_ROLE_PLAYER) {
        rc = rtc_initialize_send_queue(created, config);
        if (rc != TURBO_MEDIA_OK) goto cleanup;
    }

    rc = turbo_media_webrtc_source_key(config->default_vhost,
                                    config->resource_path,
                                    config->query,
                                    &created->key);
    if (rc != TURBO_MEDIA_OK) goto cleanup;

    memset(&backend_config, 0, sizeof(backend_config));
    backend_config.stun_servers = config->stun_servers;
    backend_config.stun_server_count = config->stun_server_count;
    backend_config.turn_servers = config->turn_servers;
    backend_config.turn_server_count = config->turn_server_count;
    backend_config.allow_loopback = config->allow_loopback;
    backend_config.accept_remote_tracks =
        config->role == TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER;
    backend_config.max_rtp_packet_bytes = created->max_rtp_bytes;
    backend_config.on_state = rtc_backend_state;
    backend_config.on_ice_candidate = rtc_backend_ice_candidate;
    backend_config.on_remote_track = rtc_backend_remote_track;
    backend_config.on_rtp = rtc_backend_rtp;
    backend_config.user_data = created;

    created->peer = backend->create(&backend_config);
    if (!created->peer) {
        rc = TURBO_MEDIA_ERR_STATE;
        goto cleanup;
    }

    if (backend->set_remote_offer(created->peer, config->remote_offer_sdp) != 0) {
        rc = created->last_error != TURBO_MEDIA_OK
                 ? created->last_error
                 : TURBO_MEDIA_ERR_INVALID;
        goto cleanup;
    }
    if (created->last_error != TURBO_MEDIA_OK) {
        rc = created->last_error;
        goto cleanup;
    }
    if (created->role == TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER) {
        rc = rtc_open_publisher(created);
    } else {
        rc = rtc_add_player_tracks(created);
    }
    if (rc != TURBO_MEDIA_OK) goto cleanup;
    if (backend->create_answer(created->peer,
                               answer_sdp,
                               answer_sdp_capacity,
                               answer_sdp_length) != 0) {
        rc = TURBO_MEDIA_ERR_STATE;
        goto cleanup;
    }

    *session = created;
    return TURBO_MEDIA_OK;

cleanup:
    created->last_error = rc;
    turbo_media_webrtc_session_destroy(created);
    return rc;
}

int turbo_media_webrtc_session_create(
    const turbo_media_webrtc_session_config_t *config,
    char *answer_sdp,
    size_t answer_sdp_capacity,
    size_t *answer_sdp_length,
    turbo_media_webrtc_session_t **session) {
    return turbo_media_webrtc_session_create_with_backend(
        config,
        turbo_media_webrtc_internal_backend(),
        answer_sdp,
        answer_sdp_capacity,
        answer_sdp_length,
        session);
}

void turbo_media_webrtc_session_destroy(turbo_media_webrtc_session_t *session) {
    if (!session || session->closing) return;

    session->closing = 1;
    if (session->protocol_session) {
        turbo_media_server_protocol_session_close(session->protocol_session);
        session->protocol_session = NULL;
    }
    if (session->peer) {
        session->backend->destroy(session->peer);
        session->peer = NULL;
    }
    rtc_release_send_queue(session);
    session->state = TURBO_MEDIA_WEBRTC_PEER_CLOSED;
    free(session);
}

int turbo_media_webrtc_session_add_ice_candidate(
    turbo_media_webrtc_session_t *session,
    const char *candidate) {
    if (!session || session->closing || !session->peer ||
        !candidate || !candidate[0]) {
        return TURBO_MEDIA_ERR_INVALID;
    }
    if (session->backend->add_ice_candidate(session->peer, candidate) != 0) {
        session->last_error = TURBO_MEDIA_ERR_INVALID;
        return TURBO_MEDIA_ERR_INVALID;
    }
    return TURBO_MEDIA_OK;
}

static int rtc_finish_player(turbo_media_webrtc_session_t *session, int status) {
    /* The Runtime callback only seals the queue. This owner settles the
     * subscription and transport, and no callback can reopen the old peer. */
    turbo_media_server_protocol_session_close(session->protocol_session);
    session->protocol_session = NULL;
    session->last_error = status;
    session->state = status == TURBO_MEDIA_ERR_SOURCE_ENDED
        ? TURBO_MEDIA_WEBRTC_PEER_CLOSED : TURBO_MEDIA_WEBRTC_PEER_FAILED;
    session->closing = 1;
    session->backend->destroy(session->peer);
    session->peer = NULL;
    session->closing = 0;
    if (session->on_state)
        session->on_state(session, session->state, session->user_data);
    return status;
}

static int rtc_player_send_status(turbo_media_webrtc_session_t *session) {
    sync_mutex_lock(&session->send_mutex);
    const int status = session->send_error;
    sync_mutex_unlock(&session->send_mutex);
    return status;
}

int turbo_media_webrtc_session_pump(turbo_media_webrtc_session_t *session) {
    if (!session || session->closing) return TURBO_MEDIA_ERR_INVALID;
    if (session->last_error != TURBO_MEDIA_OK) return session->last_error;
    if (!session->peer) return TURBO_MEDIA_ERR_INVALID;
    if (session->role == TURBO_MEDIA_WEBRTC_ROLE_PLAYER && session->protocol_session) {
        const int status = rtc_player_send_status(session);
        if (status != TURBO_MEDIA_OK) return rtc_finish_player(session, status);
    }
    if (session->backend->pump(session->peer) != 0) {
        if (session->last_error == TURBO_MEDIA_OK) {
            session->last_error = TURBO_MEDIA_ERR_STATE;
        }
        return session->last_error;
    }
    if (session->last_error != TURBO_MEDIA_OK) return session->last_error;
    if (session->role == TURBO_MEDIA_WEBRTC_ROLE_PLAYER && session->protocol_session) {
        const int status = session->state == TURBO_MEDIA_WEBRTC_PEER_CONNECTED
            ? rtc_drain_player_packets(session) : rtc_player_send_status(session);
        if (status != TURBO_MEDIA_OK) return rtc_finish_player(session, status);
    }
    return TURBO_MEDIA_OK;
}

turbo_media_webrtc_peer_state_t turbo_media_webrtc_session_state(
    const turbo_media_webrtc_session_t *session) {
    return session ? session->state : TURBO_MEDIA_WEBRTC_PEER_CLOSED;
}

int turbo_media_webrtc_session_last_error(
    const turbo_media_webrtc_session_t *session) {
    return session ? session->last_error : TURBO_MEDIA_ERR_INVALID;
}

const turbo_media_source_key_t *turbo_media_webrtc_session_key(
    const turbo_media_webrtc_session_t *session) {
    return session && !session->closing ? &session->key : NULL;
}
