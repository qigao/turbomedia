#include "sfu_node/server.h"
#include "sfu_node/http_api.h"
#include "sfu_call_prompt.h"
#include "turbo_recorder.h"
#include "turbo_sfu_node.h"
#include "turbo_media_revocation_projection.h"
#include "turbo_peer_connection.h"
#include "turbo_rtp.h"
#include <core/platform.h>
#include <core/fmt.h>
#include <threads/threads.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>

#ifdef _WIN32
#include <windows.h>
static void sfu_node_sleep_ms(unsigned int ms) { Sleep(ms); }
#define sfu_strdup _strdup
#define sfu_stricmp _stricmp
#else
#include <unistd.h>
#include <strings.h>
static void sfu_node_sleep_ms(unsigned int ms) { usleep(ms * 1000); }
#define sfu_strdup strdup
#define sfu_stricmp strcasecmp
#endif

#define SFU_NODE_LOCAL_SDP_CAPACITY 16384
#define SFU_NODE_RECORDING_ID_CAPACITY 128
#define SFU_NODE_RECORDING_MODE_CAPACITY 32
#define SFU_NODE_RECORDING_PATH_CAPACITY 512
#define SFU_NODE_WEBRTC_COMMAND_QUEUE_CAPACITY 256
#define SFU_NODE_WEBRTC_COMMAND_TIMEOUT_MS UINT64_C(5000)
#define SFU_NODE_WEBRTC_POLL_INTERVAL_NS UINT64_C(5000000)

typedef struct {
    char track_id[TURBO_TRACK_ID_MAX];
    turbo_media_track_t *track;
    uint32_t source_main_ssrc;
    uint32_t source_layer_ssrcs[3];
    int source_layer_count;
} sfu_node_relay_track_t;

typedef struct {
    char room_id[TURBO_ROOM_ID_MAX];
    char participant_id[TURBO_PARTICIPANT_ID_MAX];
    char track_id[TURBO_TRACK_ID_MAX];
    uint32_t main_ssrc;
    uint32_t layer_ssrcs[3];
    int layer_count;
    turbo_room_track_kind_t kind;
    turbo_codec_type_t codec;
    uint8_t payload_type;
    int metadata_ready;
} sfu_node_published_track_t;

typedef struct {
    char room_id[TURBO_ROOM_ID_MAX];
    char receiver_participant_id[TURBO_PARTICIPANT_ID_MAX];
    char track_id[TURBO_TRACK_ID_MAX];
    int enabled;
    int priority;
    turbo_room_video_layer_t preferred_layer;
    turbo_room_video_layer_t target_layer;
    int muted;
    char policy_source[TURBO_POLICY_SOURCE_MAX];
    turbo_room_video_layer_t max_layer;
} sfu_node_desired_subscription_t;

typedef struct {
    char participant_id[TURBO_PARTICIPANT_ID_MAX];
    char track_id[TURBO_TRACK_ID_MAX];
    uint32_t ssrc;
    turbo_room_track_kind_t kind;
    turbo_codec_type_t codec;
    int recorder_track_id;
    rtp_recorder_ctx_t *rtp_ctx;
    int64_t packet_count;
} sfu_node_recording_track_t;

typedef struct {
    char room_id[TURBO_ROOM_ID_MAX];
    char recording_id[SFU_NODE_RECORDING_ID_CAPACITY];
    char mode[SFU_NODE_RECORDING_MODE_CAPACITY];
    char output_path[SFU_NODE_RECORDING_PATH_CAPACITY];
    turbo_recorder_t *recorder;
    sfu_node_recording_track_t *tracks;
    int track_count;
    int track_capacity;
    int active;
    int64_t packet_count;
    int64_t bytes_written;
    int64_t duration_us;
} sfu_node_room_recording_t;

/* The negotiated prompt track outlives individual WHIP publications. */
typedef struct {
    uint32_t frame_ticks;
    uint32_t next_timestamp;
    uint32_t offset;
    int started;
    int rebase;
} sfu_node_prompt_clock_t;

typedef struct {
    char room_id[TURBO_ROOM_ID_MAX];
    char participant_id[TURBO_PARTICIPANT_ID_MAX];
    char session_id[TURBO_PARTICIPANT_ID_MAX];
    char prompt_publisher_id[TURBO_PARTICIPANT_ID_MAX];
    sfu_node_prompt_clock_t prompt_clock;
    struct sfu_node_app_server_s *server;
    turbo_peer_connection_t *pc;
    sync_mutex_t mutex;
    turbo_peer_state_t state;
    int remote_description_set;
    int remote_track_count;
    int remote_frame_count;
    char *local_answer;
    char **local_candidates;
    int local_candidate_count;
    int local_candidate_capacity;
    uint64_t resource_version;
    sfu_node_media_resource_kind_t resource_kind;
    int published_track_registration_failed;
    char auto_published_track_ids[TURBO_MEDIA_MAX_TRACKS]
                                 [TURBO_TRACK_ID_MAX];
    int auto_published_track_count;
    sfu_node_relay_track_t *relay_tracks;
    int relay_track_count;
    int relay_track_capacity;
} sfu_node_webrtc_session_t;

typedef enum {
    SFU_NODE_WEBRTC_COMMAND_CREATE = 1,
    SFU_NODE_WEBRTC_COMMAND_CREATE_OWNED,
    SFU_NODE_WEBRTC_COMMAND_REMOVE,
    SFU_NODE_WEBRTC_COMMAND_REMOVE_ROOM,
    SFU_NODE_WEBRTC_COMMAND_DISCONNECT_MEDIA_PARTICIPANT,
    SFU_NODE_WEBRTC_COMMAND_SET_OFFER,
    SFU_NODE_WEBRTC_COMMAND_ADD_CANDIDATE,
    SFU_NODE_WEBRTC_COMMAND_APPLY_SDPFRAG
} sfu_node_webrtc_command_type_t;

typedef struct sfu_node_webrtc_command_s {
    sfu_node_webrtc_command_type_t type;
    const char *room_id;
    const char *participant_id;
    const char *session_id;
    const char *prompt_publisher_id;
    sfu_node_media_resource_kind_t resource_kind;
    const char *text;
    size_t text_len;
    uint64_t expected_version;
    char *output;
    size_t output_capacity;
    uint64_t *version_out;
    int result;
    int started;
    int done;
    struct sfu_node_webrtc_command_s *next;
} sfu_node_webrtc_command_t;

struct sfu_node_app_server_s {
    sfu_node_app_config_t config;
    turbo_sfu_node_t *node;
    sync_mutex_t node_mutex;
    sfu_node_http_api_t *http_api;
    atomic_int running;
    int draining;
    int webrtc_command_admission;
    atomic_int webrtc_worker_managed;
    int webrtc_thread_started;
    sync_thread_t webrtc_thread;
    sync_mutex_t webrtc_command_mutex;
    sync_cond_t webrtc_cond;
    sync_cond_t webrtc_command_cond;
    sfu_node_webrtc_command_t *webrtc_command_head;
    sfu_node_webrtc_command_t *webrtc_command_tail;
    int webrtc_command_count;
    sync_mutex_t mutex;
    sfu_node_webrtc_session_t **webrtc_sessions;
    int webrtc_session_count;
    int webrtc_session_capacity;
    sfu_node_published_track_t *published_tracks;
    int published_track_count;
    int published_track_capacity;
    sfu_node_desired_subscription_t *subscriptions;
    int subscription_count;
    int subscription_capacity;
    sync_mutex_t recording_mutex;
    turbo_media_revocation_projection_t *revocation_projection;
    turbo_media_tenant_quota_projection_t *tenant_quota_projection;
    sync_mutex_t tenant_quota_mutex;
    int tenant_quota_mutex_initialized;
    sfu_node_room_recording_t *room_recordings;
    int room_recording_count;
    int room_recording_capacity;
};

static int create_webrtc_session_impl(sfu_node_app_server_t *server,
                                      const char *room_id,
                                      const char *participant_id,
                                      const char *session_id,
                                      const char *prompt_publisher_id);
static int create_owned_media_session_impl(sfu_node_app_server_t *server,
                                           const char *room_id,
                                           const char *participant_id,
                                           const char *session_id,
                                           sfu_node_media_resource_kind_t kind,
                                           const char *prompt_publisher_id);
static int remove_webrtc_session_impl(sfu_node_app_server_t *server,
                                      const char *room_id,
                                      const char *session_id,
                                      const char *participant_id,
                                      sfu_node_media_resource_kind_t kind);
static int remove_room_webrtc_sessions_impl(sfu_node_app_server_t *server,
                                            const char *room_id);
static int disconnect_media_participant_impl(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id);
static int set_remote_offer_impl(sfu_node_app_server_t *server,
                                 const char *room_id,
                                 const char *session_id,
                                 const char *sdp);
static int add_remote_ice_candidate_impl(sfu_node_app_server_t *server,
                                         const char *room_id,
                                         const char *session_id,
                                         const char *candidate);
static int apply_remote_ice_sdpfrag_impl(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    uint64_t expected_version, const char *sdpfrag,
    size_t sdpfrag_len, char *local_sdpfrag_out,
    size_t local_sdpfrag_capacity, uint64_t *version_out);

static int media_resource_kind_valid(sfu_node_media_resource_kind_t kind) {
    return kind == SFU_NODE_MEDIA_RESOURCE_WHIP ||
           kind == SFU_NODE_MEDIA_RESOURCE_WHEP;
}

/* HTTP identity is the full room/participant/session/kind tuple. The
 * caller holds the server lock and performs the mutation on its owner. */
static int media_resource_matches(const sfu_node_webrtc_session_t *session,
    const char *participant_id, sfu_node_media_resource_kind_t kind) {
    return session && session->resource_kind == kind &&
        strcmp(session->participant_id, participant_id) == 0;
}

static void copy_string(char *dest, size_t dest_size, const char *src) {
    if (!dest || dest_size == 0) {
        return;
    }

    if (!src) {
        dest[0] = '\0';
        return;
    }

    strncpy(dest, src, dest_size - 1);
    dest[dest_size - 1] = '\0';
}

static int ensure_capacity(void **items, int *capacity, size_t item_size,
                           int count_needed) {
    void *new_items;
    int new_capacity;

    if (!items || !capacity || item_size == 0 || count_needed <= *capacity) {
        return 0;
    }

    new_capacity = (*capacity > 0) ? *capacity : 4;
    while (new_capacity < count_needed) {
        new_capacity *= 2;
    }

    new_items = realloc(*items, item_size * (size_t)new_capacity);
    if (!new_items) {
        return -1;
    }

    *items = new_items;
    *capacity = new_capacity;
    return 0;
}

static turbo_codec_type_t codec_from_name(const char *codec_name) {
    if (!codec_name) {
        return 0;
    }
    if (sfu_stricmp(codec_name, "opus") == 0) {
        return TURBO_CODEC_OPUS;
    }
    if (sfu_stricmp(codec_name, "pcmu") == 0) {
        return TURBO_CODEC_PCMU;
    }
    if (sfu_stricmp(codec_name, "pcma") == 0) {
        return TURBO_CODEC_PCMA;
    }
    if (sfu_stricmp(codec_name, "vp8") == 0) {
        return TURBO_CODEC_VP8;
    }
    if (sfu_stricmp(codec_name, "vp9") == 0) {
        return TURBO_CODEC_VP9;
    }
    if (sfu_stricmp(codec_name, "h264") == 0) {
        return TURBO_CODEC_H264;
    }
    if (sfu_stricmp(codec_name, "h265") == 0 || sfu_stricmp(codec_name, "hevc") == 0) {
        return TURBO_CODEC_H265;
    }
    return 0;
}

static uint8_t payload_type_for_codec(turbo_codec_type_t codec) {
    switch (codec) {
        case TURBO_CODEC_PCMU: return 0;
        case TURBO_CODEC_PCMA: return 8;
        case TURBO_CODEC_OPUS: return 111;
        case TURBO_CODEC_VP8: return 96;
        case TURBO_CODEC_VP9: return 98;
        case TURBO_CODEC_H264: return 102;
        case TURBO_CODEC_H265: return 103;
        default: return 0;
    }
}

static turbo_recorder_codec_t recorder_codec_from_track(
    const sfu_node_published_track_t *track) {
    if (!track) {
        return (turbo_recorder_codec_t)-1;
    }

    switch (track->codec) {
        case TURBO_CODEC_OPUS: return TURBO_RECORDER_CODEC_OPUS;
        case TURBO_CODEC_PCMU: return TURBO_RECORDER_CODEC_PCMU;
        case TURBO_CODEC_PCMA: return TURBO_RECORDER_CODEC_PCMA;
        case TURBO_CODEC_VP8: return TURBO_RECORDER_CODEC_VP8;
        case TURBO_CODEC_VP9: return TURBO_RECORDER_CODEC_VP9;
        case TURBO_CODEC_H264: return TURBO_RECORDER_CODEC_H264;
        case TURBO_CODEC_H265: return TURBO_RECORDER_CODEC_H265;
        default: return (turbo_recorder_codec_t)-1;
    }
}

static int recording_format_from_mode(const char *mode, turbo_recorder_format_t *format,
                                      const char **extension) {
    if (!mode || !format || !extension) {
        return -1;
    }

    if (strcmp(mode, "archive") == 0 || strcmp(mode, "mkv") == 0) {
        *format = TURBO_RECORDER_FORMAT_MKV;
        *extension = "mkv";
        return 0;
    }
    if (strcmp(mode, "webm") == 0) {
        *format = TURBO_RECORDER_FORMAT_WEBM;
        *extension = "webm";
        return 0;
    }
    if (strcmp(mode, "mp4") == 0) {
        *format = TURBO_RECORDER_FORMAT_MP4;
        *extension = "mp4";
        return 0;
    }

    return -1;
}

