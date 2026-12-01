/**
 * TurboNet Media API
 *
 * Audio/video media track management for WebRTC
 * Supports voice chat, video calls, live streaming, and screen sharing
 */
#ifndef TURBO_MEDIA_ENGINE_H
#define TURBO_MEDIA_ENGINE_H

#include <stddef.h>
#include <stdint.h>
#include <turbo_export.h>
#include <turbo_recognition.h>
#include <turbo_speech.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
typedef struct turbo_dc_peer_s turbo_dc_peer_t;
typedef struct turbo_media_context_s turbo_media_context_t;
typedef struct turbo_media_track_s turbo_media_track_t;

/* =============================================================================
 * Constants
 * ============================================================================= */

#define TURBO_MEDIA_MAX_TRACKS 8
#define TURBO_MEDIA_JITTER_DEFAULT 50 /* Default jitter buffer delay (ms) */
#define TURBO_MEDIA_JITTER_MIN 10
#define TURBO_MEDIA_JITTER_MAX 500

/* =============================================================================
 * Types and Enums
 * ============================================================================= */

typedef enum {
  TURBO_RTC_MEDIA_TRACK_AUDIO = 1,
  TURBO_RTC_MEDIA_TRACK_VIDEO = 2
} turbo_rtc_media_track_type_t;

typedef enum {
  TURBO_MEDIA_DIRECTION_SENDONLY = 1,
  TURBO_MEDIA_DIRECTION_RECVONLY = 2,
  TURBO_MEDIA_DIRECTION_SENDRECV = 3
} turbo_media_direction_t;

typedef enum {
  TURBO_MEDIA_STATE_IDLE = 0,
  TURBO_MEDIA_STATE_STARTING,
  TURBO_MEDIA_STATE_ACTIVE,
  TURBO_MEDIA_STATE_STOPPING,
  TURBO_MEDIA_STATE_STOPPED,
  TURBO_MEDIA_STATE_ERROR
} turbo_media_state_t;

typedef enum {
  TURBO_CODEC_OPUS = 111, /* Opus audio (dynamic PT) */
  TURBO_CODEC_PCMU = 0,   /* G.711 μ-law (static PT) */
  TURBO_CODEC_PCMA = 8,   /* G.711 A-law (static PT) */
  TURBO_CODEC_VP8 = 96,   /* VP8 video (dynamic PT) */
  TURBO_CODEC_VP9 = 98,   /* VP9 video (dynamic PT) */
  TURBO_CODEC_H264 = 102, /* H.264 video (dynamic PT) */
  TURBO_CODEC_H265 = 103  /* H.265 video (dynamic PT) */
} turbo_codec_type_t;

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
typedef enum {
  TURBO_MEDIA_CAPTURE_NONE = 0,
  TURBO_MEDIA_CAPTURE_MICROPHONE,
  TURBO_MEDIA_CAPTURE_CAMERA,
  TURBO_MEDIA_CAPTURE_SCREEN,
  TURBO_MEDIA_CAPTURE_WINDOW
} turbo_media_capture_type_t;
#endif

/* =============================================================================
 * Configuration Structures
 * ============================================================================= */

/**
 * Audio configuration
 */
typedef struct {
  int sample_rate;   /* Must be supported by the selected codec */
  int channels;      /* 1 (mono) or 2 (stereo) */
  int bitrate;       /* Target bitrate in bps (0 = auto) */
  int frame_size_ms; /* 10, 20, 40, or 60 ms */
  int enable_fec;    /* Forward error correction */
  int enable_dtx;    /* Discontinuous transmission */
} turbo_audio_config_t;

/**
 * Video configuration
 */
typedef struct {
  int width;
  int height;
  int framerate;         /* Target FPS */
  int bitrate;           /* Target bitrate in bps */
  int keyframe_interval; /* Keyframe every N frames */
} turbo_video_config_t;

/**
 * Screen capture configuration
 */
typedef struct {
  int monitor_index;  /* -1 for all monitors */
  int framerate;      /* Target FPS */
  int capture_cursor; /* Include cursor */
} turbo_screen_config_t;

/**
 * Media track configuration
 */
