#include "turbo_media_server.h"
#include "media_source_internal.h"
#include <turbo_rtp_packet.h>
#include <threads/threads.h>

#include <stdlib.h>
#include <string.h>

#define TURBO_MEDIA_SERVER_DEFAULT_VHOST "default"
#define TURBO_MEDIA_SERVER_DEFAULT_APP "live"
#define TURBO_MEDIA_RTMP_VIDEO_TRACK_ID 0
#define TURBO_MEDIA_RTMP_AUDIO_TRACK_ID 1
#define TURBO_MEDIA_RTSP_MAX_RUNTIME_CHANNELS 8

typedef struct runtime_command runtime_command_t;

struct turbo_media_server_runtime_s {
    turbo_media_server_config_t config;
    turbo_media_registry_t *registry;
    sync_thread_t owner;
    sync_mutex_t command_mutex;
    sync_cond_t command_changed;
    runtime_command_t **commands;
    size_t command_head;
    size_t command_count;
    int stopping;
    sync_mutex_t stats_mutex;
    turbo_media_server_stats_t stats;
};

struct turbo_media_protocol_session_s {
    turbo_media_server_runtime_t *runtime;
    turbo_media_protocol_t protocol;
    turbo_media_protocol_role_t role;
    turbo_media_source_key_t key;
    uint32_t generation;
    uint64_t subscription_id;
    turbo_media_delivery_endpoint_t delivery;
};

typedef enum {
    RUNTIME_DESCRIBE,
    RUNTIME_COPY_EXTRADATA,
    RUNTIME_OPEN,
    RUNTIME_OPEN_RTMP_PLAYER,
    RUNTIME_PUBLISH,
    RUNTIME_PUBLISH_RTP,
    RUNTIME_SENDER_REPORT,
    RUNTIME_CLOSE
} runtime_command_kind_t;

struct runtime_command {
    runtime_command_kind_t kind;
    int done;
    int result;
    union {
        struct {
            const turbo_media_source_key_t *key;
            turbo_media_track_metadata_t *tracks;
            size_t capacity;
            turbo_media_source_description_t *description;
        } describe;
        struct {
            const turbo_media_source_key_t *key;
            uint32_t generation;
            int track_id;
            uint8_t *buffer;
            size_t capacity;
            size_t *written;
        } extradata;
        struct {
            const turbo_media_protocol_session_config_t *config;
            turbo_media_protocol_session_t **session;
        } open;
        struct {
            turbo_media_protocol_session_t *session;
            const turbo_media_frame_t *frame;
        } publish;
        struct {
            turbo_media_protocol_session_t *session;
            int track_id;
            uint32_t ssrc;
            uint64_t ntp_timestamp;
            uint32_t rtp_timestamp;
        } sender_report;
        turbo_media_protocol_session_t *close;
    } args;
};

static int runtime_execute(turbo_media_server_runtime_t *runtime,
                           runtime_command_t *command);

static void runtime_owner_main(void *arg) {
    turbo_media_server_runtime_t *runtime = arg;
    sync_mutex_lock(&runtime->command_mutex);
    for (;;) {
        while (!runtime->command_count && !runtime->stopping)
            sync_cond_wait(&runtime->command_changed, &runtime->command_mutex);
        if (!runtime->command_count) break;
        runtime_command_t *command = runtime->commands[runtime->command_head];
        runtime->command_head = (runtime->command_head + 1) % runtime->config.command_capacity;
        --runtime->command_count;
        sync_cond_broadcast(&runtime->command_changed);
        sync_mutex_unlock(&runtime->command_mutex);

        /* Only this owner touches registry/source state. No queue mutex is
         * held while an enqueue endpoint admits a frame. */
        int result = runtime_execute(runtime, command);

        sync_mutex_lock(&runtime->command_mutex);
        command->result = result;
        command->done = 1;
        sync_cond_broadcast(&runtime->command_changed);
    }
    sync_mutex_unlock(&runtime->command_mutex);
    turbo_media_registry_destroy(runtime->registry);
}

/* A stack command is borrowed until settlement. Data publication may reject
 * a full queue; control operations wait for capacity (especially close).
 * Runtime lifetime requires callers to join before destroy. */