static void sanitize_filename_component(const char *src, char *dest, size_t dest_size,
                                        const char *fallback) {
    size_t written = 0;

    if (!dest || dest_size == 0) {
        return;
    }

    dest[0] = '\0';
    if (!src || src[0] == '\0') {
        copy_string(dest, dest_size, fallback);
        return;
    }

    while (*src != '\0' && written + 1 < dest_size) {
        unsigned char ch = (unsigned char)*src++;

        if (isalnum(ch) || ch == '-' || ch == '_') {
            dest[written++] = (char)ch;
        } else {
            dest[written++] = '_';
        }
    }

    dest[written] = '\0';
    if (written == 0) {
        copy_string(dest, dest_size, fallback);
    }
}

static void build_recording_output_path(const char *room_id, const char *recording_id,
                                        const char *extension, char *output_path,
                                        size_t output_path_size) {
    char safe_room[TURBO_ROOM_ID_MAX];
    char safe_recording[SFU_NODE_RECORDING_ID_CAPACITY];

    sanitize_filename_component(room_id, safe_room, sizeof(safe_room), "room");
    sanitize_filename_component(recording_id, safe_recording, sizeof(safe_recording),
                                "recording");
    snprintf(output_path, output_path_size, "recording_%s_%s.%s",
             safe_room, safe_recording, extension ? extension : "mkv");
}

static void fill_recorder_track_config(const sfu_node_published_track_t *published_track,
                                       turbo_recorder_track_config_t *config) {
    memset(config, 0, sizeof(*config));
    config->type = (published_track->kind == TURBO_ROOM_TRACK_AUDIO)
                       ? TURBO_RECORDER_TRACK_AUDIO
                       : TURBO_RECORDER_TRACK_VIDEO;
    config->codec = recorder_codec_from_track(published_track);
    config->rtp_payload_type = published_track->payload_type;

    if (config->type == TURBO_RECORDER_TRACK_AUDIO) {
        if (published_track->codec == TURBO_CODEC_PCMU ||
            published_track->codec == TURBO_CODEC_PCMA) {
            config->sample_rate = 8000;
            config->channels = 1;
        } else {
            config->sample_rate = 48000;
            config->channels = 2;
        }
    } else {
        config->width = 1280;
        config->height = 720;
        config->framerate = 30;
    }
}

static sfu_node_published_track_t *find_published_track_locked(
    sfu_node_app_server_t *server, const char *room_id, const char *track_id) {
    int i;

    if (!server || !room_id || !track_id) {
        return NULL;
    }

    for (i = 0; i < server->published_track_count; ++i) {
        sfu_node_published_track_t *track = &server->published_tracks[i];
        if (strcmp(track->room_id, room_id) == 0 && strcmp(track->track_id, track_id) == 0) {
            return track;
        }
    }

    return NULL;
}

static sfu_node_desired_subscription_t *find_subscription_locked(
    sfu_node_app_server_t *server, const char *room_id,
    const char *receiver_participant_id, const char *track_id) {
    int i;

    if (!server || !room_id || !receiver_participant_id || !track_id) {
        return NULL;
    }

    for (i = 0; i < server->subscription_count; ++i) {
        sfu_node_desired_subscription_t *subscription = &server->subscriptions[i];
        if (strcmp(subscription->room_id, room_id) == 0 &&
            strcmp(subscription->receiver_participant_id, receiver_participant_id) == 0 &&
            strcmp(subscription->track_id, track_id) == 0) {
            return subscription;
        }
    }

    return NULL;
}

static sfu_node_room_recording_t *find_room_recording_locked(
    sfu_node_app_server_t *server, const char *room_id) {
    int i;

    if (!server || !room_id) {
        return NULL;
    }

    for (i = 0; i < server->room_recording_count; ++i) {
        sfu_node_room_recording_t *recording = &server->room_recordings[i];
        if (strcmp(recording->room_id, room_id) == 0) {
            return recording;
        }
    }

    return NULL;
}

static sfu_node_recording_track_t *find_recording_track_by_ssrc_locked(
    sfu_node_room_recording_t *recording, const char *participant_id, uint32_t ssrc) {
    if (!recording || !participant_id || ssrc == 0) {
        return NULL;
    }

    for (int i = 0; i < recording->track_count; ++i) {
        sfu_node_recording_track_t *track = &recording->tracks[i];
        if (track->ssrc == ssrc && strcmp(track->participant_id, participant_id) == 0) {
            return track;
        }
    }
    return NULL;
}

static void refresh_room_recording_stats_locked(sfu_node_room_recording_t *recording) {
    int track_count = 0;

    if (!recording || !recording->recorder) {
        return;
    }

    turbo_recorder_get_stats(recording->recorder,
                             &recording->duration_us,
                             &recording->bytes_written,
                             &track_count);
}

static void destroy_room_recording_rtp_contexts_locked(
    sfu_node_room_recording_t *recording) {
    int i;

    if (!recording) {
        return;
    }

    for (i = 0; i < recording->track_count; ++i) {
        if (recording->tracks[i].rtp_ctx) {
            turbo_recorder_destroy_rtp_context(recording->tracks[i].rtp_ctx);
            recording->tracks[i].rtp_ctx = NULL;
        }
    }
}

static void destroy_room_recording_locked(sfu_node_room_recording_t *recording) {
    if (!recording) {
        return;
    }

    destroy_room_recording_rtp_contexts_locked(recording);
    if (recording->recorder) {
        turbo_recorder_destroy(recording->recorder);
        recording->recorder = NULL;
    }
    free(recording->tracks);
    recording->tracks = NULL;
    recording->track_count = 0;
    recording->track_capacity = 0;
}

static void remove_room_recording_locked(sfu_node_app_server_t *server, const char *room_id) {
    int i;

    if (!server || !room_id) {
        return;
    }

    for (i = 0; i < server->room_recording_count; ++i) {
        if (strcmp(server->room_recordings[i].room_id, room_id) != 0) {
            continue;
        }

        destroy_room_recording_locked(&server->room_recordings[i]);
        if (i + 1 < server->room_recording_count) {
            memmove(&server->room_recordings[i], &server->room_recordings[i + 1],
                    (size_t)(server->room_recording_count - i - 1) *
                        sizeof(sfu_node_room_recording_t));
        }
        server->room_recording_count--;
        return;
    }
}

static sfu_node_relay_track_t *find_relay_track_locked(sfu_node_webrtc_session_t *session,
                                                       const char *track_id) {
    int i;

    if (!session || !track_id) {
        return NULL;
    }

    for (i = 0; i < session->relay_track_count; ++i) {
        if (strcmp(session->relay_tracks[i].track_id, track_id) == 0) {
            return &session->relay_tracks[i];
        }
    }

    return NULL;
}

static void bind_relay_track_source_locked(sfu_node_relay_track_t *relay_track,
                                           const sfu_node_published_track_t *published_track) {
    int i;

    if (!relay_track || !published_track) {
        return;
    }

    relay_track->source_main_ssrc = published_track->main_ssrc;
    relay_track->source_layer_count =
        (published_track->layer_count > 0 && published_track->layer_count <= 3)
            ? published_track->layer_count
            : 1;
    for (i = 0; i < relay_track->source_layer_count; ++i) {
        relay_track->source_layer_ssrcs[i] = published_track->layer_ssrcs[i];
    }
}

static sfu_node_relay_track_t *find_relay_track_by_source_ssrc_locked(
    sfu_node_webrtc_session_t *session, uint32_t ssrc) {
    int i;
    int j;

    if (!session || ssrc == 0) {
        return NULL;
    }

    for (i = 0; i < session->relay_track_count; ++i) {
        sfu_node_relay_track_t *relay_track = &session->relay_tracks[i];

        if (relay_track->source_main_ssrc == ssrc) {
            return relay_track;
        }
        for (j = 0; j < relay_track->source_layer_count && j < 3; ++j) {
            if (relay_track->source_layer_ssrcs[j] == ssrc) {
                return relay_track;
            }
        }
    }

    return NULL;
}

static void clear_room_runtime_state_locked(sfu_node_app_server_t *server, const char *room_id) {
    int i;

    if (!server || !room_id) {
        return;
    }

    for (i = server->published_track_count - 1; i >= 0; --i) {
        if (strcmp(server->published_tracks[i].room_id, room_id) != 0) {
            continue;
        }
        if (i + 1 < server->published_track_count) {
            memmove(&server->published_tracks[i], &server->published_tracks[i + 1],
                    (size_t)(server->published_track_count - i - 1) *
                        sizeof(sfu_node_published_track_t));
        }
        server->published_track_count--;
    }

    for (i = server->subscription_count - 1; i >= 0; --i) {
        if (strcmp(server->subscriptions[i].room_id, room_id) != 0) {
            continue;
        }
        if (i + 1 < server->subscription_count) {
            memmove(&server->subscriptions[i], &server->subscriptions[i + 1],
                    (size_t)(server->subscription_count - i - 1) *
                        sizeof(sfu_node_desired_subscription_t));
        }
        server->subscription_count--;
    }
}

static void fill_relay_track_config(const sfu_node_published_track_t *published_track,
                                    turbo_media_track_config_t *config) {
    memset(config, 0, sizeof(*config));
    config->type = (published_track->kind == TURBO_ROOM_TRACK_AUDIO)
                       ? TURBO_RTC_MEDIA_TRACK_AUDIO
                       : TURBO_RTC_MEDIA_TRACK_VIDEO;
    config->direction = TURBO_MEDIA_DIRECTION_SENDONLY;
    config->codec = published_track->codec;

    if (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
        if (published_track->codec == TURBO_CODEC_PCMU || published_track->codec == TURBO_CODEC_PCMA) {
            config->audio.sample_rate = 8000;
            config->audio.channels = 1;
        } else {
            config->audio.sample_rate = 48000;
            config->audio.channels = 2;
        }
        config->audio.bitrate = 64000;
        config->audio.frame_size_ms = 20;
    } else {
        config->video.width = 1280;
        config->video.height = 720;
        config->video.framerate = 30;
        config->video.bitrate = 1500000;
        config->video.keyframe_interval = 30;
    }
}

static const char *peer_state_name(turbo_peer_state_t state) {
    switch (state) {
        case TURBO_PEER_STATE_NEW: return "new";
        case TURBO_PEER_STATE_CONNECTING: return "connecting";
        case TURBO_PEER_STATE_CONNECTED: return "connected";
        case TURBO_PEER_STATE_DISCONNECTED: return "disconnected";
        case TURBO_PEER_STATE_FAILED: return "failed";
        case TURBO_PEER_STATE_CLOSED: return "closed";
        default: return "unknown";
    }
}

static char *escape_json_string(const char *str) {
    size_t extra = 0;
    size_t len;
    size_t i;
    size_t j;
    char *escaped;

    if (!str) {
        return NULL;
    }

    len = strlen(str);
    for (i = 0; i < len; ++i) {
        switch (str[i]) {
            case '\"':
            case '\\':
            case '\b':
            case '\f':
            case '\n':
            case '\r':
            case '\t':
                extra++;
                break;
            default:
                break;
        }
    }

    escaped = (char *)malloc(len + extra + 1);
    if (!escaped) {
        return NULL;
    }

    for (i = 0, j = 0; i < len; ++i) {
        switch (str[i]) {
            case '\"': escaped[j++] = '\\'; escaped[j++] = '\"'; break;
            case '\\': escaped[j++] = '\\'; escaped[j++] = '\\'; break;
            case '\b': escaped[j++] = '\\'; escaped[j++] = 'b'; break;
            case '\f': escaped[j++] = '\\'; escaped[j++] = 'f'; break;
            case '\n': escaped[j++] = '\\'; escaped[j++] = 'n'; break;
            case '\r': escaped[j++] = '\\'; escaped[j++] = 'r'; break;
            case '\t': escaped[j++] = '\\'; escaped[j++] = 't'; break;
            default: escaped[j++] = str[i]; break;
        }
    }

    escaped[j] = '\0';
    return escaped;
}

static sfu_node_webrtc_session_t *find_webrtc_session_locked(
    sfu_node_app_server_t *server, const char *room_id, const char *session_id) {
    int i;

    if (!server || !room_id || !session_id) {
        return NULL;
    }

    for (i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (strcmp(session->room_id, room_id) == 0 &&
            strcmp(session->session_id, session_id) == 0) {
            return session;
        }
    }

    return NULL;
}

static sfu_node_webrtc_session_t *find_webrtc_session_by_participant_locked(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id) {
    int i;

    if (!server || !room_id || !participant_id) {
        return NULL;
    }

    for (i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (strcmp(session->room_id, room_id) == 0 &&
            strcmp(session->participant_id, participant_id) == 0) {
            return session;
        }
    }

    return NULL;
}

static int ensure_session_relay_track_locked(sfu_node_webrtc_session_t *session,
                                             const sfu_node_published_track_t *published_track) {
    turbo_media_track_config_t config;
    sfu_node_relay_track_t *relay_entry;
    turbo_media_track_t *relay_track;
    turbo_media_context_t *media_ctx;

    if (!session || !session->pc || !published_track || !published_track->metadata_ready) {
        return -1;
    }

    sync_mutex_lock(&session->mutex);
    relay_entry = find_relay_track_locked(session, published_track->track_id);
    if (relay_entry) {
        if (session->prompt_clock.started)
            session->prompt_clock.rebase = 1;
        bind_relay_track_source_locked(relay_entry, published_track);
        sync_mutex_unlock(&session->mutex);
        return 0;
    }

    if (ensure_capacity((void **)&session->relay_tracks, &session->relay_track_capacity,
                        sizeof(sfu_node_relay_track_t), session->relay_track_count + 1) != 0) {
        sync_mutex_unlock(&session->mutex);
        return -1;
    }

    /* server->mutex serializes relay writers and teardown. The transport
       owner may need session->mutex to publish a connection transition. */
    sync_mutex_unlock(&session->mutex);
    fill_relay_track_config(published_track, &config);
    relay_track = turbo_peer_connection_add_track_ex(session->pc, &config);
    if (!relay_track) {
        return -1;
    }

    turbo_media_track_set_payload_type(relay_track, published_track->payload_type);
    if (turbo_media_track_start(relay_track) != 0) {
        return -1;
    }

    media_ctx = turbo_peer_connection_get_media_context(session->pc);
    sync_mutex_lock(&session->mutex);
    const int connected = session->state == TURBO_PEER_STATE_CONNECTED;
    sync_mutex_unlock(&session->mutex);
    if (media_ctx && connected && turbo_media_setup_srtp(media_ctx) != 0) {
        return -1;
    }

    sync_mutex_lock(&session->mutex);
    relay_entry = &session->relay_tracks[session->relay_track_count];
    memset(relay_entry, 0, sizeof(*relay_entry));
    copy_string(relay_entry->track_id,
                sizeof(relay_entry->track_id),
                published_track->track_id);
    relay_entry->track = relay_track;
    if (session->prompt_publisher_id[0]) {
        /* The relay config uses the wire rate for both Opus and G.711. */
        session->prompt_clock.frame_ticks =
            (uint32_t)(config.audio.sample_rate * config.audio.frame_size_ms / 1000);
    }
    bind_relay_track_source_locked(relay_entry, published_track);
    session->relay_track_count++;
    sync_mutex_unlock(&session->mutex);
    return 0;
}