typedef struct {
  turbo_rtc_media_track_type_t type;
  turbo_media_direction_t direction;
  turbo_codec_type_t codec;

  union {
    turbo_audio_config_t audio;
    turbo_video_config_t video;
  };

  uint32_t jitter_buffer_ms; /* 0 = default */
} turbo_media_track_config_t;

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/**
 * Capture configuration
 */
typedef struct {
  turbo_media_capture_type_t type;
  int device_index; /* Device index or -1 for default */

  union {
    turbo_audio_config_t audio;
    turbo_video_config_t video;
    turbo_screen_config_t screen;
  };
} turbo_capture_config_t;
#endif

/* =============================================================================
 * Statistics
 * ============================================================================= */

typedef struct {
  /* Sending stats */
  uint64_t packets_sent;
  uint64_t bytes_sent;
  uint64_t frames_sent;
  uint32_t encode_time_ms; /* Average encode time */

  /* Receiving stats */
  uint64_t packets_recv;
  uint64_t bytes_recv;
  uint64_t frames_recv;
  uint64_t packets_lost;
  uint32_t decode_time_ms; /* Average decode time */

  /* Quality metrics */
  uint32_t jitter_ms;
  uint32_t rtt_ms;       /* Fresh sender-side correlated SR/RR RTT; zero unavailable */
  uint32_t bitrate_bps; /* Current bitrate */
  float fraction_lost;  /* 0.0 - 1.0 */
} turbo_media_stats_t;

/* =============================================================================
 * Callbacks
 * ============================================================================= */

/**
 * Called when decoded audio/video frame is available
 *
 * @param track     Media track
 * @param data      Raw frame data (PCM for audio, YUV/RGB for video)
 * @param len       Data length in bytes
 * @param timestamp RTP timestamp
 * @param user_data User-provided context
 */
typedef void (*turbo_rtc_media_frame_cb)(turbo_media_track_t *track, const uint8_t *data,
                                         size_t len, uint64_t timestamp, void *user_data);

/**
 * Called when media track state changes
 */
typedef void (*turbo_media_state_cb)(turbo_media_track_t *track, turbo_media_state_t state,
                                     void *user_data);

/**
 * Called when keyframe is needed (video)
 */
typedef void (*turbo_media_keyframe_cb)(turbo_media_track_t *track, void *user_data);

/**
 * Called when a raw RTP packet for a receive track is available.
 *
 * The packet bytes are the
 * parsed/decrypted RTP wire packet as received on the
 * transport. The callback must consume or
 * copy the data synchronously.
 */
typedef void (*turbo_media_rtp_packet_cb)(turbo_media_track_t *track, const uint8_t *packet,
                                          size_t len, void *user_data);

/* Authenticated RTCP SR for an already identified receive SSRC. Values
 * are from the report, not the local arrival clock. Runs on the same
 * media receive path as the raw RTP callback. */
typedef void (*turbo_media_sender_report_cb)(turbo_media_track_t *track,
    uint32_t ssrc, uint64_t ntp_timestamp, uint32_t rtp_timestamp, void *user_data);

/* Authenticated RTCP SDES CNAME associated with a known receive SSRC.
 * The byte string is borrowed for this callback only. SDP CNAME is not
 * substituted for missing wire SDES. */
typedef void (*turbo_media_cname_cb)(turbo_media_track_t *track, uint32_t ssrc,
    const char *cname, size_t cname_len, void *user_data);

/* =============================================================================
 * Context Functions
 * ============================================================================= */

/**
 * Create media context attached to DataChannel peer
 *
 * Uses the peer's DTLS session for SRTP key derivation
 *
 * @param peer      DataChannel peer; it must outlive the returned context
 * @param user_data
 * User-provided context
 * @return          Media context, or NULL on error
 */
TURBO_MEDIA_API turbo_media_context_t *turbo_media_create(turbo_dc_peer_t *peer, void *user_data);

/**
 * Destroy media context and all tracks, and detach it from the DataChannel peer.
 * External control owner only; serialize retirement and keep the peer alive.
 * Returns 0 after destruction (or NULL), -1 if retirement cannot be acquired.
 * A rejected call does not destroy the context or detach its transport.
 * Synchronous PeerConnection notifications borrow this context until return.
 */
TURBO_MEDIA_API int turbo_media_destroy(turbo_media_context_t *ctx);

/**
 * Get user data from context
 */
TURBO_MEDIA_API void *turbo_media_get_user_data(turbo_media_context_t *ctx);

