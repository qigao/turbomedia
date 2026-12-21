#include "preview_runtime.h"
#include "rtp-payload.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { PREVIEW_TRACK_ID = 1, H264_PAYLOAD_TYPE = 96, H264_CLOCK_RATE = 90000 };

struct gb28181_preview_runtime_player {
    turbo_media_protocol_session_t* subscription;
    gb28181_preview_frame_t frame;
    size_t capacity;
    int track_id;
    _Atomic int ready;
    _Atomic int terminal;
    uint8_t storage[];
};

struct gb28181_preview_runtime_rtp_publisher {
    turbo_media_protocol_session_t* session;
    void* packetizer;
    int publish_error;
    uint8_t packet[GB28181_PREVIEW_MAX_RTP_BYTES];
};

int gb28181_preview_runtime_open_publisher(turbo_media_server_runtime_t* runtime,
                                           const turbo_media_source_key_t* key,
                                           turbo_media_protocol_session_t** publisher)
{
    if (!runtime || !key || !publisher) return TURBO_MEDIA_ERR_INVALID;
    const turbo_media_track_info_t track = {
        .track_id = PREVIEW_TRACK_ID, .type = TURBO_MEDIA_TRACK_VIDEO,
        .codec_name = "h264", .payload_type = H264_PAYLOAD_TYPE, .clock_rate = H264_CLOCK_RATE
    };
    const turbo_media_protocol_session_config_t config = {
        .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
        .key = *key, .tracks = &track, .track_count = 1
    };
    return turbo_media_server_protocol_session_open(runtime, &config, publisher);
}

int gb28181_preview_runtime_publish(void* publisher, const gb28181_preview_frame_t* frame)
{
    if (!publisher || !frame || !frame->annexb || !frame->bytes ||
        frame->pts > INT64_MAX || frame->dts > INT64_MAX) return TURBO_MEDIA_ERR_INVALID;
    const turbo_media_frame_t access_unit = {
        .track_id = PREVIEW_TRACK_ID, .data = frame->annexb, .size = frame->bytes,
        .pts = (int64_t)frame->pts, .dts = (int64_t)frame->dts, .is_keyframe = frame->keyframe
    };
    return turbo_media_server_protocol_session_publish(publisher, &access_unit);
}

static void* allocate_rtp_packet(void* context, int bytes)
{
    gb28181_preview_runtime_rtp_publisher_t* publisher = context;
    return bytes > 0 && (size_t)bytes <= sizeof(publisher->packet) ? publisher->packet : NULL;
}

static void release_rtp_packet(void* context, void* packet)
{
    (void)context;
    (void)packet;
}

static int publish_rtp_packet(void* context, const void* packet, int bytes,
    uint32_t timestamp, int flags)
{
    gb28181_preview_runtime_rtp_publisher_t* publisher = context;
    (void)timestamp;
    (void)flags;
    if (!packet || bytes <= 0) {
        publisher->publish_error = TURBO_MEDIA_ERR_INVALID;
        return TURBO_MEDIA_ERR_INVALID;
    }
    int result = turbo_media_server_protocol_session_publish_rtp(
        publisher->session, PREVIEW_TRACK_ID, packet, (size_t)bytes);
    if (result) publisher->publish_error = result;
    return result;
}

int gb28181_preview_runtime_open_rtp_publisher(turbo_media_server_runtime_t* runtime,
    const turbo_media_source_key_t* key, uint32_t ssrc, uint16_t initial_sequence,
    gb28181_preview_runtime_rtp_publisher_t** out)
{
    if (!runtime || !key || !out || !ssrc ||
        rtp_packet_getsize() > GB28181_PREVIEW_MAX_RTP_BYTES)
        return TURBO_MEDIA_ERR_INVALID;
    *out = NULL;
    gb28181_preview_runtime_rtp_publisher_t* publisher = calloc(1, sizeof(*publisher));
    if (!publisher) return TURBO_MEDIA_ERR_NOMEM;
    struct rtp_payload_t callbacks = {
        .alloc = allocate_rtp_packet, .free = release_rtp_packet, .packet = publish_rtp_packet
    };
    publisher->packetizer = rtp_payload_encode_create(
        H264_PAYLOAD_TYPE, "H264", initial_sequence, ssrc, &callbacks, publisher);
    if (!publisher->packetizer) {
        free(publisher);
        return TURBO_MEDIA_ERR_NOMEM;
    }
    const int result = gb28181_preview_runtime_open_publisher(runtime, key, &publisher->session);
    if (result) {
        rtp_payload_encode_destroy(publisher->packetizer);
        free(publisher);
        return result;
    }
    *out = publisher;
    return TURBO_MEDIA_OK;
}

int gb28181_preview_runtime_publish_rtp(void* context, const gb28181_preview_frame_t* frame)
{
    gb28181_preview_runtime_rtp_publisher_t* publisher = context;
    if (!publisher || !frame || !frame->annexb || !frame->bytes ||
        frame->bytes > GB28181_PREVIEW_MAX_AU_BYTES)
        return TURBO_MEDIA_ERR_INVALID;
    publisher->publish_error = TURBO_MEDIA_OK;
    int result = rtp_payload_encode_input(publisher->packetizer, frame->annexb,
        (int)frame->bytes, (uint32_t)frame->pts);
    if (!result) return TURBO_MEDIA_OK;
    if (publisher->publish_error) return publisher->publish_error;
    return result == -ENOMEM ? TURBO_MEDIA_ERR_NOMEM : TURBO_MEDIA_ERR_INVALID;
}