static void sync_session_relay_tracks_locked(sfu_node_app_server_t *server,
                                             sfu_node_webrtc_session_t *session) {
    int i;

    if (!server || !session || session->prompt_publisher_id[0]) {
        return;
    }

    for (i = 0; i < server->subscription_count; ++i) {
        sfu_node_desired_subscription_t *subscription = &server->subscriptions[i];
        sfu_node_published_track_t *published_track;

        if (!subscription->enabled ||
            strcmp(subscription->room_id, session->room_id) != 0 ||
            strcmp(subscription->receiver_participant_id, session->participant_id) != 0) {
            continue;
        }

        published_track = find_published_track_locked(server, session->room_id, subscription->track_id);
        if (!published_track || !published_track->metadata_ready) {
            continue;
        }

        ensure_session_relay_track_locked(session, published_track);
    }
}

int sfu_node_app_switch_call_paths(sfu_node_app_server_t *server, const char *room_id,
                                  const sfu_call_path_t *paths, int count) {
    sfu_node_webrtc_session_t *rx[3];
    sfu_node_published_track_t *tracks[3] = {0};
    if (count < 2 || count > 3) return -1;
    int rc = -1;
    sync_mutex_lock(&server->mutex);
    /* All fallible checks precede the swap. Keep the existing negotiated
       relay, SRTP context and RTP clock on each of the three listeners. */
    for (int i = 0; i < count; ++i) {
        rx[i] = find_webrtc_session_by_participant_locked(server, room_id, paths[i].receiver);
        if (!rx[i] || !rx[i]->prompt_publisher_id[0] || rx[i]->relay_track_count != 1) goto done;
        if (!strcmp(paths[i].receiver, paths[i].source)) continue;
        char id[TURBO_TRACK_ID_MAX];
        const int n = fmt(id, sizeof(id), "{}-audio", paths[i].source);
        if (n <= 0 || (size_t)n >= sizeof(id)) goto done;
        tracks[i] = find_published_track_locked(server, room_id, id);
        const sfu_node_published_track_t *old = find_published_track_locked(
            server, room_id, rx[i]->relay_tracks[0].track_id);
        if (!tracks[i] || !tracks[i]->metadata_ready || tracks[i]->kind != TURBO_ROOM_TRACK_AUDIO ||
            strcmp(tracks[i]->participant_id, paths[i].source) ||
            (old && old->codec != tracks[i]->codec)) goto done;
    }
    sync_mutex_lock(&server->node_mutex);
    rc = turbo_sfu_node_switch_call_paths(server->node, room_id, paths, count);
    if (rc == 0) {
        for (int i = 0; i < count; ++i) {
            sfu_node_webrtc_session_t *session = rx[i];
            sync_mutex_lock(&session->mutex);
            copy_string(session->prompt_publisher_id, sizeof(session->prompt_publisher_id), paths[i].source);
            if (tracks[i]) {
                sfu_node_relay_track_t *relay = &session->relay_tracks[0];
                copy_string(relay->track_id, sizeof(relay->track_id), tracks[i]->track_id);
                bind_relay_track_source_locked(relay, tracks[i]);
                session->prompt_clock.rebase = session->prompt_clock.started;
            }
            sync_mutex_unlock(&session->mutex);
        }
    }
    sync_mutex_unlock(&server->node_mutex);
done:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

static int is_call_prompt_track(const sfu_node_webrtc_session_t *receiver,
                                const sfu_node_published_track_t *track) {
    const size_t length = strlen(track->participant_id);
    return track->kind == TURBO_ROOM_TRACK_AUDIO &&
           strcmp(receiver->room_id, track->room_id) == 0 &&
           strcmp(receiver->prompt_publisher_id, track->participant_id) == 0 &&
           strncmp(track->track_id, track->participant_id, length) == 0 &&
           strcmp(track->track_id + length, "-audio") == 0;
}

static void sync_track_to_subscribers_locked(sfu_node_app_server_t *server,
                                             const sfu_node_published_track_t *published_track,
                                             int new_source) {
    int i;

    if (!server || !published_track || !published_track->metadata_ready) {
        return;
    }

    for (i = 0; i < server->subscription_count; ++i) {
        sfu_node_desired_subscription_t *subscription = &server->subscriptions[i];
        sfu_node_webrtc_session_t *session;

        if (!subscription->enabled ||
            strcmp(subscription->room_id, published_track->room_id) != 0 ||
            strcmp(subscription->track_id, published_track->track_id) != 0) {
            continue;
        }

        session = find_webrtc_session_by_participant_locked(server, published_track->room_id,
                                                            subscription->receiver_participant_id);
        if (!session || session->prompt_publisher_id[0]) {
            continue;
        }

        ensure_session_relay_track_locked(session, published_track);
    }

    /* Repeated metadata for the current source must preserve its clock. */
    if (!new_source) return;
    for (i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (session->prompt_publisher_id[0] && session->remote_description_set &&
            is_call_prompt_track(session, published_track)) {
            (void)ensure_session_relay_track_locked(session, published_track);
        }
    }
}

static int register_published_track_metadata_locked(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id, const char *track_id, uint32_t main_ssrc,
    const uint32_t *layer_ssrcs, int layer_count,
    turbo_room_track_kind_t kind, turbo_codec_type_t codec,
    uint8_t payload_type) {
    sfu_node_published_track_t *published_track;
    int i;

    if (!server || !room_id || !participant_id || !track_id ||
        main_ssrc == 0 || kind == 0 || codec == 0) {
        return -1;
    }
    published_track = find_published_track_locked(server, room_id, track_id);
    const int new_source = !published_track || published_track->main_ssrc != main_ssrc;
    if (!published_track) {
        if (ensure_capacity((void **)&server->published_tracks,
                            &server->published_track_capacity,
                            sizeof(sfu_node_published_track_t),
                            server->published_track_count + 1) != 0) {
            return -1;
        }
        published_track =
            &server->published_tracks[server->published_track_count++];
        memset(published_track, 0, sizeof(*published_track));
        copy_string(published_track->room_id,
                    sizeof(published_track->room_id), room_id);
        copy_string(published_track->participant_id,
                    sizeof(published_track->participant_id), participant_id);
        copy_string(published_track->track_id,
                    sizeof(published_track->track_id), track_id);
    }
    published_track->main_ssrc = main_ssrc;
    published_track->layer_count =
        (layer_count > 0 && layer_count <= 3) ? layer_count : 1;
    for (i = 0; i < published_track->layer_count; ++i) {
        published_track->layer_ssrcs[i] =
            (layer_ssrcs && layer_count > 0) ? layer_ssrcs[i] : main_ssrc;
    }
    published_track->kind = kind;
    published_track->codec = codec;
    published_track->payload_type = payload_type;
    published_track->metadata_ready = 1;
    sync_track_to_subscribers_locked(server, published_track, new_source);
    return 0;
}

static int unregister_published_track_metadata_locked(
    sfu_node_app_server_t *server, const char *room_id,
    const char *track_id) {
    int i;

    if (!server || !room_id || !track_id) {
        return -1;
    }
    for (i = 0; i < server->published_track_count; ++i) {
        if (strcmp(server->published_tracks[i].room_id, room_id) != 0 ||
            strcmp(server->published_tracks[i].track_id, track_id) != 0) {
            continue;
        }
        if (i + 1 < server->published_track_count) {
            memmove(&server->published_tracks[i],
                    &server->published_tracks[i + 1],
                    (size_t)(server->published_track_count - i - 1) *
                        sizeof(sfu_node_published_track_t));
        }
        server->published_track_count--;
        return 0;
    }
    return -1;
}

/* Desired subscriptions may arrive before the WHEP receiver session. Apply
   them to the core SFU only after both the receiver and published track are
   present, then attach the corresponding relay tracks before SDP answer
   generation. */
static int apply_desired_subscriptions_for_participant(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id) {
    int count;

    if (!server || !room_id || !participant_id) {
        return -1;
    }
    sync_mutex_lock(&server->mutex);
    count = server->subscription_count;
    sync_mutex_unlock(&server->mutex);
    for (int i = 0; i < count; ++i) {
        turbo_sfu_node_track_subscription_t config;
        int ready = 0;

        memset(&config, 0, sizeof(config));
        sync_mutex_lock(&server->mutex);
        if (i < server->subscription_count) {
            const sfu_node_desired_subscription_t *desired =
                &server->subscriptions[i];
            const sfu_node_published_track_t *track =
                find_published_track_locked(server, room_id,
                                            desired->track_id);
            if (strcmp(desired->room_id, room_id) == 0 &&
                strcmp(desired->receiver_participant_id, participant_id) == 0 &&
                track && track->metadata_ready) {
                copy_string(config.receiver_participant_id,
                            sizeof(config.receiver_participant_id),
                            desired->receiver_participant_id);
                copy_string(config.track_id, sizeof(config.track_id),
                            desired->track_id);
                config.enabled = desired->enabled;
                config.priority = desired->priority;
                config.preferred_layer = desired->preferred_layer;
                config.target_layer = desired->target_layer;
                config.muted = desired->muted;
                copy_string(config.policy_source,
                            sizeof(config.policy_source),
                            desired->policy_source);
                config.max_layer = desired->max_layer;
                ready = 1;
            }
        }
        sync_mutex_unlock(&server->mutex);
        if (ready) {
            /* Core participants/tracks may be provisioned after app metadata.
               A failed apply remains pending and is retried on the next
               participant/session or subscription update. */
            sync_mutex_lock(&server->node_mutex);
            (void)turbo_sfu_node_apply_track_subscription(
                server->node, room_id, &config);
            sync_mutex_unlock(&server->node_mutex);
        }
    }

    sync_mutex_lock(&server->mutex);
    sfu_node_webrtc_session_t *session =
        find_webrtc_session_by_participant_locked(server, room_id,
                                                  participant_id);
    if (session) {
        sync_session_relay_tracks_locked(server, session);
    }
    sync_mutex_unlock(&server->mutex);
    return 0;
}

static void on_sfu_keyframe_request(void *user_data, uint32_t ssrc) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    turbo_media_context_t *media_ctx;

    if (!session || !session->pc) {
        return;
    }

    media_ctx = turbo_peer_connection_get_media_context(session->pc);
    if (!media_ctx) {
        return;
    }

    for (int i = 0; i < turbo_media_get_track_count(media_ctx); ++i) {
        turbo_media_track_t *track = turbo_media_get_track(media_ctx, i);
        if (!track ||
            turbo_media_track_get_type(track) != TURBO_RTC_MEDIA_TRACK_VIDEO ||
            !(turbo_media_track_get_direction(track) & TURBO_MEDIA_DIRECTION_RECVONLY)) {
            continue;
        }
        if (ssrc == 0 || turbo_media_track_get_remote_ssrc(track) == ssrc) {
            turbo_media_track_request_keyframe(track);
            return;
        }
    }
}

static void on_sfu_packet(void *user_data, const uint8_t *packet, size_t len) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    rtp_packet_t incoming;
    sfu_node_relay_track_t *relay_track;

    if (!session || !packet || len == 0) {
        return;
    }

    memset(&incoming, 0, sizeof(incoming));
    if (rtp_packet_parse(&incoming, packet, len) != 0) {
        return;
    }

    sync_mutex_lock(&session->mutex);
    if (session->state != TURBO_PEER_STATE_CONNECTED) {
        sync_mutex_unlock(&session->mutex);
        return;
    }
    relay_track = find_relay_track_by_source_ssrc_locked(session, incoming.header.ssrc);
    if (!relay_track || !relay_track->track) {
        sync_mutex_unlock(&session->mutex);
        return;
    }

    const turbo_media_rtp_sender_clock_t clock = {0};
    sfu_node_prompt_clock_t *prompt = &session->prompt_clock;
    /* Keep source deltas within a publication. After a rebind the first
       packet follows the last sent frame, with normal 32-bit RTP wrap. */
    const uint32_t offset = prompt->rebase
        ? prompt->next_timestamp - incoming.header.timestamp : prompt->offset;
    uint8_t rewritten[RTP_MAX_PACKET];
    if (offset != 0) {
        incoming.header.timestamp += offset;
        const int bytes = rtp_packet_serialize(&incoming, rewritten, sizeof(rewritten));
        if (bytes < 0) {
            sync_mutex_unlock(&session->mutex);
            return;
        }
        packet = rewritten;
        len = (size_t)bytes;
    }
    /* Forwarding holds node_mutex through this callback. It pins the PC
       and its track until unregister, but not the growable relay table.
       Never wait for the transport owner with its callback lock held. */
    turbo_media_track_t *target = relay_track->track;
    sync_mutex_unlock(&session->mutex);
    if (turbo_media_track_send_rtp_packet(target, packet, len, &clock) == 0 &&
        session->prompt_publisher_id[0]) {
        sync_mutex_lock(&session->mutex);
        prompt->offset = offset;
        prompt->next_timestamp = incoming.header.timestamp + prompt->frame_ticks;
        prompt->started = 1;
        /* A replacement publisher may have bound during the send. */
        prompt->rebase = !find_relay_track_by_source_ssrc_locked(session, incoming.header.ssrc);
        sync_mutex_unlock(&session->mutex);
    }
}

