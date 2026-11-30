#ifndef TURBO_MEDIA_SERVER_H
#define TURBO_MEDIA_SERVER_H

#include <stddef.h>
#include <stdint.h>
#include <turbo_export.h>
#include <turbo_media_source.h>

#ifdef TURBO_MEDIA_HAS_RTSP
#include <turbo_rtsp.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct turbo_media_server_runtime_s turbo_media_server_runtime_t;
typedef struct turbo_media_protocol_session_s turbo_media_protocol_session_t;

#ifdef TURBO_MEDIA_HAS_RTSP
typedef struct turbo_media_rtsp_server_adapter_s turbo_media_rtsp_server_adapter_t;
#endif

typedef enum {
    TURBO_MEDIA_PROTOCOL_UNKNOWN = 0,
    TURBO_MEDIA_PROTOCOL_RTMP = 1,
    TURBO_MEDIA_PROTOCOL_RTSP = 2,
    TURBO_MEDIA_PROTOCOL_HLS = 3,
    TURBO_MEDIA_PROTOCOL_HTTP_FLV = 4,
    TURBO_MEDIA_PROTOCOL_WEBRTC = 5,
    TURBO_MEDIA_PROTOCOL_PIPELINE = 6
} turbo_media_protocol_t;

typedef enum {
    TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER = 1,
    TURBO_MEDIA_PROTOCOL_ROLE_PLAYER = 2
} turbo_media_protocol_role_t;

typedef struct {
    size_t max_sources;
    size_t command_capacity; /* Pending commands; one additional active command. */
    size_t max_frame_bytes;  /* Per-frame and per-track private-data admission limit. */
    turbo_media_source_config_t source_config;
    void *user_data;
} turbo_media_server_config_t;

typedef struct {
    uint64_t source_count;
    uint64_t tracks_registered;
    uint64_t frames_published;
    uint64_t subscriptions_created;
    uint64_t subscriptions_removed;
    uint64_t subscriptions_failed;
    uint64_t subscriptions_ended;
    uint64_t sources_removed;
} turbo_media_server_stats_t;

typedef struct {
    turbo_media_protocol_t protocol;
    turbo_media_protocol_role_t role;
    turbo_media_source_key_t key;
    const turbo_media_track_info_t *tracks;
    size_t track_count;
    /* Player endpoint: admit/copy into a bounded protocol-local queue.
     * Called on the media owner. Must not perform network I/O, block on a
     * protocol owner, or call back into runtime commands. */
    turbo_media_delivery_endpoint_t delivery;
    int replay_cached;
    /* Publisher: zero; player: the exact generation being negotiated. */
    uint32_t source_generation;
} turbo_media_protocol_session_config_t;

/* Value-only negotiation metadata; no borrowed extradata/source pointers. */
typedef struct {
    int track_id;
    turbo_media_track_type_t type;
    char codec_name[TURBO_MEDIA_MAX_CODEC_NAME_LEN];
    int payload_type;
    int clock_rate;
    int width;
    int height;
    int framerate;
    int sample_rate;
    int channels;
    size_t extradata_size;
} turbo_media_track_metadata_t;

typedef struct {
    uint32_t generation;
    size_t track_count;
} turbo_media_source_description_t;

/* Starts the dedicated media owner. All capacities must be nonzero.
 * Calls may come from independent protocol owners; each individual session
 * has one caller owner. Close every session and join callers/observers before
 * destruction. Synchronous commands borrow caller memory until completion. */
TURBO_MEDIA_API turbo_media_server_runtime_t *turbo_media_server_runtime_create(
    const turbo_media_server_config_t *config);

TURBO_MEDIA_API void turbo_media_server_runtime_destroy(
    turbo_media_server_runtime_t *runtime);

TURBO_MEDIA_API void *turbo_media_server_runtime_user_data(
    const turbo_media_server_runtime_t *runtime);

/* Synchronous owner snapshot. Insufficient capacity returns ERR_FULL
 * without a partial description. */
TURBO_MEDIA_API int turbo_media_server_runtime_describe_source(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_source_key_t *key,
    turbo_media_track_metadata_t *tracks,
    size_t capacity,
    turbo_media_source_description_t *description);

/* Copy private track bytes for the described generation into caller storage.
 * No borrowed codec buffer leaves the runtime. */
TURBO_MEDIA_API int turbo_media_server_runtime_copy_track_extradata(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_source_key_t *key,
    uint32_t generation,
    int track_id,
    uint8_t *buffer,
    size_t capacity,
    size_t *written);

/* Copy one synchronized snapshot of the last completed owner updates.
 * This never traverses the live registry from an observer thread. */
TURBO_MEDIA_API int turbo_media_server_runtime_get_stats(
    const turbo_media_server_runtime_t *runtime,
    turbo_media_server_stats_t *stats);

/* Synchronous admission on the media owner. One publisher owns a complete
 * source; a player attaches to the exact described generation. The player
 * delivery endpoint and its context remain valid until close returns.
 * Both callbacks are required. Source end or live delivery rejection
 * retires the subscription and invokes its terminal callback exactly once,
 * without consuming the caller's handle. Source end is not delivery failure. */
TURBO_MEDIA_API int turbo_media_server_protocol_session_open(
    turbo_media_server_runtime_t *runtime,
    const turbo_media_protocol_session_config_t *config,
    turbo_media_protocol_session_t **session);

/* Consume one live session. Close waits for command capacity and all
 * earlier admitted commands. Publisher close removes its generation and
 * notifies admitted players before returning. Explicit player close is
 * silent; no further endpoint callback may use its context after return.
 * Closing an already retired player cannot affect a replacement generation. */