/**
 * Initialize SRTP sessions for all tracks using negotiated keys
 *
 * Must be called after DTLS handshake is complete
 *
 * @param ctx   Media context
 * @return      0 on success, -1 if keys not ready
 */
TURBO_MEDIA_API int turbo_media_setup_srtp(turbo_media_context_t *ctx);

/* Fresh authenticated selected ICE path RTT, in milliseconds. Separate
 * from sender-side RTCP RTT in track statistics. All output pointers
 * required; 0 on success, -1 if unavailable, untouched on failure.
 * No network I/O; uses the owning PeerConnection's published snapshot. */
TURBO_MEDIA_API int turbo_media_get_path_rtt(const turbo_media_context_t *ctx,
    uint32_t *rtt_ms, uint32_t *age_ms, uint64_t *generation);

/**
 * Process media timers (call periodically from event loop)
 *
 * Handles RTCP sending, jitter buffer playout, etc. The entire timer
 * pass runs synchronously on the same DataChannel owner as packet ingress.
 * Decoded frame callbacks run on that owner before the call returns.
 * Nested timer passes during an active timer, receive or send operation
 * return 0 without running playout or feedback. Do not synchronously retire
 * resources from callbacks or hold application locks needed by them.
 *
 * @param ctx       Media context
 * @return          Time until next timer in ms, or 0 if none
 */
TURBO_MEDIA_API int turbo_media_handle_timers(turbo_media_context_t *ctx);

/**
 * Feed received SRTP/SRTCP packet
 *
 * Called when media data is received from network. The context must have
 * completed turbo_media_setup_srtp(); unauthenticated packets are rejected.
 * The packet is borrowed until return; direct feed and network ingress run
 * on the same DataChannel owner and dispatch receive callbacks there.
 * Same-context recursive ingress from a receive callback is rejected before
 * authentication, without consuming the new packet's replay state.
 *
 * @param ctx       Media context
 * @param data      Packet data
 * @param len       Packet length
 * @return          0 on success, -1 on error
 */
TURBO_MEDIA_API int turbo_media_feed_data(turbo_media_context_t *ctx, const uint8_t *data, size_t len);

/**
 * Synchronous registry count on the media owner. Returns -1 when a live
 * context cannot admit the query, or zero for a NULL context.
 */
TURBO_MEDIA_API int turbo_media_get_track_count(turbo_media_context_t *ctx);

/* Stable local synchronization-group identity for this context, borrowed
 * until context destruction. All SDP and periodic RTCP reports use it. */
TURBO_MEDIA_API const char *turbo_media_get_cname(const turbo_media_context_t *ctx);

/**
 * Get a borrowed track by index on the media owner. The external control
 * owner keeps registry lifetime stable while the handle is used.
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_media_get_track(turbo_media_context_t *ctx, int index);

/* =============================================================================
 * Track Functions
 * ============================================================================= */

/**
 * Add media track on the media owner, including allocation and SRTP readiness.
 * The external control owner serializes additions, negotiation and retirement.
 * Calls from the DataChannel owner or a callback borrowing this context
 * return NULL without publishing a track. Internal SDP preparation is separate.
 *
 * @param ctx       Media context
 * @param config    Track configuration
 * @return          Track handle, or NULL on error
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_media_add_track(turbo_media_context_t *ctx,
                                                     const turbo_media_track_config_t *config);

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/**
 * Add screen sharing track (convenience)
 *
 * @param ctx           Media context
 * @param screen_index  Screen index (-1 for primary)
 * @param fps           Target framerate
 * @return              Track handle, or NULL on error
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_media_add_screen_track(turbo_media_context_t *ctx,
                                                            int screen_index, int fps);

/**
 * Add audio track (convenience)
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_media_add_audio_track(turbo_media_context_t *ctx,
                                                           int device_index);

/**
 * Add video track (convenience)
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_media_add_video_track(turbo_media_context_t *ctx,
                                                           int device_index);
#endif

/**
 * Remove media track and retire its resources after admitted runtime work
 * drains. The application serializes registry/lifecycle changes on its
 * external control owner (not a media or transport callback). Stop initiating
 * work with borrowed track handles before removal; handles do not retain
 * lifetime after removal returns. Never synchronously retire from a callback
 * of an admitted operation. DataChannel-owner, borrowed notification and
 * already-retiring calls return -1 without transferring ownership.
 * Returns 0 on removal.
 */