static void on_session_rtp_packet(turbo_media_track_t *track, const uint8_t *packet,
                                  size_t len, void *user_data) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    sfu_node_room_recording_t *recording;
    sfu_node_recording_track_t *recording_track;
    rtp_packet_t incoming;
    (void)track;

    if (!session || !session->server || !session->server->node || !packet || len == 0) {
        return;
    }

    memset(&incoming, 0, sizeof(incoming));
    if (rtp_packet_parse(&incoming, packet, len) == 0 && incoming.payload &&
        incoming.payload_len > 0) {
        sync_mutex_lock(&session->server->recording_mutex);
        recording = find_room_recording_locked(session->server, session->room_id);
        if (recording && recording->active) {
            recording_track = find_recording_track_by_ssrc_locked(
                recording, session->participant_id, incoming.header.ssrc);
            if (recording_track && recording_track->rtp_ctx &&
                turbo_recorder_write_rtp_packet(recording_track->rtp_ctx,
                                                packet, len) == 0) {
                recording_track->packet_count++;
                recording->packet_count++;
                refresh_room_recording_stats_locked(recording);
            }
        }
        sync_mutex_unlock(&session->server->recording_mutex);
    }

    sync_mutex_lock(&session->server->node_mutex);
    turbo_sfu_node_forward_packet(session->server->node, session->room_id,
                                  session->participant_id, packet, len);
    sync_mutex_unlock(&session->server->node_mutex);
}

static void destroy_webrtc_session(sfu_node_app_server_t *server,
                                   sfu_node_webrtc_session_t *session) {
    int i;

    if (!session) {
        return;
    }

    if (server && server->node) {
        sync_mutex_lock(&server->node_mutex);
        for (i = 0; i < session->auto_published_track_count; ++i) {
            const char *track_id = session->auto_published_track_ids[i];
            (void)turbo_sfu_node_unregister_published_track(
                server->node, session->room_id, track_id);
        }
        turbo_sfu_node_set_participant_packet_callback(server->node, session->room_id,
                                                       session->participant_id, NULL, NULL);
        turbo_sfu_node_set_participant_keyframe_callback(server->node, session->room_id,
                                                         session->participant_id, NULL, NULL);
        turbo_sfu_node_bind_session_pc(server->node, session->room_id, session->participant_id,
                                       session->session_id, NULL);
        if (session->resource_kind != SFU_NODE_MEDIA_RESOURCE_NONE) {
            turbo_sfu_node_remove_session(
                server->node, session->room_id, session->session_id);
        }
        sync_mutex_unlock(&server->node_mutex);

        for (i = 0; i < session->auto_published_track_count; ++i) {
            const char *track_id = session->auto_published_track_ids[i];
            (void)unregister_published_track_metadata_locked(
                server, session->room_id, track_id);
        }
        session->auto_published_track_count = 0;
        if (session->resource_kind != SFU_NODE_MEDIA_RESOURCE_NONE) {
            /* Core retirement removes every published stream of this
               participant. Drop matching server metadata as well; desired
               subscriptions remain policy for an explicitly reopened leg. */
            for (int j = server->published_track_count - 1; j >= 0; --j) {
                sfu_node_published_track_t *track = &server->published_tracks[j];
                if (strcmp(track->room_id, session->room_id) != 0 ||
                    strcmp(track->participant_id, session->participant_id) != 0)
                    continue;
                if (j + 1 < server->published_track_count) {
                    memmove(track, track + 1,
                            (size_t)(server->published_track_count - j - 1) *
                                sizeof(*track));
                }
                --server->published_track_count;
            }
        }
    }

    if (session->pc) {
        turbo_peer_connection_destroy(session->pc);
        session->pc = NULL;
    }

    for (i = 0; i < session->local_candidate_count; ++i) {
        free(session->local_candidates[i]);
    }
    free(session->local_candidates);
    session->local_candidates = NULL;
    session->local_candidate_count = 0;
    session->local_candidate_capacity = 0;

    free(session->local_answer);
    session->local_answer = NULL;
    free(session->relay_tracks);
    session->relay_tracks = NULL;
    session->relay_track_count = 0;
    session->relay_track_capacity = 0;

    sync_mutex_destroy(&session->mutex);
    free(session);
}

static void on_session_frame(turbo_media_track_t *track, const uint8_t *data,
                             size_t len, uint64_t timestamp, void *user_data) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    (void)track;
    (void)data;
    (void)len;
    (void)timestamp;

    if (!session) {
        return;
    }

    sync_mutex_lock(&session->mutex);
    session->remote_frame_count++;
    sync_mutex_unlock(&session->mutex);
}

static void on_session_state_change(turbo_peer_connection_t *pc,
                                    turbo_peer_state_t state, void *user_data) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    (void)pc;

    if (!session) {
        return;
    }

    sync_mutex_lock(&session->mutex);
    session->state = state;
    sync_mutex_unlock(&session->mutex);

}

static void on_session_track(turbo_peer_connection_t *pc, turbo_media_track_t *track,
                             void *user_data) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    turbo_rtc_media_track_type_t track_type;
    turbo_room_track_kind_t kind;
    turbo_codec_type_t codec;
    uint32_t remote_ssrc;
    uint8_t payload_type;
    char *track_id;
    int track_id_length;
    (void)pc;

    if (!session || !track || session->prompt_publisher_id[0]) {
        return;
    }

    turbo_media_track_set_user_data(track, session);
    turbo_media_track_on_frame(track, on_session_frame);
    turbo_media_track_on_rtp_packet(track, on_session_rtp_packet);

    track_type = turbo_media_track_get_type(track);
    kind = track_type == TURBO_RTC_MEDIA_TRACK_AUDIO
               ? TURBO_ROOM_TRACK_AUDIO
               : (track_type == TURBO_RTC_MEDIA_TRACK_VIDEO
                      ? TURBO_ROOM_TRACK_VIDEO
                      : 0);
    codec = turbo_media_track_get_codec(track);
    remote_ssrc = turbo_media_track_get_remote_ssrc(track);
    payload_type = turbo_media_track_get_payload_type(track);
    if (!session->server || !session->server->node || kind == 0 ||
        codec == 0 || remote_ssrc == 0 ||
        session->auto_published_track_count >= TURBO_MEDIA_MAX_TRACKS) {
        session->published_track_registration_failed = 1;
        return;
    }
    track_id = session->auto_published_track_ids[
        session->auto_published_track_count];
    track_id_length = snprintf(
        track_id, TURBO_TRACK_ID_MAX,
        session->auto_published_track_count == 0 ? "%s-%s" : "%s-%s-%d",
        session->participant_id,
        kind == TURBO_ROOM_TRACK_AUDIO ? "audio" : "video",
        session->auto_published_track_count);
    if (track_id_length <= 0 || track_id_length >= TURBO_TRACK_ID_MAX) {
        track_id[0] = '\0';
        session->published_track_registration_failed = 1;
        return;
    }
    sync_mutex_lock(&session->server->node_mutex);
    int core_track_rc = turbo_sfu_node_register_published_track(
        session->server->node, session->room_id,
        session->participant_id, track_id, remote_ssrc, &remote_ssrc, 1);
    sync_mutex_unlock(&session->server->node_mutex);
    if (core_track_rc != 0 ||
        register_published_track_metadata_locked(
            session->server, session->room_id, session->participant_id,
            track_id, remote_ssrc, &remote_ssrc, 1, kind, codec,
            payload_type) != 0) {
        sync_mutex_lock(&session->server->node_mutex);
        (void)turbo_sfu_node_unregister_published_track(
            session->server->node, session->room_id, track_id);
        sync_mutex_unlock(&session->server->node_mutex);
        track_id[0] = '\0';
        session->published_track_registration_failed = 1;
        return;
    }
    session->auto_published_track_count++;

    sync_mutex_lock(&session->mutex);
    session->remote_track_count++;
    sync_mutex_unlock(&session->mutex);
}

static void on_session_ice_candidate(turbo_peer_connection_t *pc,
                                     const char *candidate, void *user_data) {
    sfu_node_webrtc_session_t *session = (sfu_node_webrtc_session_t *)user_data;
    int i;

    (void)pc;
    if (!session || !candidate || candidate[0] == '\0') {
        return;
    }

    sync_mutex_lock(&session->mutex);
    for (i = 0; i < session->local_candidate_count; ++i) {
        if (strcmp(session->local_candidates[i], candidate) == 0) {
            sync_mutex_unlock(&session->mutex);
            return;
        }
    }

    if (ensure_capacity((void **)&session->local_candidates,
                        &session->local_candidate_capacity,
                        sizeof(char *),
                        session->local_candidate_count + 1) == 0) {
        session->local_candidates[session->local_candidate_count] = sfu_strdup(candidate);
        if (session->local_candidates[session->local_candidate_count]) {
            session->local_candidate_count++;
        }
    }
    sync_mutex_unlock(&session->mutex);
}

static void sfu_node_webrtc_thread(void *arg) {
    sfu_node_app_server_t *server = (sfu_node_app_server_t *)arg;

    if (!server) {
        return;
    }

    for (;;) {
        for (;;) {
            sfu_node_webrtc_command_t *command;

            sync_mutex_lock(&server->webrtc_command_mutex);
            command = server->webrtc_command_head;
            const int drained = !command && !server->webrtc_command_admission;
            if (command) {
                server->webrtc_command_head = command->next;
                if (!server->webrtc_command_head) {
                    server->webrtc_command_tail = NULL;
                }
                command->next = NULL;
                command->started = 1;
                if (server->webrtc_command_count > 0) {
                    server->webrtc_command_count--;
                }
            }
            sync_mutex_unlock(&server->webrtc_command_mutex);
            if (drained) {
                sync_mutex_lock(&server->mutex);
                while (server->webrtc_session_count > 0) {
                    int last = --server->webrtc_session_count;
                    destroy_webrtc_session(server, server->webrtc_sessions[last]);
                }
                sync_mutex_unlock(&server->mutex);
                return;
            }
            if (!command) {
                break;
            }

            switch (command->type) {
                case SFU_NODE_WEBRTC_COMMAND_CREATE:
                    command->result = create_webrtc_session_impl(
                        server, command->room_id, command->participant_id,
                        command->session_id, NULL);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_CREATE_OWNED:
                    command->result = create_owned_media_session_impl(
                        server, command->room_id, command->participant_id,
                        command->session_id, command->resource_kind,
                        command->prompt_publisher_id);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_REMOVE:
                    command->result = remove_webrtc_session_impl(
                        server, command->room_id, command->session_id,
                        command->participant_id, command->resource_kind);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_REMOVE_ROOM:
                    command->result = remove_room_webrtc_sessions_impl(
                        server, command->room_id);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_DISCONNECT_MEDIA_PARTICIPANT:
                    command->result = disconnect_media_participant_impl(
                        server, command->room_id, command->participant_id);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_SET_OFFER:
                    command->result = set_remote_offer_impl(
                        server, command->room_id, command->session_id,
                        command->text);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_ADD_CANDIDATE:
                    command->result = add_remote_ice_candidate_impl(
                        server, command->room_id, command->session_id,
                        command->text);
                    break;
                case SFU_NODE_WEBRTC_COMMAND_APPLY_SDPFRAG:
                    command->result = apply_remote_ice_sdpfrag_impl(
                        server, command->room_id, command->participant_id,
                        command->session_id, command->resource_kind,
                        command->expected_version, command->text, command->text_len, command->output,
                        command->output_capacity, command->version_out);
                    break;
                default:
                    command->result = -1;
                    break;
            }

            sync_mutex_lock(&server->webrtc_command_mutex);
            command->done = 1;
            sync_cond_broadcast(&server->webrtc_command_cond);
            sync_mutex_unlock(&server->webrtc_command_mutex);
        }
        sfu_node_app_server_poll_webrtc(server);
        sync_mutex_lock(&server->webrtc_command_mutex);
        if (!server->webrtc_command_head && server->webrtc_command_admission) {
            (void)sync_cond_timedwait(&server->webrtc_cond,
                                      &server->webrtc_command_mutex,
                                      SFU_NODE_WEBRTC_POLL_INTERVAL_NS);
        }
        sync_mutex_unlock(&server->webrtc_command_mutex);
    }
}

static int submit_webrtc_command(sfu_node_app_server_t *server,
                                 sfu_node_webrtc_command_t *command) {
    const uint64_t deadline_ms = monotonic_ms() + SFU_NODE_WEBRTC_COMMAND_TIMEOUT_MS;
    sync_mutex_lock(&server->webrtc_command_mutex);
    if (!server->webrtc_command_admission ||
        server->webrtc_command_count >= SFU_NODE_WEBRTC_COMMAND_QUEUE_CAPACITY) {
        sync_mutex_unlock(&server->webrtc_command_mutex);
        return -1;
    }
    command->started = 0;
    command->done = 0;
    command->next = NULL;
    if (server->webrtc_command_tail) {
        server->webrtc_command_tail->next = command;
    } else {
        server->webrtc_command_head = command;
    }
    server->webrtc_command_tail = command;
    server->webrtc_command_count++;
    sync_cond_signal(&server->webrtc_cond);
    while (!command->done) {
        if (!command->started) {
            const uint64_t now_ms = monotonic_ms();
            if (now_ms >= deadline_ms) {
                sfu_node_webrtc_command_t *prev = NULL;
                sfu_node_webrtc_command_t *curr = server->webrtc_command_head;
                while (curr && curr != command) {
                    prev = curr;
                    curr = curr->next;
                }
                if (curr == command) {
                    if (prev) {
                        prev->next = curr->next;
                    } else {
                        server->webrtc_command_head = curr->next;
                    }
                    if (server->webrtc_command_tail == curr) {
                        server->webrtc_command_tail = prev;
                    }
                    curr->next = NULL;
                    if (server->webrtc_command_count > 0) {
                        server->webrtc_command_count--;
                    }
                    sync_mutex_unlock(&server->webrtc_command_mutex);
                    return -1;
                }
            } else {
                const uint64_t remaining_ms = deadline_ms - now_ms;
                (void)sync_cond_timedwait(&server->webrtc_command_cond,
                                          &server->webrtc_command_mutex,
                                          remaining_ms * UINT64_C(1000000));
                continue;
            }
        }
        /* Once started, wait until the worker finishes accessing borrowed buffers. */
        sync_cond_wait(
            &server->webrtc_command_cond, &server->webrtc_command_mutex);
    }
    sync_mutex_unlock(&server->webrtc_command_mutex);
    return command->result;
}