void gb28181_preview_runtime_close_rtp_publisher(gb28181_preview_runtime_rtp_publisher_t* publisher)
{
    if (!publisher) return;
    turbo_media_server_protocol_session_close(publisher->session);
    rtp_payload_encode_destroy(publisher->packetizer);
    free(publisher);
}

static int enqueue(const turbo_media_frame_t* frame, void* context)
{
    gb28181_preview_runtime_player_t* player = context;
    if (frame->track_id != player->track_id) return TURBO_MEDIA_OK;
    if (!frame->data || !frame->size || frame->pts < 0 || frame->dts < 0) return TURBO_MEDIA_ERR_INVALID;
    if (frame->size > player->capacity || atomic_load_explicit(&player->ready, memory_order_acquire))
        return TURBO_MEDIA_ERR_FULL;
    memcpy(player->storage, frame->data, frame->size);
    player->frame = (gb28181_preview_frame_t){
        .annexb = player->storage, .bytes = frame->size, .pts = (uint64_t)frame->pts,
        .dts = (uint64_t)frame->dts, .keyframe = frame->is_keyframe
    };
    atomic_store_explicit(&player->ready, 1, memory_order_release);
    return TURBO_MEDIA_OK;
}

static void terminal(int result, void* context)
{
    gb28181_preview_runtime_player_t* player = context;
    atomic_store_explicit(&player->terminal,
        result == TURBO_MEDIA_OK ? TURBO_MEDIA_ERR_SOURCE_ENDED : result, memory_order_release);
}

int gb28181_preview_runtime_open_player(turbo_media_server_runtime_t* runtime,
                                        const turbo_media_source_key_t* key, int track_id,
                                        size_t max_au, gb28181_preview_runtime_player_t** out)
{
    if (!runtime || !key || !out || !max_au || max_au > GB28181_PREVIEW_MAX_AU_BYTES)
        return TURBO_MEDIA_ERR_INVALID;
    *out = NULL;
    turbo_media_track_metadata_t tracks[TURBO_MEDIA_DEFAULT_MAX_TRACKS];
    turbo_media_source_description_t description;
    int result = turbo_media_server_runtime_describe_source(runtime, key, tracks,
        TURBO_MEDIA_DEFAULT_MAX_TRACKS, &description);
    if (result) return result;
    const turbo_media_track_metadata_t* track = NULL;
    for (size_t i = 0; i < description.track_count; ++i) {
        if (tracks[i].track_id == track_id) {
            track = &tracks[i];
            break;
        }
    }
    if (!track) return TURBO_MEDIA_ERR_NOT_FOUND;
    if (track->type != TURBO_MEDIA_TRACK_VIDEO || track->clock_rate != H264_CLOCK_RATE ||
        !vstr_ieq(vstr_from_cstr(track->codec_name), vstr_from_cstr("h264")))
        return TURBO_MEDIA_ERR_INVALID;
    gb28181_preview_runtime_player_t* player = calloc(1, sizeof(*player) + max_au);
    if (!player) return TURBO_MEDIA_ERR_NOMEM;
    player->track_id = track_id;
    player->capacity = max_au;
    atomic_init(&player->ready, 0);
    atomic_init(&player->terminal, 0);
    const turbo_media_protocol_session_config_t config = {
        .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
        .key = *key, .source_generation = description.generation,
        .delivery = {.enqueue = enqueue, .terminal = terminal, .context = player}
    };
    result = turbo_media_server_protocol_session_open(runtime, &config, &player->subscription);
    if (result) {
        free(player);
        return result;
    }
    *out = player;
    return TURBO_MEDIA_OK;
}

static int map_udp_send_error(int result)
{
    if (result == 0 || result == -EAGAIN) return TURBO_MEDIA_OK;
    if (result == GB28181_PREVIEW_UDP_BACKPRESSURE) return result;
    if (result == -EINVAL) return TURBO_MEDIA_ERR_INVALID;
    if (result == -ENOMEM) return TURBO_MEDIA_ERR_NOMEM;
    if (result == -E2BIG) return GB28181_PREVIEW_RUNTIME_ERR_FRAME_TOO_LARGE;
    return GB28181_PREVIEW_RUNTIME_ERR_TRANSPORT;
}

int gb28181_preview_runtime_send(gb28181_preview_runtime_player_t* player,
                                 gb28181_preview_udp_t* leg)
{
    if (!player || !leg) return TURBO_MEDIA_ERR_INVALID;
    int status = atomic_load_explicit(&player->terminal, memory_order_acquire);
    if (status && status != TURBO_MEDIA_ERR_SOURCE_ENDED) return status;
    if (!atomic_load_explicit(&player->ready, memory_order_acquire))
        return status;
    int result = gb28181_preview_udp_send(leg, &player->frame);
    if (result == GB28181_PREVIEW_UDP_BACKPRESSURE) return result;
    atomic_store_explicit(&player->ready, 0, memory_order_release);
    /* The next IDR starts the live leg. Dependent frames from before that
     * point are consumed but have no sendable representation yet. */
    return map_udp_send_error(result);
}

void gb28181_preview_runtime_close_player(gb28181_preview_runtime_player_t* player)
{
    if (!player) return;
    turbo_media_server_protocol_session_close(player->subscription);
    free(player);
}