TURBO_MEDIA_API int turbo_media_remove_track(turbo_media_track_t *track);

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/**
 * Set capture source on an IDLE or STOPPED send track, on the external
 * control owner. The device type must match the track type. Active device
 * replacement is not supported; stop the track first. A failed replacement
 * returns an error and leaves no capture device. Never call from a media
 * or transport callback.
 *
 * @param track     Media track
 * @param config    Capture configuration
 * @return          0 on success, -1 on error
 */
TURBO_MEDIA_API int turbo_media_track_set_capture(turbo_media_track_t *track,
                                            const turbo_capture_config_t *config);
#endif

/**
 * Attach a running ASR session to the raw microphone PCM path.
 *
 * The track keeps a borrowed ASR pointer and does not destroy it. The formats
 * must match. Attach and detach are control-plane operations allowed only
 * while the track is IDLE or STOPPED. ASR rejection never interrupts the
 * WebRTC send path. A synchronous provider callback from the capture write
 * borrows the media context until return; Stop, Remove and Destroy return
 * -1 rather than waiting for that same capture lease. Schedule retirement
 * on the external control owner after returning. Asynchronous provider
 * callbacks retain the provider's own lifecycle/serialization contract.
 */
TURBO_MEDIA_API int turbo_media_track_attach_asr(turbo_media_track_t *track, turbo_asr_t *asr);
TURBO_MEDIA_API int turbo_media_track_detach_asr(turbo_media_track_t *track, turbo_asr_t *asr);

/**
 * Attach real-time voice activity and voiceprint analysis to microphone PCM.
 * The track borrows both handles. Attach/detach is allowed only while the
 * track is IDLE or STOPPED and exact PCM formats must match. The same
 * capture-write borrowing contract as ASR applies to synchronous callbacks.
 */
TURBO_MEDIA_API int turbo_media_track_attach_voice_detector(turbo_media_track_t *track,
                                                      turbo_voice_detector_t *detector);
TURBO_MEDIA_API int turbo_media_track_detach_voice_detector(turbo_media_track_t *track,
                                                      turbo_voice_detector_t *detector);
TURBO_MEDIA_API int turbo_media_track_attach_voice_fingerprint(
    turbo_media_track_t *track, turbo_fingerprint_extractor_t *extractor);
TURBO_MEDIA_API int turbo_media_track_detach_voice_fingerprint(
    turbo_media_track_t *track, turbo_fingerprint_extractor_t *extractor);

/**
 * Set frame callback for received frames. Callback/user-data registration
 * and mutable RTP metadata access use synchronous owner dispatch. Serialize
 * control changes with retirement; do not hold application locks needed by
 * owner callbacks. Void setters make no change when admission is closed.
 */
TURBO_MEDIA_API void turbo_media_track_on_frame(turbo_media_track_t *track, turbo_rtc_media_frame_cb cb);

/**
 * Set user data passed to track callbacks.
 */
TURBO_MEDIA_API void turbo_media_track_set_user_data(turbo_media_track_t *track, void *user_data);

/**
 * Get user data associated with a track.
 */
TURBO_MEDIA_API void *turbo_media_track_get_user_data(turbo_media_track_t *track);

/**
 * Set state change callback
 */
TURBO_MEDIA_API void turbo_media_track_on_state(turbo_media_track_t *track, turbo_media_state_cb cb);

/**
 * Set keyframe request callback
 */
TURBO_MEDIA_API void turbo_media_track_on_keyframe_request(turbo_media_track_t *track,
                                                     turbo_media_keyframe_cb cb);

/**
 * Set raw RTP packet callback for receive tracks.
 */
TURBO_MEDIA_API void turbo_media_track_on_rtp_packet(turbo_media_track_t *track,
                                               turbo_media_rtp_packet_cb cb);
TURBO_MEDIA_API void turbo_media_track_on_sender_report(turbo_media_track_t *track,
                                               turbo_media_sender_report_cb cb);
TURBO_MEDIA_API void turbo_media_track_on_cname(turbo_media_track_t *track,
                                               turbo_media_cname_cb cb);