void sfu_node_app_server_poll_webrtc(sfu_node_app_server_t *server) {
    if (!server) {
        return;
    }

    sync_mutex_lock(&server->mutex);
    for (int i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];

        if (!session->pc) {
            continue;
        }

        turbo_peer_connection_poll(session->pc);
    }
    sync_mutex_unlock(&server->mutex);
}

sfu_node_app_server_t *sfu_node_app_server_create(const sfu_node_app_config_t *config) {
    sfu_node_app_server_t *server;
    turbo_sfu_node_config_t node_config;

    if (!config || sfu_node_app_config_validate(config) != 0) {
        return NULL;
    }

    server = (sfu_node_app_server_t *)calloc(1, sizeof(*server));
    if (!server) {
        return NULL;
    }

    if (sfu_node_app_config_copy(&server->config, config) != 0) {
        free(server);
        return NULL;
    }
    if (server->config.auth_dynamic_revocation_capacity > 0) {
        server->revocation_projection =
            turbo_media_revocation_projection_create(
                (size_t)server->config.auth_dynamic_revocation_capacity);
        if (!server->revocation_projection) {
            sfu_node_app_config_cleanup(&server->config);
            free(server);
            return NULL;
        }
    }
    memset(&node_config, 0, sizeof(node_config));
    node_config.node_id = server->config.node_id;
    node_config.max_rooms = server->config.max_rooms;
    node_config.default_room_capacity = server->config.default_room_capacity;
    server->node = turbo_sfu_node_create(&node_config);
    if (!server->node) {
        turbo_media_revocation_projection_destroy(
            server->revocation_projection);
        server->revocation_projection = NULL;
        sfu_node_app_config_cleanup(&server->config);
        free(server);
        return NULL;
    }
    if (server->config.tenant_quota_capacity > 0) {
        server->tenant_quota_projection =
            turbo_media_tenant_quota_projection_create(
                server->config.node_id,
                (size_t)server->config.tenant_quota_capacity);
        if (!server->tenant_quota_projection) {
            turbo_sfu_node_destroy(server->node);
            server->node = NULL;
            turbo_media_revocation_projection_destroy(
                server->revocation_projection);
            server->revocation_projection = NULL;
            sfu_node_app_config_cleanup(&server->config);
            free(server);
            return NULL;
        }
        sync_mutex_init(&server->tenant_quota_mutex);
        server->tenant_quota_mutex_initialized = 1;
    }

    sync_mutex_init(&server->node_mutex);
    sync_mutex_init(&server->mutex);
    sync_mutex_init(&server->recording_mutex);
    atomic_init(&server->running, 0);
    atomic_init(&server->webrtc_worker_managed, 0);
    sync_mutex_init(&server->webrtc_command_mutex);
    sync_cond_init(&server->webrtc_cond);
    sync_cond_init(&server->webrtc_command_cond);

    server->http_api = sfu_node_http_api_create(server);
    if (!server->http_api) {
        sync_cond_destroy(&server->webrtc_command_cond);
        sync_cond_destroy(&server->webrtc_cond);
        sync_mutex_destroy(&server->webrtc_command_mutex);
        sync_mutex_destroy(&server->recording_mutex);
        sync_mutex_destroy(&server->mutex);
        sync_mutex_destroy(&server->node_mutex);
        turbo_sfu_node_destroy(server->node);
        if (server->tenant_quota_projection) {
            turbo_media_tenant_quota_projection_destroy(
                server->tenant_quota_projection);
            server->tenant_quota_projection = NULL;
        }
        if (server->tenant_quota_mutex_initialized) {
            sync_mutex_destroy(&server->tenant_quota_mutex);
            server->tenant_quota_mutex_initialized = 0;
        }
        turbo_media_revocation_projection_destroy(
            server->revocation_projection);
        server->revocation_projection = NULL;
        sfu_node_app_config_cleanup(&server->config);
        free(server);
        return NULL;
    }

    return server;
}

static void stop_webrtc_worker(sfu_node_app_server_t *server) {
    sync_mutex_lock(&server->webrtc_command_mutex);
    if (!server->webrtc_command_admission) {
        while (server->webrtc_thread_started) {
            sync_cond_wait(&server->webrtc_command_cond, &server->webrtc_command_mutex);
        }
        sync_mutex_unlock(&server->webrtc_command_mutex);
        return;
    }
    server->webrtc_command_admission = 0;
    sync_cond_signal(&server->webrtc_cond);
    sync_mutex_unlock(&server->webrtc_command_mutex);

    sync_thread_join(&server->webrtc_thread);
    sync_mutex_lock(&server->webrtc_command_mutex);
    server->webrtc_thread_started = 0;
    sync_cond_broadcast(&server->webrtc_command_cond);
    sync_mutex_unlock(&server->webrtc_command_mutex);
}

int sfu_node_app_server_start(sfu_node_app_server_t *server) {
    if (!server || !server->node) {
        return -1;
    }

    if (sfu_node_app_server_ensure_webrtc_worker(server) != 0) {
        return -1;
    }
    if (server->http_api &&
        sfu_node_http_api_start(server->http_api, server->config.bind_host,
                                server->config.bind_port) != 0) {
        stop_webrtc_worker(server);
        return -1;
    }

    atomic_store(&server->running, 1);
    return 0;
}

int sfu_node_app_server_ensure_webrtc_worker(sfu_node_app_server_t *server) {
    if (!server || !server->node) {
        return -1;
    }
    sync_mutex_lock(&server->webrtc_command_mutex);
    if (server->webrtc_thread_started) {
        int status = server->webrtc_command_admission ? 0 : -1;
        sync_mutex_unlock(&server->webrtc_command_mutex);
        return status;
    }
    if (sync_thread_create(&server->webrtc_thread, sfu_node_webrtc_thread, server) != 0) {
        sync_mutex_unlock(&server->webrtc_command_mutex);
        return -1;
    }
    server->webrtc_thread_started = 1;
    server->webrtc_command_admission = 1;
    /* A managed server keeps dispatching through admission after stop. */
    atomic_store(&server->webrtc_worker_managed, 1);
    sync_mutex_unlock(&server->webrtc_command_mutex);
    return 0;
}

int sfu_node_app_server_run(sfu_node_app_server_t *server,
    const volatile sig_atomic_t *stop_requested) {
    if (!server || !stop_requested || !atomic_load(&server->running)) {
        return -1;
    }

    if (server->config.dry_run) {
        printf("sfu_node: dry-run complete\n");
        return 0;
    }

    printf("sfu_node: running on %s:%d with node_id=%s\n",
           server->config.bind_host,
           server->config.bind_port,
           server->config.node_id);

    while (!*stop_requested && atomic_load(&server->running)) {
        sfu_node_sleep_ms(100);
    }

    return 0;
}

void sfu_node_app_server_stop(sfu_node_app_server_t *server) {
    if (!server) {
        return;
    }

    atomic_store(&server->running, 0);
    if (server->http_api) {
        sfu_node_http_api_stop(server->http_api);
    }
    stop_webrtc_worker(server);
}

void sfu_node_app_server_destroy(sfu_node_app_server_t *server) {
    int i;

    if (!server) {
        return;
    }

    sfu_node_app_server_stop(server);

    if (server->http_api) {
        sfu_node_http_api_destroy(server->http_api);
    }

    for (i = 0; i < server->webrtc_session_count; ++i) {
        destroy_webrtc_session(server, server->webrtc_sessions[i]);
    }
    free(server->webrtc_sessions);
    free(server->published_tracks);
    free(server->subscriptions);

    sync_mutex_lock(&server->recording_mutex);
    for (i = 0; i < server->room_recording_count; ++i) {
        destroy_room_recording_locked(&server->room_recordings[i]);
    }
    free(server->room_recordings);
    sync_mutex_unlock(&server->recording_mutex);
    sync_mutex_destroy(&server->recording_mutex);
    sync_mutex_destroy(&server->mutex);
    sync_cond_destroy(&server->webrtc_command_cond);
    sync_cond_destroy(&server->webrtc_cond);
    sync_mutex_destroy(&server->webrtc_command_mutex);

    if (server->node) {
        turbo_sfu_node_destroy(server->node);
    }
    sync_mutex_destroy(&server->node_mutex);
    turbo_media_revocation_projection_destroy(
        server->revocation_projection);
    server->revocation_projection = NULL;
    if (server->tenant_quota_projection) {
        turbo_media_tenant_quota_projection_destroy(
            server->tenant_quota_projection);
        server->tenant_quota_projection = NULL;
    }
    if (server->tenant_quota_mutex_initialized) {
        sync_mutex_destroy(&server->tenant_quota_mutex);
        server->tenant_quota_mutex_initialized = 0;
    }
    sfu_node_app_config_cleanup(&server->config);
    free(server);
}

turbo_sfu_node_t *sfu_node_app_server_get_node(sfu_node_app_server_t *server) {
    return server ? server->node : NULL;
}

void sfu_node_app_server_lock_node(sfu_node_app_server_t *server) {
    if (server) {
        sync_mutex_lock(&server->node_mutex);
    }
}

void sfu_node_app_server_unlock_node(sfu_node_app_server_t *server) {
    if (server) {
        sync_mutex_unlock(&server->node_mutex);
    }
}

const sfu_node_app_config_t *sfu_node_app_server_get_config(sfu_node_app_server_t *server) {
    return server ? &server->config : NULL;
}

int sfu_node_app_server_dynamic_revocation_enabled(
    sfu_node_app_server_t *server) {
    return server && server->revocation_projection;
}

turbo_media_auth_revocation_status_t
sfu_node_app_server_revocation_check(
    void *context, const uint8_t *sha256, size_t sha256_size) {
    sfu_node_app_server_t *server =
        (sfu_node_app_server_t *)context;
    if (!server || !server->revocation_projection) {
        return TURBO_MEDIA_AUTH_REVOCATION_UNKNOWN;
    }
    return turbo_media_revocation_projection_check_digest(
        server->revocation_projection, sha256, sha256_size);
}

turbo_media_revocation_apply_result_t
sfu_node_app_server_apply_revocation_snapshot(
    sfu_node_app_server_t *server, uint64_t epoch, uint64_t sequence,
    const char *const *sha256_hex, size_t count) {
    if (!server || !server->revocation_projection) {
        return TURBO_MEDIA_REVOCATION_APPLY_ERROR;
    }
    return turbo_media_revocation_projection_apply_snapshot(
        server->revocation_projection, epoch, sequence, sha256_hex, count);
}

turbo_media_revocation_apply_result_t
sfu_node_app_server_apply_revocation(
    sfu_node_app_server_t *server, uint64_t epoch, uint64_t sequence,
    const char *sha256_hex) {
    if (!server || !server->revocation_projection) {
        return TURBO_MEDIA_REVOCATION_APPLY_ERROR;
    }
    return turbo_media_revocation_projection_apply_revoke(
        server->revocation_projection, epoch, sequence, sha256_hex);
}

int sfu_node_app_server_get_revocation_status(
    sfu_node_app_server_t *server, int *out_synchronized,
    uint64_t *out_epoch, uint64_t *out_sequence, size_t *out_count) {
    if (!server || !server->revocation_projection) {
        return -1;
    }
    return turbo_media_revocation_projection_status(
        server->revocation_projection, out_synchronized,
        out_epoch, out_sequence, out_count);
}

int sfu_node_app_server_tenant_quota_enabled(
    sfu_node_app_server_t *server) {
    return server && server->tenant_quota_projection &&
           server->tenant_quota_mutex_initialized;
}

turbo_media_tenant_quota_apply_result_t
sfu_node_app_server_apply_tenant_quota_snapshot(
    sfu_node_app_server_t *server, const char *node_id,
    uint64_t epoch, uint64_t sequence,
    const turbo_media_tenant_quota_lease_t *leases,
    size_t lease_count) {
    turbo_media_tenant_quota_apply_result_t result;

    if (!sfu_node_app_server_tenant_quota_enabled(server) ||
        !node_id || strcmp(server->config.node_id, node_id) != 0) {
        return TURBO_MEDIA_TENANT_QUOTA_APPLY_ERROR;
    }
    sync_mutex_lock(&server->tenant_quota_mutex);
    result = turbo_media_tenant_quota_apply_snapshot(
        server->tenant_quota_projection, epoch, sequence,
        leases, lease_count);
    sync_mutex_unlock(&server->tenant_quota_mutex);
    return result;
}

turbo_media_tenant_quota_apply_result_t
sfu_node_app_server_apply_tenant_quota_update(
    sfu_node_app_server_t *server, const char *node_id,
    uint64_t epoch, uint64_t sequence,
    const turbo_media_tenant_quota_lease_t *lease) {
    turbo_media_tenant_quota_apply_result_t result;

    if (!sfu_node_app_server_tenant_quota_enabled(server) ||
        !node_id || strcmp(server->config.node_id, node_id) != 0) {
        return TURBO_MEDIA_TENANT_QUOTA_APPLY_ERROR;
    }
    sync_mutex_lock(&server->tenant_quota_mutex);
    result = turbo_media_tenant_quota_apply_update(
        server->tenant_quota_projection, epoch, sequence, lease);
    sync_mutex_unlock(&server->tenant_quota_mutex);
    return result;
}