static int runtime_submit(turbo_media_server_runtime_t *runtime,
                          runtime_command_t *command) {
    sync_mutex_lock(&runtime->command_mutex);
    while (runtime->command_count == runtime->config.command_capacity) {
        if (command->kind == RUNTIME_PUBLISH) {
            sync_mutex_unlock(&runtime->command_mutex);
            return TURBO_MEDIA_ERR_FULL;
        }
        sync_cond_wait(&runtime->command_changed, &runtime->command_mutex);
    }
    const size_t tail = (runtime->command_head + runtime->command_count) %
                        runtime->config.command_capacity;
    runtime->commands[tail] = command;
    ++runtime->command_count;
    sync_cond_broadcast(&runtime->command_changed);
    while (!command->done)
        sync_cond_wait(&runtime->command_changed, &runtime->command_mutex);
    const int result = command->result;
    sync_mutex_unlock(&runtime->command_mutex);
    return result;
}

turbo_media_server_runtime_t *turbo_media_server_runtime_create(
    const turbo_media_server_config_t *config) {
    if (!config || !config->max_sources || !config->command_capacity ||
        !config->max_frame_bytes || !config->source_config.max_tracks ||
        !config->source_config.max_subscribers || !config->source_config.gop_capacity ||
        config->command_capacity > SIZE_MAX / sizeof(runtime_command_t *))
        return NULL;

    turbo_media_server_runtime_t *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) return NULL;
    runtime->config = *config;
    runtime->commands = calloc(config->command_capacity, sizeof(*runtime->commands));
    if (!runtime->commands) goto fail;
    runtime->registry = turbo_media_registry_create(config->max_sources);
    if (!runtime->registry) goto fail;
    sync_mutex_init(&runtime->stats_mutex);
    sync_mutex_init(&runtime->command_mutex);
    sync_cond_init(&runtime->command_changed);
    if (!runtime->stats_mutex || !runtime->command_mutex || !runtime->command_changed)
        goto fail;
    if (sync_thread_create(&runtime->owner, runtime_owner_main, runtime) != 0)
        goto fail;
    return runtime;

fail:
    sync_cond_destroy(&runtime->command_changed);
    sync_mutex_destroy(&runtime->command_mutex);
    sync_mutex_destroy(&runtime->stats_mutex);
    turbo_media_registry_destroy(runtime->registry);
    free(runtime->commands);
    free(runtime);
    return NULL;
}

void turbo_media_server_runtime_destroy(turbo_media_server_runtime_t *runtime) {
    if (!runtime) return;
    sync_mutex_lock(&runtime->command_mutex);
    runtime->stopping = 1;
    sync_cond_broadcast(&runtime->command_changed);
    sync_mutex_unlock(&runtime->command_mutex);
    if (sync_thread_join(&runtime->owner) != 0) abort();
    sync_thread_destroy(&runtime->owner);
    sync_cond_destroy(&runtime->command_changed);
    sync_mutex_destroy(&runtime->command_mutex);
    sync_mutex_destroy(&runtime->stats_mutex);
    free(runtime->commands);
    free(runtime);
}

void *turbo_media_server_runtime_user_data(const turbo_media_server_runtime_t *runtime) {
    return runtime->config.user_data;
}

static int runtime_describe_on_owner(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_source_key_t *key,
    turbo_media_track_metadata_t *tracks,
    size_t capacity,
    turbo_media_source_description_t *description) {
    if (!runtime || !turbo_media_key_valid(key) || !tracks || !description)
        return TURBO_MEDIA_ERR_INVALID;
    turbo_media_source_t *source = turbo_media_registry_find(runtime->registry, key);
    if (!source) return TURBO_MEDIA_ERR_NOT_FOUND;

    const size_t count = turbo_media_source_track_count(source);
    if (count > capacity) return TURBO_MEDIA_ERR_FULL;
    for (size_t i = 0; i < count; ++i) {
        turbo_media_track_info_t info;
        int rc = turbo_media_source_get_track_at(source, i, &info);
        if (rc != TURBO_MEDIA_OK) return rc;
        tracks[i] = (turbo_media_track_metadata_t){
            .track_id = info.track_id, .type = info.type,
            .payload_type = info.payload_type, .clock_rate = info.clock_rate,
            .width = info.width, .height = info.height, .framerate = info.framerate,
            .sample_rate = info.sample_rate, .channels = info.channels,
            .extradata_size = info.extradata_size
        };
        memcpy(tracks[i].codec_name, info.codec_name, sizeof(info.codec_name));
    }
    *description = (turbo_media_source_description_t){
        .generation = turbo_media_source_generation(source),
        .track_count = count
    };
    return TURBO_MEDIA_OK;
}