/**
 * Start media track. Codec activation and ACTIVE notification run on the
 * DataChannel owner. The external control owner starts any attached capture
 * device before opening its delivery gate; DTLS receive activation never
 * starts a device. Call explicitly to start capture on a SENDRECV track even
 * if receive activation already made it ACTIVE. Do not call device start
 * from the DataChannel owner. A failed codec activation requires Stop
 * before retrying.
 *
 * @return  0 on success, -1 on error
 */
TURBO_MEDIA_API int turbo_media_track_start(turbo_media_track_t *track);

/**
 * Stop media track. Closes runtime admission for the context, drains
 * existing sends, receives and timers, stops owned capture, and releases
 * codec resources. Same external control-owner contract as remove_track.
 * Once all work has drained, the external control owner has exclusive
 * access to release codecs and join the capture producer. STOPPED callbacks
 * run there while admission remains closed. The stopped track stays
 * registered with its SSRC and SRTP state retained, but no RTP reception,
 * RTCP track callbacks, feedback processing or retransmission until Start.
 * Other tracks resume admission. Returns 0 on stop, -1 when the retirement
 * gate cannot be acquired (including owner or recursive retirement calls).
 */
TURBO_MEDIA_API int turbo_media_track_stop(turbo_media_track_t *track);

/**
 * Send raw frame (alternative to capture)
 *
 * For audio: PCM samples (16-bit signed, interleaved). len must be exactly
 * one configured audio frame: sample_rate * frame_size_ms / 1000 samples per
 * channel. Extra or short PCM is rejected rather than truncated/coerced.
 * For video: YUV420 or RGB frame.
 *
 * An admitted call keeps resources alive through synchronous transport
 * handoff. Encoding, RTP sequence/clock, SRTP and history are executed
 * on the same DataChannel owner as RTCP feedback and receive timers.
 * Input bytes are borrowed until return. New work is rejected during
 * retirement; same-context reentrant send from a callback is rejected.
 * The caller keeps the borrowed track handle alive until admission and
 * does not hold application locks required by owner callbacks.
 *
 * @param track     Media track
 * @param data      Frame data
 * @param len       Data length
 * @param timestamp RTP/media timestamp (0 = track-owned auto clock)
 * @return          0 on success, -1 on error
 */
TURBO_MEDIA_API int turbo_media_track_send_frame(turbo_media_track_t *track, const uint8_t *data,
                                           size_t len, uint64_t timestamp);

/**
 * Send a TTS/provider PCM frame through an active audio track.
 *
 * The frame is borrowed for this call. Its format and sample count must match
 * the track's configured PCM input and frame_size_ms. RTP timestamp generation
 * remains owned by the track. Same synchronous owner contract as send_frame.
 */
TURBO_MEDIA_API int turbo_media_track_send_speech_frame(turbo_media_track_t *track,
                                                  const turbo_speech_audio_frame_t *frame);

/**
 * Relay a pre-packetized RTP packet through a local send track.
 *
 * The input packet must be
 * a plaintext RTP packet. The helper rewrites it to
 * the local track's send state, applies SRTP
 * when configured, and sends it on
 * the track transport. Same synchronous owner/borrow contract as send_frame.
 *
 * @param track     Active send track
 * that owns the egress RTP/SRTP state
 * @param packet    Input plaintext RTP packet
 * @param len Packet length
 * @param source_clock NULL for locally originated raw RTP; non-NULL for
 * forwarded media, with explicit validity of the upstream sender clock.
 * @return          0 on success, -1 on error
 */
typedef struct {
  uint64_t sender_ntp;
  int has_sender_ntp;
} turbo_media_rtp_sender_clock_t;

TURBO_MEDIA_API int turbo_media_track_send_rtp_packet(turbo_media_track_t *track, const uint8_t *packet,
    size_t len, const turbo_media_rtp_sender_clock_t *source_clock);

/**
 * Request keyframe (for video tracks)
 *
 * Sends RTCP PLI to remote
 */
TURBO_MEDIA_API void turbo_media_track_request_keyframe(turbo_media_track_t *track);

/**
 * Get a coherent runtime snapshot on the DataChannel owner. Output is
 * untouched if admission/dispatch is closed. The caller owns the handle
 * until the synchronous call returns.
 */
TURBO_MEDIA_API void turbo_media_track_get_stats(turbo_media_track_t *track, turbo_media_stats_t *stats);