int sfu_node_app_server_get_tenant_quota_status(
    sfu_node_app_server_t *server, int *out_synchronized,
    uint64_t *out_epoch, uint64_t *out_sequence,
    size_t *out_lease_count) {
    int result;

    if (!sfu_node_app_server_tenant_quota_enabled(server)) {
        return -1;
    }
    sync_mutex_lock(&server->tenant_quota_mutex);
    result = turbo_media_tenant_quota_status(
        server->tenant_quota_projection, out_synchronized,
        out_epoch, out_sequence, out_lease_count);
    sync_mutex_unlock(&server->tenant_quota_mutex);
    return result;
}

turbo_media_tenant_quota_reserve_result_t
sfu_node_app_server_tenant_quota_reserve(
    sfu_node_app_server_t *server, const char *tenant_id,
    turbo_media_tenant_quota_resource_t resource,
    uint32_t amount, uint64_t now_unix_ms) {
    turbo_media_tenant_quota_reserve_result_t result;

    if (!sfu_node_app_server_tenant_quota_enabled(server)) {
        return TURBO_MEDIA_TENANT_QUOTA_RESERVE_UNKNOWN;
    }
    sync_mutex_lock(&server->tenant_quota_mutex);
    result = turbo_media_tenant_quota_reserve(
        server->tenant_quota_projection, tenant_id, resource,
        amount, now_unix_ms);
    sync_mutex_unlock(&server->tenant_quota_mutex);
    return result;
}

int sfu_node_app_server_tenant_quota_release(
    sfu_node_app_server_t *server, const char *tenant_id,
    turbo_media_tenant_quota_resource_t resource,
    uint32_t amount) {
    int result;

    if (!sfu_node_app_server_tenant_quota_enabled(server)) {
        return -1;
    }
    sync_mutex_lock(&server->tenant_quota_mutex);
    result = turbo_media_tenant_quota_release(
        server->tenant_quota_projection, tenant_id, resource, amount);
    sync_mutex_unlock(&server->tenant_quota_mutex);
    return result;
}

int sfu_node_app_server_set_draining(sfu_node_app_server_t *server, int draining) {
    if (!server) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    server->draining = draining ? 1 : 0;
    sync_mutex_unlock(&server->mutex);
    return 0;
}

int sfu_node_app_server_is_draining(sfu_node_app_server_t *server) {
    int draining;

    if (!server) {
        return 0;
    }

    sync_mutex_lock(&server->mutex);
    draining = server->draining;
    sync_mutex_unlock(&server->mutex);
    return draining;
}

static int create_webrtc_session_impl(sfu_node_app_server_t *server,
                                      const char *room_id,
                                      const char *participant_id,
                                      const char *session_id,
                                      const char *prompt_publisher_id) {
    sfu_node_webrtc_session_t *session;
    turbo_peer_config_t peer_config;
    turbo_peer_callbacks_t callbacks;
    turbo_sfu_node_room_stats_t room_stats;
    turbo_sfu_node_participant_stats_t participant_stats;

    if (!server || !room_id || !participant_id || !session_id) {
        return -1;
    }

    memset(&room_stats, 0, sizeof(room_stats));
    memset(&participant_stats, 0, sizeof(participant_stats));
    sync_mutex_lock(&server->node_mutex);
    int stats_ok =
        turbo_sfu_node_get_room_stats(server->node, room_id, &room_stats) == 0 &&
        turbo_sfu_node_get_participant_stats(server->node, room_id, participant_id,
                                             &participant_stats) == 0;
    sync_mutex_unlock(&server->node_mutex);
    if (!stats_ok) {
        return -1;
    }

    session = (sfu_node_webrtc_session_t *)calloc(1, sizeof(*session));
    if (!session) {
        return -1;
    }
    session->server = server;
    copy_string(session->room_id, sizeof(session->room_id), room_id);
    copy_string(session->participant_id, sizeof(session->participant_id), participant_id);
    copy_string(session->session_id, sizeof(session->session_id), session_id);
    if (prompt_publisher_id) {
        copy_string(session->prompt_publisher_id, sizeof(session->prompt_publisher_id),
                    prompt_publisher_id);
    }
    session->state = TURBO_PEER_STATE_NEW;
    session->resource_version = 1;
    sync_mutex_init(&session->mutex);

    memset(&peer_config, 0, sizeof(peer_config));
    peer_config.stun_servers = (const char **)server->config.stun_servers;
    peer_config.stun_server_count = server->config.stun_server_count;
    peer_config.turn_servers = (const char **)server->config.turn_servers;
    peer_config.turn_server_count = server->config.turn_server_count;
    peer_config.allow_loopback = server->config.ice_allow_loopback;
    peer_config.disable_datachannel = 1;
    peer_config.user_data = session;

    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.on_state_change = on_session_state_change;
    callbacks.on_track = on_session_track;
    callbacks.on_ice_candidate = on_session_ice_candidate;

    session->pc = turbo_peer_connection_create(&peer_config, &callbacks);
    if (!session->pc) {
        sync_mutex_destroy(&session->mutex);
        free(session);
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    if (find_webrtc_session_locked(server, room_id, session_id) ||
        find_webrtc_session_by_participant_locked(server, room_id, participant_id) ||
        ensure_capacity((void **)&server->webrtc_sessions, &server->webrtc_session_capacity,
                        sizeof(sfu_node_webrtc_session_t *),
                        server->webrtc_session_count + 1) != 0) {
        sync_mutex_unlock(&server->mutex);
        destroy_webrtc_session(server, session);
        return -1;
    }

    sync_mutex_lock(&server->node_mutex);
    if (turbo_sfu_node_bind_session_pc(server->node, room_id, participant_id, session_id,
                                       session->pc) != 0) {
        sync_mutex_unlock(&server->node_mutex);
        sync_mutex_unlock(&server->mutex);
        destroy_webrtc_session(server, session);
        return -1;
    }

    if (turbo_sfu_node_set_participant_keyframe_callback(server->node, room_id, participant_id,
                                                         on_sfu_keyframe_request, session) != 0) {
        turbo_sfu_node_bind_session_pc(server->node, room_id, participant_id, session_id, NULL);
        sync_mutex_unlock(&server->node_mutex);
        sync_mutex_unlock(&server->mutex);
        destroy_webrtc_session(server, session);
        return -1;
    }

    if ((prompt_publisher_id && turbo_sfu_node_limit_receiver_source(
            server->node, room_id, participant_id, prompt_publisher_id) != 0) ||
        turbo_sfu_node_set_participant_packet_callback(server->node, room_id, participant_id,
                                                       on_sfu_packet, session) != 0) {
        turbo_sfu_node_set_participant_keyframe_callback(server->node, room_id, participant_id,
                                                         NULL, NULL);
        turbo_sfu_node_bind_session_pc(server->node, room_id, participant_id, session_id, NULL);
        sync_mutex_unlock(&server->node_mutex);
        sync_mutex_unlock(&server->mutex);
        destroy_webrtc_session(server, session);
        return -1;
    }
    sync_mutex_unlock(&server->node_mutex);

    sync_session_relay_tracks_locked(server, session);

    server->webrtc_sessions[server->webrtc_session_count++] = session;
    sync_mutex_unlock(&server->mutex);

    if (!prompt_publisher_id && apply_desired_subscriptions_for_participant(
            server, room_id, participant_id) != 0) {
        remove_webrtc_session_impl(server, room_id, session_id,
                                   NULL, SFU_NODE_MEDIA_RESOURCE_NONE);
        return -1;
    }

    return 0;
}

int sfu_node_app_server_create_webrtc_session(sfu_node_app_server_t *server,
                                              const char *room_id,
                                              const char *participant_id,
                                              const char *session_id) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_CREATE,
        .room_id = room_id,
        .participant_id = participant_id,
        .session_id = session_id
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return create_webrtc_session_impl(
        server, room_id, participant_id, session_id, NULL);
}

static int create_owned_media_session_impl(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    const char *prompt_publisher_id) {
    sfu_node_webrtc_session_t *session;

    if (!server || !server->node || !room_id || !participant_id || !session_id ||
        !media_resource_kind_valid(kind)) {
        return -1;
    }
    sync_mutex_lock(&server->node_mutex);
    int add_rc = turbo_sfu_node_add_session(
        server->node, room_id, participant_id, session_id, NULL);
    sync_mutex_unlock(&server->node_mutex);
    if (add_rc != 0) {
        return -1;
    }
    if (create_webrtc_session_impl(
            server, room_id, participant_id, session_id, prompt_publisher_id) != 0) {
        sync_mutex_lock(&server->node_mutex);
        turbo_sfu_node_remove_session(server->node, room_id, session_id);
        sync_mutex_unlock(&server->node_mutex);
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!session) {
        sync_mutex_unlock(&server->mutex);
        remove_webrtc_session_impl(server, room_id, session_id,
                                   NULL, SFU_NODE_MEDIA_RESOURCE_NONE);
        sync_mutex_lock(&server->node_mutex);
        turbo_sfu_node_remove_session(server->node, room_id, session_id);
        sync_mutex_unlock(&server->node_mutex);
        return -1;
    }
    session->resource_kind = kind;
    sync_mutex_unlock(&server->mutex);
    return 0;
}

static int create_owned_media_session(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    const char *prompt_publisher_id) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_CREATE_OWNED,
        .room_id = room_id,
        .participant_id = participant_id,
        .session_id = session_id,
        .prompt_publisher_id = prompt_publisher_id,
        .resource_kind = kind
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return create_owned_media_session_impl(
        server, room_id, participant_id, session_id, kind, prompt_publisher_id);
}

int sfu_node_app_server_create_owned_media_session(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind) {
    return create_owned_media_session(server, room_id, participant_id, session_id, kind, NULL);
}

int sfu_node_app_create_prompt_receiver(sfu_node_app_server_t *server, const char *room_id,
                                        const char *receiver_id, const char *session_id,
                                        const char *publisher_id) {
    return create_owned_media_session(server, room_id, receiver_id, session_id,
                                      SFU_NODE_MEDIA_RESOURCE_WHEP, publisher_id);
}

static int remove_webrtc_session_impl(sfu_node_app_server_t *server,
                                      const char *room_id,
                                      const char *session_id,
                                      const char *participant_id,
                                      sfu_node_media_resource_kind_t kind) {
    int i;

    if (!server || !room_id || !session_id) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    for (i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (strcmp(session->room_id, room_id) == 0 &&
            strcmp(session->session_id, session_id) == 0) {
            if (kind != SFU_NODE_MEDIA_RESOURCE_NONE &&
                !media_resource_matches(session, participant_id, kind)) {
                sync_mutex_unlock(&server->mutex);
                return SFU_NODE_MEDIA_SESSION_NOT_FOUND;
            }
            destroy_webrtc_session(server, session);
            if (i + 1 < server->webrtc_session_count) {
                memmove(&server->webrtc_sessions[i], &server->webrtc_sessions[i + 1],
                        (size_t)(server->webrtc_session_count - i - 1) *
                            sizeof(sfu_node_webrtc_session_t *));
            }
            server->webrtc_session_count--;
            sync_mutex_unlock(&server->mutex);
            return 0;
        }
    }
    sync_mutex_unlock(&server->mutex);
    return kind == SFU_NODE_MEDIA_RESOURCE_NONE ? -1 : SFU_NODE_MEDIA_SESSION_NOT_FOUND;
}

int sfu_node_app_server_remove_webrtc_session(sfu_node_app_server_t *server,
                                              const char *room_id,
                                              const char *session_id) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_REMOVE,
        .room_id = room_id,
        .session_id = session_id
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return remove_webrtc_session_impl(server, room_id, session_id,
                                   NULL, SFU_NODE_MEDIA_RESOURCE_NONE);
}

static int disconnect_media_participant_impl(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id) {
    int i;

    if (!server || !room_id || !participant_id) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    for (i = 0; i < server->webrtc_session_count; ++i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (strcmp(session->room_id, room_id) == 0 &&
            strcmp(session->participant_id, participant_id) == 0) {
            if (session->resource_kind == SFU_NODE_MEDIA_RESOURCE_NONE) {
                sync_mutex_unlock(&server->mutex);
                return -1;
            }
            destroy_webrtc_session(server, session);
            if (i + 1 < server->webrtc_session_count) {
                memmove(&server->webrtc_sessions[i],
                        &server->webrtc_sessions[i + 1],
                        (size_t)(server->webrtc_session_count - i - 1) *
                            sizeof(sfu_node_webrtc_session_t *));
            }
            server->webrtc_session_count--;
            sync_mutex_unlock(&server->mutex);
            return 0;
        }
    }
    sync_mutex_unlock(&server->mutex);
    return -1;
}

int sfu_node_app_server_disconnect_media_participant(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_DISCONNECT_MEDIA_PARTICIPANT,
        .room_id = room_id,
        .participant_id = participant_id
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return disconnect_media_participant_impl(server, room_id, participant_id);
}

static int remove_room_webrtc_sessions_impl(sfu_node_app_server_t *server,
                                            const char *room_id) {
    int removed = 0;

    if (!server || !room_id) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    for (int i = server->webrtc_session_count - 1; i >= 0; --i) {
        sfu_node_webrtc_session_t *session = server->webrtc_sessions[i];
        if (strcmp(session->room_id, room_id) != 0) {
            continue;
        }

        destroy_webrtc_session(server, session);
        if (i + 1 < server->webrtc_session_count) {
            memmove(&server->webrtc_sessions[i], &server->webrtc_sessions[i + 1],
                    (size_t)(server->webrtc_session_count - i - 1) *
                        sizeof(sfu_node_webrtc_session_t *));
        }
        server->webrtc_session_count--;
        removed++;
    }
    sync_mutex_unlock(&server->mutex);
    return removed;
}

int sfu_node_app_server_remove_room_webrtc_sessions(sfu_node_app_server_t *server,
                                                    const char *room_id) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_REMOVE_ROOM,
        .room_id = room_id
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return remove_room_webrtc_sessions_impl(server, room_id);
}