static int runtime_copy_extradata_on_owner(
    turbo_media_server_runtime_t *runtime, const turbo_media_source_key_t *key,
    uint32_t generation, int track_id, uint8_t *buffer, size_t capacity,
    size_t *written) {
    if (!runtime || !turbo_media_key_valid(key) || !generation || !written ||
        (!buffer && capacity))
        return TURBO_MEDIA_ERR_INVALID;
    turbo_media_source_t *source = turbo_media_registry_find(runtime->registry, key);
    if (!source || turbo_media_source_generation(source) != generation)
        return TURBO_MEDIA_ERR_NOT_FOUND;
    turbo_media_track_info_t info;
    int rc = turbo_media_source_get_track(source, track_id, &info);
    if (rc != TURBO_MEDIA_OK) return rc;
    if (info.extradata_size > capacity) return TURBO_MEDIA_ERR_FULL;
    if (info.extradata_size) memcpy(buffer, info.extradata, info.extradata_size);
    *written = info.extradata_size;
    return TURBO_MEDIA_OK;
}

int turbo_media_server_runtime_get_stats(const turbo_media_server_runtime_t *runtime,
                                         turbo_media_server_stats_t *stats) {
    if (!runtime || !stats) return TURBO_MEDIA_ERR_INVALID;
    sync_mutex_t lock = runtime->stats_mutex;
    sync_mutex_lock(&lock);
    *stats = runtime->stats;
    sync_mutex_unlock(&lock);
    return TURBO_MEDIA_OK;
}

/* Resolve by key and generation, never by a stored live source pointer. */
static turbo_media_source_t *session_source(const turbo_media_protocol_session_t *session) {
    turbo_media_source_t *source =
        turbo_media_registry_find(session->runtime->registry, &session->key);
    return source && turbo_media_source_generation(source) == session->generation
        ? source : NULL;
}

static int open_publisher(turbo_media_protocol_session_t *session,
                          const turbo_media_protocol_session_config_t *config) {
    turbo_media_server_runtime_t *runtime = session->runtime;
    if (config->source_generation != 0 || !config->tracks || !config->track_count ||
        config->delivery.enqueue || config->delivery.terminal ||
        config->delivery.context || config->replay_cached)
        return TURBO_MEDIA_ERR_INVALID;
    if (config->track_count > runtime->config.source_config.max_tracks)
        return TURBO_MEDIA_ERR_FULL;
    if (turbo_media_registry_find(runtime->registry, &config->key))
        return TURBO_MEDIA_ERR_EXISTS;

    /* Register the complete track set before making the source visible. */
    turbo_media_source_t *source =
        turbo_media_source_create(&config->key, &runtime->config.source_config);
    if (!source) return TURBO_MEDIA_ERR_NOMEM;
    for (size_t i = 0; i < config->track_count; ++i) {
        int rc;
        if (config->tracks[i].track_id < 0) rc = TURBO_MEDIA_ERR_INVALID;
        else if (config->tracks[i].extradata_size > runtime->config.max_frame_bytes)
            rc = TURBO_MEDIA_ERR_FULL;
        else rc = turbo_media_source_add_track(source, &config->tracks[i], NULL);
        if (rc != TURBO_MEDIA_OK) {
            turbo_media_source_destroy(source);
            return rc;
        }
    }
    int rc = turbo_media_registry_insert(runtime->registry, source);
    if (rc != TURBO_MEDIA_OK) {
        turbo_media_source_destroy(source);
        return rc;
    }
    session->generation = turbo_media_source_generation(source);
    sync_mutex_lock(&runtime->stats_mutex);
    runtime->stats.source_count++;
    runtime->stats.tracks_registered += config->track_count;
    sync_mutex_unlock(&runtime->stats_mutex);
    return TURBO_MEDIA_OK;
}

static int runtime_enqueue_player(const turbo_media_frame_t *frame, void *context) {
    turbo_media_protocol_session_t *session = context;
    return session->delivery.enqueue(frame, session->delivery.context);
}

static void runtime_player_terminal(int status, void *context) {
    turbo_media_protocol_session_t *session = context;
    session->subscription_id = 0; /* Source has already removed it. */
    sync_mutex_lock(&session->runtime->stats_mutex);
    ++session->runtime->stats.subscriptions_removed;
    if (status == TURBO_MEDIA_OK)
        ++session->runtime->stats.subscriptions_ended;
    else
        ++session->runtime->stats.subscriptions_failed;
    sync_mutex_unlock(&session->runtime->stats_mutex);
    session->delivery.terminal(status, session->delivery.context);
}