TURBO_MEDIA_API void turbo_media_server_protocol_session_close(
    turbo_media_protocol_session_t *session);

/* ERR_FULL means command or source admission failed. Success means source
 * admission, not delivery to every endpoint. A failed player receives its
 * original error and is retired independently. Frame/payload remain borrowed
 * until this call returns. */
TURBO_MEDIA_API int turbo_media_server_protocol_session_publish(
    turbo_media_protocol_session_t *session,
    const turbo_media_frame_t *frame);

/* Admit a complete RTP packet on the source owner. The negotiated track
 * clock_rate defines the units: pts/dts contain the unsigned 32-bit wire
 * timestamp widened to int64_t (not milliseconds, not a shared A/V clock).
 * Duration is unknown (zero). The packet is borrowed unchanged; codec
 * keyframe classification uses the parsed payload, excluding padding.
 * Optional sender_ntp comes from a matching SR anchor; no timestamp
 * unwrapping or UTC/NTP era inference is implied. */
TURBO_MEDIA_API int turbo_media_server_protocol_session_publish_rtp(
    turbo_media_protocol_session_t *session,
    int track_id, const uint8_t *packet, size_t packet_len);

/* Submit one decoded RTCP Sender Report on the publisher's source owner.
 * An anchor applies only to the negotiated primary payload and its SSRC.
 * A different primary SSRC clears the old anchor; zero NTP, unrelated SSRC
 * and stale/duplicate SRs do not change it. The mapping is a nearest
 * signed 32-bit tick delta from the latest SR, not indefinite unwrapping.
 * This control event neither publishes nor caches a media frame. */
TURBO_MEDIA_API int turbo_media_server_protocol_session_sender_report(
    turbo_media_protocol_session_t *session, int track_id, uint32_t ssrc,
    uint64_t ntp_timestamp, uint32_t rtp_timestamp);

TURBO_MEDIA_API turbo_media_protocol_t turbo_media_server_protocol_session_protocol(
    const turbo_media_protocol_session_t *session);

TURBO_MEDIA_API turbo_media_protocol_role_t turbo_media_server_protocol_session_role(
    const turbo_media_protocol_session_t *session);

TURBO_MEDIA_API int turbo_media_server_rtmp_source_key(
    const char *vhost,
    const char *app,
    const char *stream,
    turbo_media_source_key_t *key);

TURBO_MEDIA_API int turbo_media_server_rtmp_open_publish(
    turbo_media_server_runtime_t *runtime,
    const char *vhost,
    const char *app,
    const char *stream,
    turbo_media_protocol_session_t **session);

TURBO_MEDIA_API int turbo_media_server_rtmp_open_play(
    turbo_media_server_runtime_t *runtime,
    const char *vhost,
    const char *app,
    const char *stream,
    const turbo_media_delivery_endpoint_t *endpoint,
    int replay_cached,
    turbo_media_protocol_session_t **session);

TURBO_MEDIA_API int turbo_media_server_rtmp_publish_video(
    turbo_media_protocol_session_t *session,
    const void *flv_video_tag,
    size_t bytes,
    uint32_t timestamp_ms);

TURBO_MEDIA_API int turbo_media_server_rtmp_publish_audio(
    turbo_media_protocol_session_t *session,
    const void *flv_audio_tag,
    size_t bytes,
    uint32_t timestamp_ms);

TURBO_MEDIA_API int turbo_media_server_rtsp_source_key(
    const char *vhost,
    const char *uri,
    turbo_media_source_key_t *key);

TURBO_MEDIA_API int turbo_media_server_rtsp_open_record_tracks(
    turbo_media_server_runtime_t *runtime,
    const char *vhost,
    const char *uri,
    const turbo_media_track_info_t *tracks,
    size_t track_count,
    turbo_media_protocol_session_t **session);

TURBO_MEDIA_API int turbo_media_server_rtsp_open_play(
    turbo_media_server_runtime_t *runtime,
    const char *vhost,
    const char *uri,
    uint32_t source_generation,
    const turbo_media_delivery_endpoint_t *endpoint,
    int replay_cached,
    turbo_media_protocol_session_t **session);

#ifdef TURBO_MEDIA_HAS_RTSP
typedef struct {
    const char *vhost;
    const char *session_id; /* Optional prefix; each RTSP connection gets a unique suffix. */
    int replay_cached;
} turbo_media_rtsp_server_adapter_config_t;

TURBO_MEDIA_API turbo_media_rtsp_server_adapter_t *turbo_media_server_rtsp_adapter_create(
    turbo_media_server_runtime_t *runtime,
    const turbo_rtsp_server_config_t *rtsp_config,
    const turbo_media_rtsp_server_adapter_config_t *adapter_config);

TURBO_MEDIA_API void turbo_media_server_rtsp_adapter_destroy(
    turbo_media_rtsp_server_adapter_t *adapter);

TURBO_MEDIA_API int turbo_media_server_rtsp_adapter_start(
    turbo_media_rtsp_server_adapter_t *adapter);

TURBO_MEDIA_API int turbo_media_server_rtsp_adapter_stop(
    turbo_media_rtsp_server_adapter_t *adapter);

TURBO_MEDIA_API turbo_rtsp_server_t *turbo_media_server_rtsp_adapter_rtsp_server(
    turbo_media_rtsp_server_adapter_t *adapter);
#endif

#ifdef __cplusplus
}
#endif

#endif /* TURBO_MEDIA_SERVER_H */