static int set_remote_offer_impl(sfu_node_app_server_t *server,
                                 const char *room_id,
                                 const char *session_id,
                                 const char *sdp) {
    sfu_node_webrtc_session_t *session;
    char answer[SFU_NODE_LOCAL_SDP_CAPACITY];
    char *stored_answer;

    if (!server || !room_id || !session_id || !sdp) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!session || !session->pc) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    if (session->prompt_publisher_id[0]) {
        char track_id[TURBO_TRACK_ID_MAX];
        const int length = fmt(track_id, sizeof(track_id), "{}-audio",
                               session->prompt_publisher_id);
        sfu_node_published_track_t *track = length > 0 && (size_t)length < sizeof(track_id)
            ? find_published_track_locked(server, room_id, track_id) : NULL;
        if (!track || !track->metadata_ready || !is_call_prompt_track(session, track)) {
            sync_mutex_unlock(&server->mutex);
            return SFU_NODE_PROMPT_PUBLISHER_UNAVAILABLE;
        }
        if (ensure_session_relay_track_locked(session, track) != 0) {
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
    }
    if (turbo_peer_connection_set_remote_description(session->pc, "offer", sdp) != 0) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }
    if (session->published_track_registration_failed) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    sync_session_relay_tracks_locked(server, session);
    if (turbo_peer_connection_create_answer(session->pc, answer, sizeof(answer)) <= 0) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    stored_answer = sfu_strdup(answer);
    if (!stored_answer) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    sync_mutex_lock(&session->mutex);
    free(session->local_answer);
    session->local_answer = stored_answer;
    session->remote_description_set = 1;
    sync_mutex_unlock(&session->mutex);

    sync_mutex_unlock(&server->mutex);

    return 0;
}

int sfu_node_app_server_set_remote_offer(sfu_node_app_server_t *server,
                                         const char *room_id,
                                         const char *session_id,
                                         const char *sdp) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_SET_OFFER,
        .room_id = room_id,
        .session_id = session_id,
        .text = sdp
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return set_remote_offer_impl(server, room_id, session_id, sdp);
}

static int add_remote_ice_candidate_impl(sfu_node_app_server_t *server,
                                         const char *room_id,
                                         const char *session_id,
                                         const char *candidate) {
    sfu_node_webrtc_session_t *session;
    int rc;

    if (!server || !room_id || !session_id || !candidate) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!session || !session->pc) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    rc = turbo_peer_connection_add_ice_candidate(session->pc, candidate);

    sync_mutex_unlock(&server->mutex);

    return rc;
}

int sfu_node_app_server_add_remote_ice_candidate(sfu_node_app_server_t *server,
                                                 const char *room_id,
                                                 const char *session_id,
                                                 const char *candidate) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_ADD_CANDIDATE,
        .room_id = room_id,
        .session_id = session_id,
        .text = candidate
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return add_remote_ice_candidate_impl(
        server, room_id, session_id, candidate);
}

char *sfu_node_app_server_copy_local_answer(sfu_node_app_server_t *server,
                                            const char *room_id,
                                            const char *participant_id,
                                            const char *session_id) {
    sfu_node_webrtc_session_t *session;
    char *answer = NULL;

    if (!server || !room_id || !participant_id || !session_id) {
        return NULL;
    }
    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (session && strcmp(session->participant_id, participant_id) == 0) {
        sync_mutex_lock(&session->mutex);
        if (session->local_answer) {
            answer = sfu_strdup(session->local_answer);
        }
        sync_mutex_unlock(&session->mutex);
    }
    sync_mutex_unlock(&server->mutex);
    return answer;
}

int sfu_node_app_server_get_media_session_version(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind, uint64_t *version_out) {
    sfu_node_webrtc_session_t *session;

    if (!server || !room_id || !participant_id || !session_id || !version_out ||
        !media_resource_kind_valid(kind)) {
        return -1;
    }
    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!media_resource_matches(session, participant_id, kind)) {
        sync_mutex_unlock(&server->mutex);
        return SFU_NODE_MEDIA_SESSION_NOT_FOUND;
    }
    sync_mutex_lock(&session->mutex);
    *version_out = session->resource_version;
    sync_mutex_unlock(&session->mutex);
    sync_mutex_unlock(&server->mutex);
    return 0;
}

static int apply_remote_ice_sdpfrag_impl(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    uint64_t expected_version, const char *sdpfrag,
    size_t sdpfrag_len, char *local_sdpfrag_out,
    size_t local_sdpfrag_capacity, uint64_t *version_out) {
    sfu_node_webrtc_session_t *session;
    int result;

    if (!server || !room_id || !participant_id || !session_id || !sdpfrag ||
        sdpfrag_len == 0 || !version_out || !local_sdpfrag_out ||
        !local_sdpfrag_capacity || !media_resource_kind_valid(kind)) {
        return -1;
    }
    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!media_resource_matches(session, participant_id, kind) || !session->pc) {
        sync_mutex_unlock(&server->mutex);
        return SFU_NODE_MEDIA_SESSION_NOT_FOUND;
    }
    sync_mutex_lock(&session->mutex);
    if (session->resource_version != expected_version) {
        sync_mutex_unlock(&session->mutex);
        sync_mutex_unlock(&server->mutex);
        return SFU_NODE_MEDIA_SESSION_PRECONDITION_FAILED;
    }
    if (session->state == TURBO_PEER_STATE_CLOSED ||
        session->state == TURBO_PEER_STATE_FAILED) {
        sync_mutex_unlock(&session->mutex);
        sync_mutex_unlock(&server->mutex);
        return SFU_NODE_MEDIA_SESSION_TERMINAL;
    }
    sync_mutex_unlock(&session->mutex);

    /* Restart retains local candidate storage and credential lengths.
     * An insufficient answer buffer must not change the ICE generation. */
    if (expected_version == UINT64_MAX ||
        turbo_peer_connection_create_local_ice_sdpfrag(session->pc,
            local_sdpfrag_out, local_sdpfrag_capacity) < 0) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }
    local_sdpfrag_out[0] = '\0';
    result = turbo_peer_connection_apply_remote_ice_sdpfrag(
        session->pc, sdpfrag, sdpfrag_len);
    if (result == TURBO_ICE_SDPFRAG_REJECTED) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }
    if (result == TURBO_ICE_SDPFRAG_TERMINAL) {
        /* A terminal peer cannot retain a usable HTTP resource. Retire
         * this exact owned session on the same SFU owner, not just its
         * cached state. No rollback or recreation. */
        sync_mutex_unlock(&server->mutex);
        (void)remove_webrtc_session_impl(server, room_id, session_id,
                                        participant_id, kind);
        return SFU_NODE_MEDIA_SESSION_TERMINAL;
    }
    sync_mutex_lock(&session->mutex);
    if (result > 0) ++session->resource_version;
    *version_out = session->resource_version;
    sync_mutex_unlock(&session->mutex);
    /* The generation is already committed. Never leave the old ETag
     * valid just because serialization of the new answer fails. */
    if (result > 0 && turbo_peer_connection_create_local_ice_sdpfrag(
            session->pc, local_sdpfrag_out, local_sdpfrag_capacity) < 0) {
        local_sdpfrag_out[0] = '\0';
        sync_mutex_unlock(&server->mutex);
        (void)remove_webrtc_session_impl(server, room_id, session_id,
                                        participant_id, kind);
        return SFU_NODE_MEDIA_SESSION_TERMINAL;
    }
    sync_mutex_unlock(&server->mutex);
    return result;
}

int sfu_node_app_server_apply_remote_ice_sdpfrag(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    uint64_t expected_version, const char *sdpfrag,
    size_t sdpfrag_len, char *local_sdpfrag_out,
    size_t local_sdpfrag_capacity, uint64_t *version_out) {
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_APPLY_SDPFRAG,
        .room_id = room_id,
        .participant_id = participant_id,
        .session_id = session_id,
        .resource_kind = kind,
        .text = sdpfrag,
        .text_len = sdpfrag_len,
        .expected_version = expected_version,
        .output = local_sdpfrag_out,
        .output_capacity = local_sdpfrag_capacity,
        .version_out = version_out
    };

    if (server && atomic_load(&server->webrtc_worker_managed)) {
        return submit_webrtc_command(server, &command);
    }
    return apply_remote_ice_sdpfrag_impl(
        server, room_id, participant_id, session_id, kind, expected_version,
        sdpfrag, sdpfrag_len, local_sdpfrag_out,
        local_sdpfrag_capacity, version_out);
}

int sfu_node_app_server_remove_media_session(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind) {
    if (!server || !room_id || !participant_id || !session_id ||
        !media_resource_kind_valid(kind)) return -1;

    /* Carry authorization identity into the same owner command that
     * removes the resource, not a lookup followed by unscoped removal. */
    sfu_node_webrtc_command_t command = {
        .type = SFU_NODE_WEBRTC_COMMAND_REMOVE,
        .room_id = room_id,
        .participant_id = participant_id,
        .session_id = session_id,
        .resource_kind = kind
    };
    if (atomic_load(&server->webrtc_worker_managed))
        return submit_webrtc_command(server, &command);
    return remove_webrtc_session_impl(server, room_id, session_id, participant_id, kind);
}

int sfu_node_app_server_register_published_track(sfu_node_app_server_t *server,
                                                 const char *room_id,
                                                 const char *participant_id,
                                                 const char *track_id,
                                                 uint32_t main_ssrc,
                                                 const uint32_t *layer_ssrcs,
                                                 int layer_count,
                                                 turbo_room_track_kind_t kind,
                                                 const char *codec_name) {
    turbo_codec_type_t codec = codec_from_name(codec_name);
    int result;

    if (!server || !room_id || !participant_id || !track_id || main_ssrc == 0) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    result = register_published_track_metadata_locked(
        server, room_id, participant_id, track_id, main_ssrc, layer_ssrcs,
        layer_count, kind, codec, payload_type_for_codec(codec));
    sync_mutex_unlock(&server->mutex);
    return result;
}

int sfu_node_app_server_unregister_published_track(sfu_node_app_server_t *server,
                                                   const char *room_id,
                                                   const char *track_id) {
    if (!server || !room_id || !track_id) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    int result = unregister_published_track_metadata_locked(
        server, room_id, track_id);
    sync_mutex_unlock(&server->mutex);
    return result;
}

int sfu_node_app_server_set_track_subscription(sfu_node_app_server_t *server,
                                               const char *room_id,
                                               const char *receiver_participant_id,
                                               const char *track_id,
                                               int enabled,
                                               turbo_room_video_layer_t max_layer) {
    turbo_sfu_node_track_subscription_t subscription;

    memset(&subscription, 0, sizeof(subscription));
    copy_string(subscription.receiver_participant_id,
                sizeof(subscription.receiver_participant_id),
                receiver_participant_id);
    copy_string(subscription.track_id, sizeof(subscription.track_id), track_id);
    subscription.enabled = enabled ? 1 : 0;
    subscription.preferred_layer = max_layer;
    subscription.target_layer = max_layer;
    subscription.max_layer = max_layer;
    subscription.muted = enabled ? 0 : 1;
    return sfu_node_app_server_apply_track_subscription(server, room_id, &subscription);
}