static int open_player(turbo_media_protocol_session_t *session,
                       const turbo_media_protocol_session_config_t *config) {
    if (!config->source_generation || !config->delivery.enqueue ||
        !config->delivery.terminal || config->tracks || config->track_count)
        return TURBO_MEDIA_ERR_INVALID;
    session->generation = config->source_generation;
    turbo_media_source_t *source = session_source(session);
    if (!source) return TURBO_MEDIA_ERR_NOT_FOUND;
    session->delivery = config->delivery;
    const turbo_media_delivery_endpoint_t endpoint = {
        .enqueue = runtime_enqueue_player, .terminal = runtime_player_terminal,
        .context = session
    };
    int rc = turbo_media_source_subscribe(source, &endpoint,
                config->replay_cached, &session->subscription_id);
    if (rc != TURBO_MEDIA_OK) return rc;
    sync_mutex_lock(&session->runtime->stats_mutex);
    session->runtime->stats.subscriptions_created++;
    sync_mutex_unlock(&session->runtime->stats_mutex);
    return TURBO_MEDIA_OK;
}

static int runtime_open_on_owner(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_protocol_session_config_t *config,
    turbo_media_protocol_session_t **session) {
    if (!session) return TURBO_MEDIA_ERR_INVALID;
    *session = NULL;
    if (!runtime || !config || !turbo_media_key_valid(&config->key) ||
        config->protocol < TURBO_MEDIA_PROTOCOL_RTMP ||
        config->protocol > TURBO_MEDIA_PROTOCOL_PIPELINE ||
        (config->role != TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER &&
         config->role != TURBO_MEDIA_PROTOCOL_ROLE_PLAYER))
        return TURBO_MEDIA_ERR_INVALID;

    turbo_media_protocol_session_t *opened = calloc(1, sizeof(*opened));
    if (!opened) return TURBO_MEDIA_ERR_NOMEM;
    opened->runtime = runtime;
    opened->protocol = config->protocol;
    opened->role = config->role;
    opened->key = config->key;
    int rc = config->role == TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER
        ? open_publisher(opened, config) : open_player(opened, config);
    if (rc != TURBO_MEDIA_OK) {
        free(opened);
        return rc;
    }
    *session = opened;
    return TURBO_MEDIA_OK;
}

static void runtime_close_on_owner(turbo_media_protocol_session_t *session) {
    turbo_media_server_runtime_t *runtime = session->runtime;
    turbo_media_source_t *source = session_source(session);
    if (source) {
        if (session->role == TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER) {
            /* Removal invokes each remaining player's terminal callback.
             * That callback is the only accounting path for retirement. */
            if (turbo_media_registry_remove(runtime->registry, &session->key) != TURBO_MEDIA_OK)
                abort();
            sync_mutex_lock(&runtime->stats_mutex);
            runtime->stats.source_count--;
            runtime->stats.sources_removed++;
            sync_mutex_unlock(&runtime->stats_mutex);
        } else if (session->subscription_id) {
            turbo_media_source_unsubscribe(source, session->subscription_id);
            sync_mutex_lock(&runtime->stats_mutex);
            runtime->stats.subscriptions_removed++;
            sync_mutex_unlock(&runtime->stats_mutex);
        }
    }
    /* A player of a removed generation has already had its subscription
     * settled by publisher close. It cannot unsubscribe a replacement. */
    free(session);
}