/**
 * Get track state
 */
TURBO_MEDIA_API turbo_media_state_t turbo_media_track_get_state(turbo_media_track_t *track);

/* Synchronous receive-owner observation. True only when the track has
 * joined an authenticated SR/CNAME playout group. This describes a
 * packet delivery alignment group, not zero residual or a device
 * presentation guarantee. */
TURBO_MEDIA_API int turbo_media_track_playout_synchronized(const turbo_media_track_t *track);

/* Owner-side observation of the clock-aligned packet playout schedule
 * excluding the shared adaptive network margin, against the latest
 * authenticated SR mapping in milliseconds (positive = late).
 * Returns 0 with a measurement or -1 when unavailable; output untouched
 * on failure. This is not a clock-rate estimate or hardware A/V offset. */
TURBO_MEDIA_API int turbo_media_track_playout_phase_error_ms(
    const turbo_media_track_t *track, int64_t *error_ms);

/* Synchronous receive-owner observation: duration-weighted RTP rate relative to nominal
 * clock in parts per million (positive = faster). Based on authenticated
 * SR intervals, not packet arrival or a verified physical oscillator.
 * Invalid intervals or raw magnitudes above 2000 ppm invalidate the
 * estimate; the next usable pair seeds afresh.
 * Returns 0 on success, -1 when unavailable; output untouched on failure.
 * Does not require a CNAME group and never changes delivery deadlines. */
TURBO_MEDIA_API int turbo_media_track_sender_rate_error_ppm(
    const turbo_media_track_t *track, double *ppm);

/**
 * Get track type
 */
TURBO_MEDIA_API turbo_rtc_media_track_type_t turbo_media_track_get_type(turbo_media_track_t *track);

/**
 * Get track direction.
 */
TURBO_MEDIA_API turbo_media_direction_t turbo_media_track_get_direction(turbo_media_track_t *track);

/**
 * Get configured codec for track.
 */
TURBO_MEDIA_API turbo_codec_type_t turbo_media_track_get_codec(turbo_media_track_t *track);

/**
 * Get negotiated RTP payload type for this track.
 */
TURBO_MEDIA_API uint8_t turbo_media_track_get_payload_type(turbo_media_track_t *track);

/**
 * Override RTP payload type for this track.
 */
TURBO_MEDIA_API void turbo_media_track_set_payload_type(turbo_media_track_t *track, uint8_t payload_type);

/**
 * Get SSRC for track
 */
TURBO_MEDIA_API uint32_t turbo_media_track_get_ssrc(turbo_media_track_t *track);

/**
 * Get remote SSRC for track
 */
TURBO_MEDIA_API uint32_t turbo_media_track_get_remote_ssrc(turbo_media_track_t *track);

/**
 * Set remote SSRC for track
 */
TURBO_MEDIA_API void turbo_media_track_set_remote_ssrc(turbo_media_track_t *track, uint32_t ssrc);

/**
 * Set RTP header extension ID used for transport-wide congestion control.
 *
 * Pass 0 to
 * disable TWCC RTP header extensions for this track.
 */
TURBO_MEDIA_API void turbo_media_track_set_transport_cc_ext_id(turbo_media_track_t *track, int ext_id);

/**
 * Get RTP header extension ID used for transport-wide congestion control.
 */
TURBO_MEDIA_API int turbo_media_track_get_transport_cc_ext_id(turbo_media_track_t *track);

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/* =============================================================================
 * Device
 * Enumeration
 * ============================================================================= */

typedef struct {
  int index;
  char name[256];
  char id[64];
  int is_default;
} turbo_media_device_t;

/**
 * List audio input devices (microphones)
 *
 * @param devices   Output array
 * @param max_count Maximum devices to return
 * @return          Number of devices found
 */
TURBO_MEDIA_API int turbo_media_list_audio_inputs(turbo_media_device_t *devices, int max_count);

/**
 * List video input devices (cameras)
 */
TURBO_MEDIA_API int turbo_media_list_video_inputs(turbo_media_device_t *devices, int max_count);

/**
 * List screens/monitors
 */
TURBO_MEDIA_API int turbo_media_list_screens(turbo_media_device_t *devices, int max_count);
#endif

#ifdef __cplusplus
}
#endif

#endif /* TURBO_MEDIA_ENGINE_H */