int sfu_node_app_server_apply_track_subscription(
    sfu_node_app_server_t *server, const char *room_id,
    const turbo_sfu_node_track_subscription_t *subscription_config) {
    sfu_node_desired_subscription_t *subscription;
    int receiver_ready;

    if (!server || !room_id || !subscription_config ||
        !subscription_config->receiver_participant_id[0] ||
        !subscription_config->track_id[0]) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    subscription = find_subscription_locked(server, room_id,
                                            subscription_config->receiver_participant_id,
                                            subscription_config->track_id);
    if (!subscription) {
        if (ensure_capacity((void **)&server->subscriptions, &server->subscription_capacity,
                            sizeof(sfu_node_desired_subscription_t),
                            server->subscription_count + 1) != 0) {
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
        subscription = &server->subscriptions[server->subscription_count++];
        memset(subscription, 0, sizeof(*subscription));
        copy_string(subscription->room_id, sizeof(subscription->room_id), room_id);
        copy_string(subscription->receiver_participant_id,
                    sizeof(subscription->receiver_participant_id),
                    subscription_config->receiver_participant_id);
        copy_string(subscription->track_id, sizeof(subscription->track_id),
                    subscription_config->track_id);
    }

    subscription->enabled = subscription_config->enabled ? 1 : 0;
    subscription->priority = subscription_config->priority;
    subscription->preferred_layer = subscription_config->preferred_layer;
    subscription->target_layer = subscription_config->target_layer;
    subscription->muted = subscription_config->muted ? 1 : 0;
    copy_string(subscription->policy_source, sizeof(subscription->policy_source),
                subscription_config->policy_source);
    subscription->max_layer = subscription_config->max_layer;

    receiver_ready = find_webrtc_session_by_participant_locked(
                         server, room_id,
                         subscription->receiver_participant_id) != NULL;
    sync_mutex_unlock(&server->mutex);
    /* This succeeds immediately when core sender/receiver state is ready;
       otherwise the desired state remains pending for WHEP session creation. */
    sync_mutex_lock(&server->node_mutex);
    (void)turbo_sfu_node_apply_track_subscription(
        server->node, room_id, subscription_config);
    sync_mutex_unlock(&server->node_mutex);
    if (!receiver_ready) {
        return 0;
    }
    return apply_desired_subscriptions_for_participant(
        server, room_id, subscription_config->receiver_participant_id);
}

int sfu_node_app_server_start_recording(sfu_node_app_server_t *server,
                                        const char *room_id,
                                        const char *recording_id,
                                        const char *mode) {
    sfu_node_published_track_t *published_tracks = NULL;
    sfu_node_room_recording_t *recording;
    turbo_sfu_node_room_stats_t room_stats;
    turbo_recorder_config_t recorder_config;
    turbo_recorder_format_t format;
    const char *extension = NULL;
    int published_track_count = 0;
    int recordable_track_count = 0;
    int i;

    if (!server || !room_id || !recording_id || !mode ||
        (server->config.call_bound_room_id && !strcmp(server->config.call_bound_room_id, room_id))) {
        return -1;
    }

    memset(&room_stats, 0, sizeof(room_stats));
    sync_mutex_lock(&server->node_mutex);
    int room_ok = turbo_sfu_node_get_room_stats(server->node, room_id, &room_stats) == 0;
    sync_mutex_unlock(&server->node_mutex);
    if (!room_ok ||
        recording_format_from_mode(mode, &format, &extension) != 0) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    for (i = 0; i < server->published_track_count; ++i) {
        const sfu_node_published_track_t *track = &server->published_tracks[i];

        if (strcmp(track->room_id, room_id) != 0 || !track->metadata_ready ||
            recorder_codec_from_track(track) == (turbo_recorder_codec_t)-1) {
            continue;
        }
        published_track_count++;
    }

    if (published_track_count > 0) {
        published_tracks = (sfu_node_published_track_t *)calloc(
            (size_t)published_track_count, sizeof(*published_tracks));
    }
    if (published_track_count > 0 && !published_tracks) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    for (i = 0; i < server->published_track_count; ++i) {
        const sfu_node_published_track_t *track = &server->published_tracks[i];

        if (strcmp(track->room_id, room_id) != 0 || !track->metadata_ready ||
            recorder_codec_from_track(track) == (turbo_recorder_codec_t)-1) {
            continue;
        }
        memcpy(&published_tracks[recordable_track_count++], track, sizeof(*track));
    }
    sync_mutex_unlock(&server->mutex);

    if (recordable_track_count == 0) {
        free(published_tracks);
        return -1;
    }

    sync_mutex_lock(&server->recording_mutex);
    recording = find_room_recording_locked(server, room_id);
    if (recording && recording->active) {
        sync_mutex_unlock(&server->recording_mutex);
        free(published_tracks);
        return -1;
    }
    if (recording) {
        remove_room_recording_locked(server, room_id);
    }

    if (ensure_capacity((void **)&server->room_recordings, &server->room_recording_capacity,
                        sizeof(sfu_node_room_recording_t),
                        server->room_recording_count + 1) != 0) {
        sync_mutex_unlock(&server->recording_mutex);
        free(published_tracks);
        return -1;
    }

    recording = &server->room_recordings[server->room_recording_count++];
    memset(recording, 0, sizeof(*recording));
    copy_string(recording->room_id, sizeof(recording->room_id), room_id);
    copy_string(recording->recording_id, sizeof(recording->recording_id), recording_id);
    copy_string(recording->mode, sizeof(recording->mode), mode);
    build_recording_output_path(room_id, recording_id, extension,
                                recording->output_path, sizeof(recording->output_path));

    memset(&recorder_config, 0, sizeof(recorder_config));
    recorder_config.format = format;
    recorder_config.filename = recording->output_path;
    recorder_config.title = recording_id;
    recorder_config.comment = room_id;
    recording->recorder = turbo_recorder_create(&recorder_config);
    if (!recording->recorder) {
        remove_room_recording_locked(server, room_id);
        sync_mutex_unlock(&server->recording_mutex);
        free(published_tracks);
        return -1;
    }

    for (i = 0; i < recordable_track_count; ++i) {
        turbo_recorder_track_config_t track_config;
        sfu_node_recording_track_t *recording_track;
        int recorder_track_id;

        if (ensure_capacity((void **)&recording->tracks, &recording->track_capacity,
                            sizeof(sfu_node_recording_track_t),
                            recording->track_count + 1) != 0) {
            remove_room_recording_locked(server, room_id);
            sync_mutex_unlock(&server->recording_mutex);
            free(published_tracks);
            return -1;
        }

        fill_recorder_track_config(&published_tracks[i], &track_config);
        recorder_track_id = turbo_recorder_add_track(recording->recorder, &track_config);
        if (recorder_track_id < 0) {
            remove_room_recording_locked(server, room_id);
            sync_mutex_unlock(&server->recording_mutex);
            free(published_tracks);
            return -1;
        }

        recording_track = &recording->tracks[recording->track_count++];
        memset(recording_track, 0, sizeof(*recording_track));
        copy_string(recording_track->participant_id, sizeof(recording_track->participant_id),
                    published_tracks[i].participant_id);
        copy_string(recording_track->track_id, sizeof(recording_track->track_id),
                    published_tracks[i].track_id);
        /* A depacketizer and its clock belong to a single RTP source. */
        recording_track->ssrc = published_tracks[i].layer_ssrcs[0]
            ? published_tracks[i].layer_ssrcs[0] : published_tracks[i].main_ssrc;
        recording_track->kind = published_tracks[i].kind;
        recording_track->codec = published_tracks[i].codec;
        recording_track->recorder_track_id = recorder_track_id;
    }

    if (turbo_recorder_start(recording->recorder) != 0) {
        remove_room_recording_locked(server, room_id);
        sync_mutex_unlock(&server->recording_mutex);
        free(published_tracks);
        return -1;
    }

    for (i = 0; i < recording->track_count; ++i) {
        recording->tracks[i].rtp_ctx = turbo_recorder_create_rtp_context(
            recording->recorder, recording->tracks[i].recorder_track_id);
        if (!recording->tracks[i].rtp_ctx) {
            remove_room_recording_locked(server, room_id);
            sync_mutex_unlock(&server->recording_mutex);
            free(published_tracks);
            return -1;
        }
    }

    recording->active = 1;
    refresh_room_recording_stats_locked(recording);
    sync_mutex_unlock(&server->recording_mutex);
    free(published_tracks);
    return 0;
}

int sfu_node_app_server_stop_recording(sfu_node_app_server_t *server,
                                       const char *room_id) {
    sfu_node_room_recording_t *recording;
    int stop_rc;

    if (!server || !room_id) {
        return -1;
    }

    sync_mutex_lock(&server->recording_mutex);
    recording = find_room_recording_locked(server, room_id);
    if (!recording || !recording->recorder || !recording->active) {
        sync_mutex_unlock(&server->recording_mutex);
        return -1;
    }

    stop_rc = turbo_recorder_stop(recording->recorder);
    recording->active = 0;
    destroy_room_recording_rtp_contexts_locked(recording);
    refresh_room_recording_stats_locked(recording);
    sync_mutex_unlock(&server->recording_mutex);
    return stop_rc;
}

void sfu_node_app_server_clear_room_runtime(sfu_node_app_server_t *server,
                                            const char *room_id) {
    if (!server || !room_id) {
        return;
    }

    sync_mutex_lock(&server->mutex);
    clear_room_runtime_state_locked(server, room_id);
    sync_mutex_unlock(&server->mutex);

    sync_mutex_lock(&server->recording_mutex);
    remove_room_recording_locked(server, room_id);
    sync_mutex_unlock(&server->recording_mutex);
}

char *sfu_node_app_server_build_webrtc_session_json(sfu_node_app_server_t *server,
                                                    const char *room_id,
                                                    const char *session_id) {
    sfu_node_webrtc_session_t *session;
    char room_id_copy[TURBO_ROOM_ID_MAX];
    char participant_id_copy[TURBO_PARTICIPANT_ID_MAX];
    char session_id_copy[TURBO_PARTICIPANT_ID_MAX];
    turbo_peer_state_t state;
    int remote_description_set;
    int remote_track_count;
    int remote_frame_count;
    int relay_track_count;
    int local_candidate_count;
    char *local_answer = NULL;
    char **local_candidates = NULL;
    char *escaped_answer = NULL;
    char *json = NULL;
    size_t json_len = 512;
    size_t written = 0;

    if (!server || !room_id || !session_id) {
        return NULL;
    }

    sync_mutex_lock(&server->mutex);
    session = find_webrtc_session_locked(server, room_id, session_id);
    if (!session) {
        sync_mutex_unlock(&server->mutex);
        return NULL;
    }

    sync_mutex_lock(&session->mutex);
    copy_string(room_id_copy, sizeof(room_id_copy), session->room_id);
    copy_string(participant_id_copy, sizeof(participant_id_copy), session->participant_id);
    copy_string(session_id_copy, sizeof(session_id_copy), session->session_id);
    state = session->state;
    remote_description_set = session->remote_description_set;
    remote_track_count = session->remote_track_count;
    remote_frame_count = session->remote_frame_count;
    relay_track_count = session->relay_track_count;
    local_candidate_count = session->local_candidate_count;

    if (session->local_answer) {
        local_answer = sfu_strdup(session->local_answer);
    }
    if (local_candidate_count > 0) {
        local_candidates = (char **)calloc((size_t)local_candidate_count, sizeof(char *));
        if (!local_candidates) {
            sync_mutex_unlock(&session->mutex);
            sync_mutex_unlock(&server->mutex);
            free(local_answer);
            return NULL;
        }
        for (int i = 0; i < local_candidate_count; ++i) {
            local_candidates[i] = sfu_strdup(session->local_candidates[i]);
            if (!local_candidates[i]) {
                for (int j = 0; j < i; ++j) {
                    free(local_candidates[j]);
                }
                free(local_candidates);
                sync_mutex_unlock(&session->mutex);
                sync_mutex_unlock(&server->mutex);
                free(local_answer);
                return NULL;
            }
        }
    }
    sync_mutex_unlock(&session->mutex);
    sync_mutex_unlock(&server->mutex);

    if (local_answer) {
        escaped_answer = escape_json_string(local_answer);
        if (!escaped_answer) {
            goto cleanup;
        }
        json_len += strlen(escaped_answer);
    }

    for (int i = 0; i < local_candidate_count; ++i) {
        char *escaped_candidate = escape_json_string(local_candidates[i]);
        if (!escaped_candidate) {
            goto cleanup;
        }
        json_len += strlen(escaped_candidate) + 8;
        free(local_candidates[i]);
        local_candidates[i] = escaped_candidate;
    }

    json = (char *)malloc(json_len);
    if (!json) {
        goto cleanup;
    }

    written += (size_t)snprintf(
        json + written, json_len - written,
        "{"
        "\"room_id\":\"%s\","
        "\"participant_id\":\"%s\","
        "\"session_id\":\"%s\","
        "\"state\":\"%s\","
        "\"remote_description_set\":%s,"
        "\"remote_track_count\":%d,"
        "\"remote_frame_count\":%d,"
        "\"relay_track_count\":%d,"
        "\"local_candidate_count\":%d,"
        "\"local_answer\":",
        room_id_copy,
        participant_id_copy,
        session_id_copy,
        peer_state_name(state),
        remote_description_set ? "true" : "false",
        remote_track_count,
        remote_frame_count,
        relay_track_count,
        local_candidate_count);

    if (local_answer) {
        written += (size_t)snprintf(json + written, json_len - written, "\"%s\",",
                                    escaped_answer ? escaped_answer : "");
    } else {
        written += (size_t)snprintf(json + written, json_len - written, "null,");
    }

    written += (size_t)snprintf(json + written, json_len - written,
                                "\"local_ice_candidates\":[");
    for (int i = 0; i < local_candidate_count; ++i) {
        written += (size_t)snprintf(json + written, json_len - written, "%s\"%s\"",
                                    i == 0 ? "" : ",", local_candidates[i]);
    }
    snprintf(json + written, json_len - written, "]}");

cleanup:
    free(local_answer);
    free(escaped_answer);
    if (local_candidates) {
        for (int i = 0; i < local_candidate_count; ++i) {
            free(local_candidates[i]);
        }
        free(local_candidates);
    }

    return json;
}

char *sfu_node_app_server_build_recording_status_json(sfu_node_app_server_t *server,
                                                      const char *room_id) {
    sfu_node_room_recording_t *recording;
    char room_copy[TURBO_ROOM_ID_MAX];
    char recording_id_copy[SFU_NODE_RECORDING_ID_CAPACITY];
    char mode_copy[SFU_NODE_RECORDING_MODE_CAPACITY];
    char output_path_copy[SFU_NODE_RECORDING_PATH_CAPACITY];
    char *escaped_output_path = NULL;
    char *json = NULL;
    int active = 0;
    int track_count = 0;
    int64_t packet_count = 0;
    int64_t bytes_written = 0;
    int64_t duration_us = 0;

    if (!server || !room_id) {
        return NULL;
    }

    sync_mutex_lock(&server->recording_mutex);
    recording = find_room_recording_locked(server, room_id);
    if (!recording) {
        sync_mutex_unlock(&server->recording_mutex);
        return NULL;
    }

    refresh_room_recording_stats_locked(recording);
    copy_string(room_copy, sizeof(room_copy), recording->room_id);
    copy_string(recording_id_copy, sizeof(recording_id_copy), recording->recording_id);
    copy_string(mode_copy, sizeof(mode_copy), recording->mode);
    copy_string(output_path_copy, sizeof(output_path_copy), recording->output_path);
    active = recording->active;
    track_count = recording->track_count;
    packet_count = recording->packet_count;
    bytes_written = recording->bytes_written;
    duration_us = recording->duration_us;
    sync_mutex_unlock(&server->recording_mutex);

    escaped_output_path = escape_json_string(output_path_copy);
    if (!escaped_output_path) {
        return NULL;
    }

    json = (char *)malloc(768 + strlen(escaped_output_path));
    if (!json) {
        free(escaped_output_path);
        return NULL;
    }

    snprintf(json, 768 + strlen(escaped_output_path),
             "{"
             "\"room_id\":\"%s\","
             "\"recording_id\":\"%s\","
             "\"mode\":\"%s\","
             "\"active\":%s,"
             "\"output_path\":\"%s\","
             "\"track_count\":%d,"
             "\"packet_count\":%lld,"
             "\"total_bytes\":%lld,"
             "\"duration_us\":%lld"
             "}",
             room_copy,
             recording_id_copy,
             mode_copy,
             active ? "true" : "false",
             escaped_output_path,
             track_count,
             (long long)packet_count,
             (long long)bytes_written,
             (long long)duration_us);

    free(escaped_output_path);
    return json;
}