static int media_rtp_codec_equal(const char *lhs, const char *rhs) {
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

static int media_rtp_h264_keyframe(const uint8_t *payload, size_t payload_len) {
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

static int media_rtp_h265_keyframe(const uint8_t *payload, size_t payload_len) {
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

static int media_rtp_vp8_keyframe(const uint8_t *payload, size_t payload_len) {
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

static int media_rtp_is_keyframe(const char *codec_name, const rtp_packet_t *packet) {
    const uint8_t *payload = packet->payload;
    const size_t payload_len = packet->payload_len;
    if (media_rtp_codec_equal(codec_name, "h264"))
        return media_rtp_h264_keyframe(payload, payload_len);
    if (media_rtp_codec_equal(codec_name, "h265") ||
        media_rtp_codec_equal(codec_name, "hevc"))
        return media_rtp_h265_keyframe(payload, payload_len);
    if (media_rtp_codec_equal(codec_name, "vp8"))
        return media_rtp_vp8_keyframe(payload, payload_len);
    if (media_rtp_codec_equal(codec_name, "vp9"))
        return payload_len > 0 && (payload[0] & 0x48) == 0x08;
    return 0;
}

static int runtime_publish_on_owner(
    turbo_media_protocol_session_t *session,
    const turbo_media_frame_t *frame, int rtp) {
    if (!session || !frame) return TURBO_MEDIA_ERR_INVALID;
    if (session->role != TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER)
        return TURBO_MEDIA_ERR_STATE;
    if (frame->size > session->runtime->config.max_frame_bytes)
        return TURBO_MEDIA_ERR_FULL;
    turbo_media_source_t *source = session_source(session);
    if (!source) return TURBO_MEDIA_ERR_NOT_FOUND;
    turbo_media_frame_t normalized;
    if (rtp) {
        turbo_media_track_info_t track;
        rtp_packet_t packet;
        if (rtp_packet_parse(&packet, frame->data, frame->size) != 0)
            return TURBO_MEDIA_ERR_INVALID;
        uint64_t sender_ntp;
        int has_sender_ntp;
        const int status = turbo_media_source_rtp_metadata(source, frame->track_id,
            packet.header.payload_type, packet.header.ssrc, packet.header.timestamp,
            &track, &sender_ntp, &has_sender_ntp);
        if (status != TURBO_MEDIA_OK) return status;
        normalized = (turbo_media_frame_t){
            .sender_ntp = sender_ntp, .has_sender_ntp = has_sender_ntp,
            .track_id = frame->track_id, .data = frame->data, .size = frame->size,
            .pts = packet.header.timestamp, .dts = packet.header.timestamp,
            .is_keyframe = track.type == TURBO_MEDIA_TRACK_VIDEO &&
                packet.header.payload_type == track.payload_type &&
                media_rtp_is_keyframe(track.codec_name, &packet)
        };
        frame = &normalized;
    }
    int rc = turbo_media_source_publish(source, frame);
    if (rc != TURBO_MEDIA_OK) return rc;
    sync_mutex_lock(&session->runtime->stats_mutex);
    session->runtime->stats.frames_published++;
    sync_mutex_unlock(&session->runtime->stats_mutex);
    return TURBO_MEDIA_OK;
}

static int runtime_execute(turbo_media_server_runtime_t *runtime,
                           runtime_command_t *command) {
    switch (command->kind) {
    case RUNTIME_DESCRIBE:
        return runtime_describe_on_owner(runtime, command->args.describe.key,
            command->args.describe.tracks, command->args.describe.capacity,
            command->args.describe.description);
    case RUNTIME_COPY_EXTRADATA:
        return runtime_copy_extradata_on_owner(runtime, command->args.extradata.key,
            command->args.extradata.generation, command->args.extradata.track_id,
            command->args.extradata.buffer, command->args.extradata.capacity,
            command->args.extradata.written);
    case RUNTIME_OPEN:
        return runtime_open_on_owner(runtime, command->args.open.config,
                                     command->args.open.session);
    case RUNTIME_OPEN_RTMP_PLAYER: {
        turbo_media_protocol_session_config_t config = *command->args.open.config;
        *command->args.open.session = NULL;
        turbo_media_source_t *source = turbo_media_registry_find(runtime->registry, &config.key);
        if (!source) return TURBO_MEDIA_ERR_NOT_FOUND;
        config.source_generation = turbo_media_source_generation(source);
        return runtime_open_on_owner(runtime, &config, command->args.open.session);
    }
    case RUNTIME_PUBLISH:
    case RUNTIME_PUBLISH_RTP:
        return runtime_publish_on_owner(command->args.publish.session,
                                        command->args.publish.frame,
                                        command->kind == RUNTIME_PUBLISH_RTP);
    case RUNTIME_SENDER_REPORT: {
        turbo_media_protocol_session_t *session = command->args.sender_report.session;
        if (session->role != TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER)
            return TURBO_MEDIA_ERR_STATE;
        turbo_media_source_t *source = session_source(session);
        if (!source) return TURBO_MEDIA_ERR_NOT_FOUND;
        return turbo_media_source_record_sender_report(source,
            command->args.sender_report.track_id, command->args.sender_report.ssrc,
            command->args.sender_report.ntp_timestamp, command->args.sender_report.rtp_timestamp);
    }
    case RUNTIME_CLOSE:
        runtime_close_on_owner(command->args.close);
        return TURBO_MEDIA_OK;
    }
    abort();
}

int turbo_media_server_runtime_describe_source(
    turbo_media_server_runtime_t *runtime, const turbo_media_source_key_t *key,
    turbo_media_track_metadata_t *tracks, size_t capacity,
    turbo_media_source_description_t *description) {
    if (!runtime) return TURBO_MEDIA_ERR_INVALID;
    runtime_command_t command = {
        .kind = RUNTIME_DESCRIBE,
        .args.describe = {key, tracks, capacity, description}
    };
    return runtime_submit(runtime, &command);
}

int turbo_media_server_runtime_copy_track_extradata(
    turbo_media_server_runtime_t *runtime, const turbo_media_source_key_t *key,
    uint32_t generation, int track_id, uint8_t *buffer, size_t capacity,
    size_t *written) {
    if (!runtime) return TURBO_MEDIA_ERR_INVALID;
    runtime_command_t command = {
        .kind = RUNTIME_COPY_EXTRADATA,
        .args.extradata = {key, generation, track_id, buffer, capacity, written}
    };
    return runtime_submit(runtime, &command);
}

int turbo_media_server_protocol_session_open(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_protocol_session_config_t *config,
    turbo_media_protocol_session_t **session) {
    if (!runtime) return TURBO_MEDIA_ERR_INVALID;
    runtime_command_t command = {
        .kind = RUNTIME_OPEN,
        .args.open = {config, session}
    };
    return runtime_submit(runtime, &command);
}

int turbo_media_server_protocol_session_publish(
    turbo_media_protocol_session_t *session, const turbo_media_frame_t *frame) {
    if (!session) return TURBO_MEDIA_ERR_INVALID;
    runtime_command_t command = {
        .kind = RUNTIME_PUBLISH,
        .args.publish = {session, frame}
    };
    return runtime_submit(session->runtime, &command);
}

int turbo_media_server_protocol_session_publish_rtp(
    turbo_media_protocol_session_t *session,
    int track_id, const uint8_t *packet, size_t packet_len) {
    if (!session) return TURBO_MEDIA_ERR_INVALID;
    const turbo_media_frame_t frame = {.track_id = track_id, .data = packet, .size = packet_len};
    runtime_command_t command = {
        .kind = RUNTIME_PUBLISH_RTP,
        .args.publish = {session, &frame}
    };
    return runtime_submit(session->runtime, &command);
}

int turbo_media_server_protocol_session_sender_report(
    turbo_media_protocol_session_t *session, int track_id, uint32_t ssrc,
    uint64_t ntp_timestamp, uint32_t rtp_timestamp) {
    if (!session) return TURBO_MEDIA_ERR_INVALID;
    runtime_command_t command = {
        .kind = RUNTIME_SENDER_REPORT,
        .args.sender_report = {session, track_id, ssrc, ntp_timestamp, rtp_timestamp}
    };
    return runtime_submit(session->runtime, &command);
}

void turbo_media_server_protocol_session_close(turbo_media_protocol_session_t *session) {
    turbo_media_server_runtime_t *runtime = session->runtime;
    runtime_command_t command = {.kind = RUNTIME_CLOSE, .args.close = session};
    (void)runtime_submit(runtime, &command);
}

turbo_media_protocol_t turbo_media_server_protocol_session_protocol(
    const turbo_media_protocol_session_t *session) {
    return session->protocol;
}

turbo_media_protocol_role_t turbo_media_server_protocol_session_role(
    const turbo_media_protocol_session_t *session) {
    return session->role;
}

static const char *turbo_media_nonempty_or_default(const char *value,
                                                   const char *default_value) {
    return value && value[0] != '\0' ? value : default_value;
}

static void turbo_media_server_default_rtmp_tracks(turbo_media_track_info_t tracks[2]) {
    memset(tracks, 0, sizeof(turbo_media_track_info_t) * 2);

    tracks[0].track_id = TURBO_MEDIA_RTMP_VIDEO_TRACK_ID;
    tracks[0].type = TURBO_MEDIA_TRACK_VIDEO;
    tracks[0].payload_type = 0;
    tracks[0].clock_rate = 1000;
    strcpy(tracks[0].codec_name, "flv-video");

    tracks[1].track_id = TURBO_MEDIA_RTMP_AUDIO_TRACK_ID;
    tracks[1].type = TURBO_MEDIA_TRACK_AUDIO;
    tracks[1].payload_type = 0;
    tracks[1].clock_rate = 1000;
    strcpy(tracks[1].codec_name, "flv-audio");
}

static int turbo_media_server_open_session_with_key(
    turbo_media_server_runtime_t *runtime,
    turbo_media_protocol_t protocol,
    turbo_media_protocol_role_t role,
    const turbo_media_source_key_t *key,
    const turbo_media_track_info_t *tracks,
    size_t track_count,
    const turbo_media_delivery_endpoint_t *endpoint,
    int replay_cached,
    uint32_t source_generation,
    turbo_media_protocol_session_t **session) {
    turbo_media_protocol_session_config_t config;

    if (!key) return TURBO_MEDIA_ERR_INVALID;

    memset(&config, 0, sizeof(config));
    config.protocol = protocol;
    config.role = role;
    config.key = *key;
    config.tracks = tracks;
    config.track_count = track_count;
    if (endpoint) config.delivery = *endpoint;
    config.replay_cached = replay_cached;
    config.source_generation = source_generation;
    return turbo_media_server_protocol_session_open(runtime, &config, session);
}

int turbo_media_server_rtmp_source_key(const char *vhost,
                                       const char *app,
                                       const char *stream,
                                       turbo_media_source_key_t *key) {
    return turbo_media_source_key_init(
        key,
        turbo_media_nonempty_or_default(vhost, TURBO_MEDIA_SERVER_DEFAULT_VHOST),
        turbo_media_nonempty_or_default(app, TURBO_MEDIA_SERVER_DEFAULT_APP),
        stream);
}

int turbo_media_server_rtmp_open_publish(turbo_media_server_runtime_t *runtime,
                                         const char *vhost,
                                         const char *app,
                                         const char *stream,
                                         turbo_media_protocol_session_t **session) {
    turbo_media_source_key_t key;
    turbo_media_track_info_t tracks[2];
    int rc;

    rc = turbo_media_server_rtmp_source_key(vhost, app, stream, &key);
    if (rc != TURBO_MEDIA_OK) return rc;

    turbo_media_server_default_rtmp_tracks(tracks);
    return turbo_media_server_open_session_with_key(runtime,
                                                    TURBO_MEDIA_PROTOCOL_RTMP,
                                                    TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
                                                    &key,
                                                    tracks,
                                                    2,
                                                    NULL,
                                                    0,
                                                    0,
                                                    session);
}

int turbo_media_server_rtmp_open_play(turbo_media_server_runtime_t *runtime,
                                      const char *vhost,
                                      const char *app,
                                      const char *stream,
                                      const turbo_media_delivery_endpoint_t *endpoint,
                                      int replay_cached,
                                      turbo_media_protocol_session_t **session) {
    turbo_media_source_key_t key;
    int rc;

    rc = turbo_media_server_rtmp_source_key(vhost, app, stream, &key);
    if (rc != TURBO_MEDIA_OK) return rc;
    if (!runtime || !session || !endpoint) return TURBO_MEDIA_ERR_INVALID;
    const turbo_media_protocol_session_config_t config = {
        .protocol = TURBO_MEDIA_PROTOCOL_RTMP,
        .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER, .key = key,
        .delivery = *endpoint,
        .replay_cached = replay_cached
    };
    runtime_command_t command = {
        .kind = RUNTIME_OPEN_RTMP_PLAYER, .args.open = {&config, session}
    };
    return runtime_submit(runtime, &command);
}

int turbo_media_server_rtmp_publish_video(turbo_media_protocol_session_t *session,
                                          const void *flv_video_tag,
                                          size_t bytes,
                                          uint32_t timestamp_ms) {
    turbo_media_frame_t frame;
    const uint8_t *tag = (const uint8_t *)flv_video_tag;

    if (!tag && bytes > 0) return TURBO_MEDIA_ERR_INVALID;

    memset(&frame, 0, sizeof(frame));
    frame.track_id = TURBO_MEDIA_RTMP_VIDEO_TRACK_ID;
    frame.data = tag;
    frame.size = bytes;
    frame.pts = timestamp_ms;
    frame.dts = timestamp_ms;
    frame.is_keyframe = bytes > 0 && ((tag[0] >> 4) == 1);
    return turbo_media_server_protocol_session_publish(session, &frame);
}

int turbo_media_server_rtmp_publish_audio(turbo_media_protocol_session_t *session,
                                          const void *flv_audio_tag,
                                          size_t bytes,
                                          uint32_t timestamp_ms) {
    turbo_media_frame_t frame;

    if (!flv_audio_tag && bytes > 0) return TURBO_MEDIA_ERR_INVALID;

    memset(&frame, 0, sizeof(frame));
    frame.track_id = TURBO_MEDIA_RTMP_AUDIO_TRACK_ID;
    frame.data = (const uint8_t *)flv_audio_tag;
    frame.size = bytes;
    frame.pts = timestamp_ms;
    frame.dts = timestamp_ms;
    return turbo_media_server_protocol_session_publish(session, &frame);
}

int turbo_media_server_rtsp_source_key(const char *vhost,
                                       const char *uri,
                                       turbo_media_source_key_t *key) {
    const char *path;
    const char *app_start;
    const char *app_end;
    const char *stream_start;
    char app[TURBO_MEDIA_MAX_APP_LEN];
    char stream[TURBO_MEDIA_MAX_STREAM_LEN];
    size_t app_len;
    size_t stream_len;

    if (!uri || !key) return TURBO_MEDIA_ERR_INVALID;

    path = strstr(uri, "://");
    if (path) {
        path = strchr(path + 3, '/');
    } else {
        path = uri;
    }
    if (!path) return TURBO_MEDIA_ERR_INVALID;

    while (*path == '/') path++;
    if (*path == '\0') return TURBO_MEDIA_ERR_INVALID;

    app_start = path;
    app_end = strchr(app_start, '/');
    if (!app_end) {
        return turbo_media_source_key_init(
            key,
            turbo_media_nonempty_or_default(vhost, TURBO_MEDIA_SERVER_DEFAULT_VHOST),
            TURBO_MEDIA_SERVER_DEFAULT_APP,
            app_start);
    }

    stream_start = app_end + 1;
    if (*stream_start == '\0') return TURBO_MEDIA_ERR_INVALID;

    app_len = (size_t)(app_end - app_start);
    stream_len = strlen(stream_start);
    if (app_len == 0 || app_len >= sizeof(app) ||
        stream_len == 0 || stream_len >= sizeof(stream)) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    memcpy(app, app_start, app_len);
    app[app_len] = '\0';
    memcpy(stream, stream_start, stream_len + 1);
    return turbo_media_source_key_init(
        key,
        turbo_media_nonempty_or_default(vhost, TURBO_MEDIA_SERVER_DEFAULT_VHOST),
        app,
        stream);
}

int turbo_media_server_rtsp_open_record_tracks(
    turbo_media_server_runtime_t *runtime,
    const char *vhost,
    const char *uri,
    const turbo_media_track_info_t *tracks,
    size_t track_count,
    turbo_media_protocol_session_t **session) {
    turbo_media_source_key_t key;
    int rc;

    if (!tracks || track_count == 0 ||
        track_count > TURBO_MEDIA_RTSP_MAX_RUNTIME_CHANNELS) {
        return TURBO_MEDIA_ERR_INVALID;
    }

    rc = turbo_media_server_rtsp_source_key(vhost, uri, &key);
    if (rc != TURBO_MEDIA_OK) return rc;

    return turbo_media_server_open_session_with_key(runtime,
                                                    TURBO_MEDIA_PROTOCOL_RTSP,
                                                    TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
                                                    &key,
                                                    tracks,
                                                    track_count,
                                                    NULL,
                                                    0,
                                                    0,
                                                    session);
}

int turbo_media_server_rtsp_open_play(turbo_media_server_runtime_t *runtime,
                                      const char *vhost,
                                      const char *uri,
                                      uint32_t source_generation,
                                      const turbo_media_delivery_endpoint_t *endpoint,
                                      int replay_cached,
                                      turbo_media_protocol_session_t **session) {
    turbo_media_source_key_t key;
    int rc;

    rc = turbo_media_server_rtsp_source_key(vhost, uri, &key);
    if (rc != TURBO_MEDIA_OK) return rc;

    return turbo_media_server_open_session_with_key(runtime,
                                                    TURBO_MEDIA_PROTOCOL_RTSP,
                                                    TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
                                                    &key,
                                                    NULL,
                                                    0,
                                                    endpoint,
                                                    replay_cached,
                                                    source_generation,
                                                    session);
}
