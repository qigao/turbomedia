/**
 * TurboNet Media Implementation
 *
 * Audio/video media track management
 */
#include "turbo_media_engine.h"
#include "jitter_buffer.h"
#include "turbo_media_engine_internal.h"
#include "core/tlog.h"
#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
#include "capture.h"
#endif
#include "turbo_codec.h"
#include "turbo_datachannel.h"
#include "turbo_nack.h"
#include "turbo_rtp.h"
#include "turbo_srtp.h"
#include <core/clock.h>
#include <core/uuid.h>
#include <core/error_codes.h>
#include <turbo_rtcp_cname.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#if defined(_WIN32) && (defined(_MSC_VER) || defined(__clang__))
#include <windows.h>
#endif

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
#define MEDIA_MAX_NATIVE_VIDEO_MODES 256
#endif

/* =============================================================================
 * Internal Structures
 * ============================================================================= */

struct turbo_media_track_s {
  turbo_media_context_t *ctx;
  turbo_rtc_media_track_type_t type;
  turbo_media_direction_t direction;
  _Atomic turbo_media_state_t state;
  turbo_codec_type_t codec_type;
  uint8_t payload_type;
  int remote_notified;

  /* RTP/SRTP */
  rtp_session_t *rtp_session;
  /* Only the send owner updates the relay clock, with the exact packet
   * admitted to transport. An unanchored relay is not a local clock. */
  uint32_t rtp_clock_rate;
  int relaying_rtp;
  turbo_media_rtp_sender_clock_t relay_clock;
  uint32_t relay_clock_timestamp;
  uint64_t relay_clock_sent_ms;
  srtp_session_t *srtp_send_session;
  srtp_session_t *srtp_recv_session;

  /* TWCC (Transport-Wide Congestion Control) */
  twcc_tracker_t *twcc_tracker;   /* Sender side */
  twcc_receiver_t *twcc_receiver; /* Receiver side */
  uint64_t last_twcc_feedback_time;
  uint32_t current_target_bitrate;
  int transport_cc_ext_id;

  /* Jitter buffer (receive) */
  jitter_buffer_t *jitter;

  /* Codec context */
  void *encoder;
  void *decoder;

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  /* The external control owner owns the device; the atomic delivery gate
   * stays closed until both device start and media-owner activation succeed. */
  void *capture;
  atomic_int capture_running;
#endif
  turbo_asr_t *asr; /* Borrowed; owner detaches before destroying the ASR. */
  turbo_voice_detector_t *voice_detector; /* Borrowed while the track is quiescent. */
  turbo_fingerprint_extractor_t *voice_fingerprint; /* Borrowed while quiescent. */
  rtp_history_t *history;

  /* Configuration */
  union {
    turbo_audio_config_t audio;
    turbo_video_config_t video;
  } config;

  /* Callbacks */
  turbo_rtc_media_frame_cb frame_cb;
  turbo_media_state_cb state_cb;
  turbo_media_keyframe_cb keyframe_cb;
  turbo_media_rtp_packet_cb rtp_packet_cb;
  turbo_media_sender_report_cb sender_report_cb;
  turbo_media_cname_cb cname_cb;
  void *user_data;

  /* Statistics */
  turbo_media_stats_t stats;
};

struct turbo_media_context_s {
  turbo_dc_peer_t *peer;
  turbo_ice_owner_t *ice_owner; /* Borrowed from owning PeerConnection. */
  void *user_data;
  srtp_session_t *rtcp_session;
  sync_mutex_t srtp_mutex;
  int srtp_mutex_initialized;

  /* A lifetime gate, not a lock held during codec work, callbacks or
   * cross-owner transport submission. The external control owner closes
   * admission and drains users before retiring resources. */
  sync_cond_t work_drained;
  unsigned active_work;
  int work_paused;

  /* Tracks */
  turbo_media_track_t *tracks[TURBO_MEDIA_MAX_TRACKS];
  int track_count;

  /* SRTP keying material */
  srtp_keying_material_t keys;
  int keys_valid;

  /* One locally generated, context-lifetime synchronization identity. */
  char cname[SALTS_UUID_STRING_SIZE];

  /* Timing */
  uint64_t last_rtcp_time;
  uint32_t rtcp_interval_ms;

  /* Only the DataChannel owner uses this bounded depacketization scratch.
   * Timer callbacks cannot recursively run another playout pass. */
  uint8_t receive_frame[TURBO_CODEC_MAX_FRAME_SIZE];
  int timer_running;

  /* Encoder output and packetization views are borrowed until the send
   * owner finishes the complete frame. Reject reentrant sends on this
   * context rather than overwriting a still-borrowed encoded frame. */
  uint8_t send_frame[TURBO_CODEC_MAX_FRAME_SIZE];
  int send_running;
};

/* =============================================================================
 * Time Utilities
 * ============================================================================= */

#define MEDIA_RTP_PAYLOAD_MTU 1100

static int media_work_enter(turbo_media_context_t *ctx) {
  sync_mutex_lock(&ctx->srtp_mutex);
  if (ctx->work_paused) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    return -1;
  }
  ++ctx->active_work;
  sync_mutex_unlock(&ctx->srtp_mutex);
  return 0;
}

static void media_work_leave(turbo_media_context_t *ctx) {
  sync_mutex_lock(&ctx->srtp_mutex);
  if (--ctx->active_work == 0) sync_cond_broadcast(&ctx->work_drained);
  sync_mutex_unlock(&ctx->srtp_mutex);
}

/* Keep the media lease until the synchronous owner command has returned.
 * No SRTP mutex is held while the external caller waits for that owner. */
static int media_run_on_owner(turbo_media_context_t *ctx,
    turbo_dc_owner_operation_fn operation, void *context) {
  if (!ctx || media_work_enter(ctx) != 0) return -1;
  int result = turbo_dc_peer_run_on_owner(ctx->peer, operation, context);
  media_work_leave(ctx);
  return result;
}

/* External control owner only. No admitted callback may synchronously
 * retire its own context or track. cond_wait releases the SRTP mutex. */
static void media_work_quiesce(turbo_media_context_t *ctx, turbo_media_track_t *track) {
  sync_mutex_lock(&ctx->srtp_mutex);
  ctx->work_paused = 1;
  if (track && atomic_load(&track->state) != TURBO_MEDIA_STATE_STOPPED)
    atomic_store(&track->state, TURBO_MEDIA_STATE_STOPPING);
  while (ctx->active_work)
    sync_cond_wait(&ctx->work_drained, &ctx->srtp_mutex);
  sync_mutex_unlock(&ctx->srtp_mutex);
}

static void media_work_resume(turbo_media_context_t *ctx) {
  sync_mutex_lock(&ctx->srtp_mutex);
  ctx->work_paused = 0;
  sync_mutex_unlock(&ctx->srtp_mutex);
}

static void media_remove_track(turbo_media_track_t *track);
static void media_stop_track(turbo_media_track_t *track);
static int media_start_track(void *context);
static int media_send_frame(turbo_media_track_t *track, const uint8_t *data,
                            size_t len, uint64_t timestamp);
static int media_send_speech_frame(turbo_media_track_t *track,
                                   const turbo_speech_audio_frame_t *frame);
static int media_send_rtp_packet(turbo_media_track_t *track, const uint8_t *packet,
    size_t len, const turbo_media_rtp_sender_clock_t *source_clock);
static void media_request_keyframe(turbo_media_track_t *track);

typedef enum {
  MEDIA_SEND_FRAME,
  MEDIA_SEND_SPEECH,
  MEDIA_SEND_RTP
} media_send_kind_t;

typedef struct {
  turbo_media_track_t *track;
  media_send_kind_t kind;
  const uint8_t *data;
  size_t len;
  uint64_t timestamp;
  const turbo_speech_audio_frame_t *speech;
  const turbo_media_rtp_sender_clock_t *source_clock;
} media_send_operation_t;

static int media_send_owner(void *context) {
  const media_send_operation_t *operation = context;
  turbo_media_track_t *track = operation->track;
  turbo_media_context_t *ctx = track->ctx;
  if (ctx->send_running ||
      atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE)
    return -1;
  ctx->send_running = 1;
  int result;
  switch (operation->kind) {
  case MEDIA_SEND_FRAME:
    result = media_send_frame(track, operation->data, operation->len,
                              operation->timestamp);
    break;
  case MEDIA_SEND_SPEECH:
    result = media_send_speech_frame(track, operation->speech);
    break;
  case MEDIA_SEND_RTP:
    result = media_send_rtp_packet(track, operation->data, operation->len,
                                   operation->source_clock);
    break;
  default:
    result = -1;
    break;
  }
  ctx->send_running = 0;
  return result;
}

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/* The capture callback already owns a lifetime lease through recognition
 * and the send. Submit the borrowed frame without taking a second lease. */
static int media_send_captured_frame(turbo_media_track_t *track,
    const uint8_t *data, size_t len) {
  media_send_operation_t operation = {
    .track = track, .kind = MEDIA_SEND_FRAME, .data = data, .len = len
  };
  return turbo_dc_peer_run_on_owner(track->ctx->peer, media_send_owner, &operation);
}
#endif


static uint64_t get_time_ms(void) { return monotonic_ms(); }

static uint32_t read_u32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void parse_rtcp_rr_block(const uint8_t *data, rtcp_rr_block_t *block) {
  uint32_t loss_word;

  if (!data || !block) {
    return;
  }

  memset(block, 0, sizeof(*block));
  block->ssrc = read_u32(data);
  loss_word = read_u32(data + 4);
  block->fraction_lost = (uint8_t)(loss_word >> 24);
  block->cumulative_lost = loss_word & 0x00FFFFFFu;
  block->extended_seq = read_u32(data + 8);
  block->jitter = read_u32(data + 12);
  block->lsr = read_u32(data + 16);
  block->dlsr = read_u32(data + 20);
}

static uint32_t media_default_track_bitrate(turbo_rtc_media_track_type_t type,
                                            const turbo_media_track_config_t *config) {
  uint32_t bitrate_bps = 0;

  if (!config) {
    return (type == TURBO_RTC_MEDIA_TRACK_AUDIO) ? 64000u : 1000000u;
  }

  if (type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    bitrate_bps = (uint32_t)config->audio.bitrate;
    if (bitrate_bps == 0) {
      bitrate_bps = 64000u;
    }
  } else {
    bitrate_bps = (uint32_t)config->video.bitrate;
    if (bitrate_bps == 0) {
      bitrate_bps = 1000000u;
    }
  }

  return bitrate_bps;
}

static void apply_track_target_bitrate(turbo_media_track_t *track, uint32_t bitrate_bps) {
  if (!track || !(track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) || bitrate_bps == 0) {
    return;
  }

  track->current_target_bitrate = bitrate_bps;
  if (track->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    track->config.audio.bitrate = (int)bitrate_bps;
  } else {
    track->config.video.bitrate = (int)bitrate_bps;
  }
  track->stats.bitrate_bps = bitrate_bps;

  if (track->twcc_tracker) {
    twcc_tracker_set_bitrate(track->twcc_tracker, bitrate_bps);
  }

  if (track->encoder) {
    turbo_codec_set_bitrate((turbo_codec_t *)track->encoder, (int)bitrate_bps);
  }
}

static size_t media_decoded_frame_capacity(const turbo_media_track_t *track) {
  size_t capacity = TURBO_CODEC_MAX_FRAME_SIZE;

  if (track && track->type == TURBO_RTC_MEDIA_TRACK_VIDEO && track->config.video.width > 0 &&
      track->config.video.height > 0) {
    size_t pixels = (size_t)track->config.video.width * (size_t)track->config.video.height;
    size_t i420_size = pixels + (pixels / 2);
    if (i420_size > capacity) {
      capacity = i420_size;
    }
  }

  return capacity;
}

static const char *media_audio_codec_name(turbo_codec_type_t codec_type) {
  switch (codec_type) {
  case TURBO_CODEC_PCMU:
    return "pcmu";
  case TURBO_CODEC_PCMA:
    return "pcma";
  case TURBO_CODEC_OPUS:
    return "opus";
  default:
    return NULL;
  }
}

static const char *media_video_codec_name(turbo_codec_type_t codec_type) {
  switch (codec_type) {
  case TURBO_CODEC_VP8:
    return "vp8";
  case TURBO_CODEC_VP9:
    return "vp9";
  case TURBO_CODEC_H264:
    return "h264";
  case TURBO_CODEC_H265:
    return "h265";
  default:
    return NULL;
  }
}

/* =============================================================================
 * Forward Declarations
 * ============================================================================= */

static void on_rtcp_packet(int type, const void *data, size_t len, void *user_data);
static void handle_rtcp_pli(turbo_media_context_t *ctx, const rtcp_pli_t *pli);
static void handle_rtcp_fir(turbo_media_context_t *ctx, const rtcp_fir_t *fir);
static void handle_rtcp_nack(turbo_media_context_t *ctx, const void *data, size_t len);
static void handle_rtcp_twcc(turbo_media_context_t *ctx, const rtcp_twcc_t *twcc);
static void send_rtcp_reports(turbo_media_context_t *ctx, uint64_t now);
static void send_twcc_feedback(turbo_media_context_t *ctx, uint64_t now);
static void process_jitter_buffers(turbo_media_context_t *ctx, uint64_t now);
static void send_nack_for_track(turbo_media_track_t *track, turbo_media_context_t *ctx,
                                uint64_t now);
static void handle_rtcp_sr(turbo_media_context_t *ctx, const rtcp_sr_t *sr);
static void handle_rtcp_rr(turbo_media_context_t *ctx, const rtcp_rr_block_t *block);
static void handle_rtcp_psfb(turbo_media_context_t *ctx, const void *data, size_t len);
static void handle_rtcp_remb(turbo_media_context_t *ctx, const void *data, size_t len);
static int init_encoder(turbo_media_track_t *track);
static int init_decoder(turbo_media_track_t *track);

/* libsrtp contexts carry rollover and replay state. Keep both their state
 * transitions and their lifetime under the media context lock. */
static int media_track_srtp_protect(turbo_media_track_t *track, uint8_t *packet,
                                    size_t *len, size_t max_len) {
  turbo_media_context_t *ctx;
  int result;

  if (!track || !track->ctx || !packet || !len) return -1;
  ctx = track->ctx;
  sync_mutex_lock(&ctx->srtp_mutex);
  if (!track->srtp_send_session) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    return -1;
  }
  result = turbo_srtp_protect(track->srtp_send_session, packet, len, max_len);
  sync_mutex_unlock(&ctx->srtp_mutex);
  return result;
}

static int media_track_srtp_unprotect(turbo_media_track_t *track, uint8_t *packet,
                                      size_t *len) {
  turbo_media_context_t *ctx;
  int result;

  if (!track || !track->ctx || !packet || !len) return -1;
  ctx = track->ctx;
  sync_mutex_lock(&ctx->srtp_mutex);
  if (!track->srtp_recv_session) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    return -1;
  }
  result = turbo_srtp_unprotect(track->srtp_recv_session, packet, len);
  sync_mutex_unlock(&ctx->srtp_mutex);
  return result;
}

static int media_srtcp_protect(turbo_media_context_t *ctx, uint8_t *packet, size_t *len,
                               size_t max_len) {
  int result;

  if (!ctx || !packet || !len) return -1;
  sync_mutex_lock(&ctx->srtp_mutex);
  if (!ctx->rtcp_session) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    return -1;
  }
  result = turbo_srtcp_protect(ctx->rtcp_session, packet, len, max_len);
  sync_mutex_unlock(&ctx->srtp_mutex);
  return result;
}

static int media_srtcp_unprotect(turbo_media_context_t *ctx, uint8_t *packet, size_t *len) {
  int result;

  if (!ctx || !packet || !len) return -1;
  sync_mutex_lock(&ctx->srtp_mutex);
  if (!ctx->rtcp_session) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    return -1;
  }
  result = turbo_srtcp_unprotect(ctx->rtcp_session, packet, len);
  sync_mutex_unlock(&ctx->srtp_mutex);
  return result;
}

static int media_create_track_srtp_sessions(
    const turbo_media_track_t *track, uint16_t profile, int is_dtls_client,
    const srtp_keying_material_t *material, srtp_session_t **send_session,
    srtp_session_t **recv_session) {
  if (!track || !material || !send_session || !recv_session) return -1;
  *send_session = NULL;
  *recv_session = NULL;

  if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
    srtp_session_config_t send_cfg = {
        .is_sender = 1, .is_dtls_client = is_dtls_client, .profile = profile, .keys = material};
    *send_session = srtp_session_create(&send_cfg);
    if (!*send_session) return -1;
  }
  if (track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
    srtp_session_config_t recv_cfg = {
        .is_sender = 0, .is_dtls_client = is_dtls_client, .profile = profile, .keys = material};
    *recv_session = srtp_session_create(&recv_cfg);
    if (!*recv_session) {
      if (*send_session) {
        srtp_session_destroy(*send_session);
        *send_session = NULL;
      }
      return -1;
    }
  }
  return 0;
}

/* A track added after DTLS connected must join the established SRTP epoch
 * without resetting rollover/replay state on existing tracks. */
static int media_setup_new_track_srtp_if_ready(turbo_media_track_t *track) {
  turbo_media_context_t *ctx;
  srtp_keying_material_t material;
  srtp_session_t *send_session = NULL;
  srtp_session_t *recv_session = NULL;
  uint16_t profile;
  int is_dtls_client;
  int srtp_ready;

  if (!track || !track->ctx) return -1;
  ctx = track->ctx;
  sync_mutex_lock(&ctx->srtp_mutex);
  srtp_ready = ctx->rtcp_session != NULL;
  sync_mutex_unlock(&ctx->srtp_mutex);
  if (!srtp_ready) return 0;

  profile = turbo_dc_peer_get_srtp_keys(ctx->peer, &material);
  is_dtls_client = turbo_dc_peer_is_dtls_server(ctx->peer) ? 0 : 1;
  if (profile == 0 ||
      media_create_track_srtp_sessions(track, profile, is_dtls_client, &material,
                                       &send_session, &recv_session) != 0) {
    return -1;
  }

  sync_mutex_lock(&ctx->srtp_mutex);
  if (!ctx->rtcp_session) {
    sync_mutex_unlock(&ctx->srtp_mutex);
    if (send_session) srtp_session_destroy(send_session);
    if (recv_session) srtp_session_destroy(recv_session);
    return -1;
  }
  track->srtp_send_session = send_session;
  track->srtp_recv_session = recv_session;
  sync_mutex_unlock(&ctx->srtp_mutex);
  return 0;
}

static void on_transport_data(void *user_data, const uint8_t *data, size_t len) {
  turbo_media_context_t *ctx = (turbo_media_context_t *)user_data;

  if (!ctx || !data || len == 0) {
    return;
  }

  turbo_media_feed_data(ctx, data, len);
}

/* =============================================================================
 * Context Functions
 * ============================================================================= */

turbo_media_context_t *turbo_media_create(turbo_dc_peer_t *peer, void *user_data) {
  if (!peer) return NULL;

  turbo_codec_registry_init();

  turbo_media_context_t *ctx = (turbo_media_context_t *)calloc(1, sizeof(turbo_media_context_t));
  if (!ctx) return NULL;

  unsigned char uuid[SALTS_UUID_SIZE];
  if (uuid_v4_generate(uuid) != SALTS_OK ||
      uuid_format(uuid, ctx->cname, sizeof(ctx->cname)) != SALTS_OK) {
    free(ctx);
    return NULL;
  }
  ctx->peer = peer;
  ctx->user_data = user_data;
  ctx->rtcp_interval_ms = 5000; /* Default 5 second RTCP interval */
  sync_mutex_init(&ctx->srtp_mutex);
  sync_cond_init(&ctx->work_drained);
  ctx->srtp_mutex_initialized = 1;

  /* Initialize SRTP library */
  if (srtp_lib_init() != 0) {
    sync_cond_destroy(&ctx->work_drained);
    sync_mutex_destroy(&ctx->srtp_mutex);
    free(ctx);
    return NULL;
  }

  if (turbo_dc_peer_set_transport_data_handler(peer, on_transport_data, ctx) != 0) {
    sync_cond_destroy(&ctx->work_drained);
    sync_mutex_destroy(&ctx->srtp_mutex);
    free(ctx);
    return NULL;
  }
  return ctx;
}

void turbo_media_destroy(turbo_media_context_t *ctx) {
  if (!ctx) return;

  /* Stop new transport callbacks before tearing down track state.
   * PeerConnection destroy can race with DTLS/SCTP/RTCP traffic still in flight. */
  if (ctx->peer) {
    (void)turbo_dc_peer_set_transport_data_handler(ctx->peer, NULL, NULL);
  }

  /* Revoke and drain admitted timer, direct ingress and send work too.
   * The context remains alive until all leases and capture callbacks exit. */
  media_work_quiesce(ctx, NULL);
  while (ctx->track_count > 0)
    media_remove_track(ctx->tracks[ctx->track_count - 1]);

  sync_mutex_lock(&ctx->srtp_mutex);
  if (ctx->rtcp_session) {
    srtp_session_destroy(ctx->rtcp_session);
    ctx->rtcp_session = NULL;
  }
  sync_mutex_unlock(&ctx->srtp_mutex);

  if (ctx->srtp_mutex_initialized) {
    sync_cond_destroy(&ctx->work_drained);
    sync_mutex_destroy(&ctx->srtp_mutex);
  }
  free(ctx);
}

void *turbo_media_get_user_data(turbo_media_context_t *ctx) { return ctx ? ctx->user_data : NULL; }

static int media_setup_srtp(turbo_media_context_t *ctx) {
  if (!ctx || !ctx->peer) return -1;

  srtp_keying_material_t material;
  uint16_t profile;
  int is_dtls_client;
  srtp_session_t *new_rtcp = NULL;
  srtp_session_t *new_send[TURBO_MEDIA_MAX_TRACKS] = {0};
  srtp_session_t *new_recv[TURBO_MEDIA_MAX_TRACKS] = {0};

  profile = turbo_dc_peer_get_srtp_keys(ctx->peer, &material);
  is_dtls_client = turbo_dc_peer_is_dtls_server(ctx->peer) ? 0 : 1;
  if (profile == 0) return -1;

  {
    srtp_session_config_t rtcp_cfg = {
        .is_sender = 1, .is_dtls_client = is_dtls_client, .profile = profile, .keys = &material};
    new_rtcp = srtp_session_create(&rtcp_cfg);
    if (!new_rtcp) goto fail;
  }

  /* SENDRECV needs independent SRTP rollover state in both directions. */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track) continue;

    if (media_create_track_srtp_sessions(track, profile, is_dtls_client, &material,
                                         &new_send[i], &new_recv[i]) != 0)
      goto fail;
  }

  sync_mutex_lock(&ctx->srtp_mutex);
  if (ctx->rtcp_session) srtp_session_destroy(ctx->rtcp_session);
  ctx->rtcp_session = new_rtcp;
  new_rtcp = NULL;
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track) continue;
    if (track->srtp_send_session) srtp_session_destroy(track->srtp_send_session);
    if (track->srtp_recv_session) srtp_session_destroy(track->srtp_recv_session);
    track->srtp_send_session = new_send[i];
    track->srtp_recv_session = new_recv[i];
    rtp_session_reset_rtt(track->rtp_session);
    new_send[i] = NULL;
    new_recv[i] = NULL;
  }
  sync_mutex_unlock(&ctx->srtp_mutex);

  return 0;

fail:
  if (new_rtcp) srtp_session_destroy(new_rtcp);
  for (int i = 0; i < ctx->track_count; i++) {
    if (new_send[i]) srtp_session_destroy(new_send[i]);
    if (new_recv[i]) srtp_session_destroy(new_recv[i]);
  }
  return -1;
}

static int media_setup_srtp_owner(void *context) {
  return media_setup_srtp(context);
}

int turbo_media_setup_srtp(turbo_media_context_t *ctx) {
  return media_run_on_owner(ctx, media_setup_srtp_owner, ctx);
}

/* DTLS owner activation is one admitted registry traversal. It cannot retain
 * an unleased track pointer across an external retirement. */
int turbo_media_activate_receive_tracks(turbo_media_context_t *ctx) {
  if (media_work_enter(ctx) != 0) return -1;
  int result = media_setup_srtp(ctx);
  if (result == 0) {
    for (int i = 0; i < ctx->track_count; ++i) {
      turbo_media_track_t *track = ctx->tracks[i];
      if ((track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) &&
          atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE &&
          media_start_track(track) != 0) {
        result = -1;
        break;
      }
    }
  }
  media_work_leave(ctx);
  return result;
}

void turbo_media_bind_ice_owner(turbo_media_context_t *ctx, turbo_ice_owner_t *owner) {
  ctx->ice_owner = owner;
}

int turbo_media_get_path_rtt(const turbo_media_context_t *ctx, uint32_t *rtt_ms,
    uint32_t *age_ms, uint64_t *generation) {
  if (!ctx || !rtt_ms || !age_ms || !generation) return -1;
  ice_path_rtt_t sample;
  if (turbo_ice_owner_get_path_rtt(ctx->ice_owner, &sample) !=
      TURBO_ICE_PATH_MEASURED) return -1;
  *rtt_ms = sample.rtt_ms;
  *age_ms = sample.age_ms;
  *generation = sample.path_generation;
  return 0;
}

static int media_handle_timers_owner(void *context) {
  turbo_media_context_t *ctx = context;
  if (ctx->timer_running) return 0;
  ctx->timer_running = 1;

  uint64_t now = get_time_ms();
  int next_timer = 1000; /* Default 1 second */

  /* Check if RTCP should be sent */
  if (now - ctx->last_rtcp_time >= ctx->rtcp_interval_ms) {
    send_rtcp_reports(ctx, now);
  }

  /* Send TWCC feedback for receive tracks */
  send_twcc_feedback(ctx, now);

  /* Process jitter buffers for receive tracks */
  process_jitter_buffers(ctx, now);

  ctx->timer_running = 0;
  return next_timer;
}

int turbo_media_handle_timers(turbo_media_context_t *ctx) {
  int result = media_run_on_owner(ctx, media_handle_timers_owner, ctx);
  return result < 0 ? 0 : result;
}

static int media_track_count_owner(void *context) {
  turbo_media_context_t *ctx = context;
  return ctx->track_count;
}

int turbo_media_get_track_count(turbo_media_context_t *ctx) {
  return ctx ? media_run_on_owner(ctx, media_track_count_owner, ctx) : 0;
}

const char *turbo_media_get_cname(const turbo_media_context_t *ctx) {
  return ctx ? ctx->cname : NULL;
}

typedef struct {
  turbo_media_context_t *ctx;
  int index;
  turbo_media_track_t *track;
} media_track_lookup_t;

static int media_track_lookup_owner(void *context) {
  media_track_lookup_t *operation = context;
  if (operation->index < 0 || operation->index >= operation->ctx->track_count)
    return -1;
  operation->track = operation->ctx->tracks[operation->index];
  return 0;
}

turbo_media_track_t *turbo_media_get_track(turbo_media_context_t *ctx, int index) {
  media_track_lookup_t operation = {.ctx = ctx, .index = index};
  return media_run_on_owner(ctx, media_track_lookup_owner, &operation) == 0
      ? operation.track : NULL;
}

/* Reconstruct the report in the outgoing RTP session's SSRC/sequence
 * namespace. Advance both sides of the source anchor by the same elapsed
 * sampling interval. Never pair a relayed RTP tick with local realtime. */
static void media_apply_relay_clock(const turbo_media_track_t *track,
                                    uint64_t now, rtcp_sr_t *sr) {
  if (!track->relaying_rtp) return;
  sr->ntp_sec = 0;
  sr->ntp_frac = 0;
  if (!track->relay_clock.has_sender_ntp) return;
  const uint64_t elapsed = now - track->relay_clock_sent_ms;
  const uint64_t seconds = elapsed / 1000u;
  const uint32_t fractional_ticks = (uint32_t)(
      (elapsed % 1000u) * track->rtp_clock_rate / 1000u);
  const uint64_t offset = (seconds << 32u) +
      ((uint64_t)fractional_ticks << 32u) / track->rtp_clock_rate;
  const uint64_t ntp = track->relay_clock.sender_ntp + offset;
  sr->ntp_sec = (uint32_t)(ntp >> 32u);
  sr->ntp_frac = (uint32_t)ntp;
  sr->rtp_ts = track->relay_clock_timestamp +
      (uint32_t)seconds * track->rtp_clock_rate + fractional_ticks;
}

static int media_append_cname(const turbo_media_context_t *ctx,
                              rtcp_compound_t *rtcp, uint32_t ssrc) {
  const int written = rtcp_sdes_write_cname(rtcp->buffer + rtcp->offset,
      rtcp->buffer_len - rtcp->offset, ssrc, ctx->cname, strlen(ctx->cname));
  if (written < 0) return -1;
  rtcp->offset += (size_t)written;
  return 0;
}

/* Send RTCP reports for all tracks */
static void send_rtcp_reports(turbo_media_context_t *ctx, uint64_t now) {
  uint8_t buf[RTP_MAX_PACKET];

  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track || atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) continue;

    rtcp_compound_t rtcp;
    rtcp_compound_init(&rtcp, buf, sizeof(buf));

    rtcp_sr_t sr = {0};
    if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
      /* Build Sender Report */
      rtp_session_build_sr(track->rtp_session, &sr);
      media_apply_relay_clock(track, now, &sr);

      /* Collect report blocks for what we are receiving */
      rtcp_rr_block_t blocks[31];
      int block_count = 0;
      for (int j = 0; j < ctx->track_count && block_count < 31; j++) {
        turbo_media_track_t *recv_track = ctx->tracks[j];
        if (recv_track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
          if (rtp_session_get_remote_ssrc(recv_track->rtp_session) != 0) {
            rtp_session_build_rr_block(recv_track->rtp_session, 0, &blocks[block_count++]);
          }
        }
      }
      if (rtcp_compound_add_sr(&rtcp, &sr, blocks, block_count) != 0 ||
          media_append_cname(ctx, &rtcp, sr.ssrc) != 0)
        continue;
    } else if (track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
      /* If we only receive, we still send Receiver Reports */
      /* But avoid duplicate RRs if we already sent them with an SR above */
      int already_reported = 0;
      for (int j = 0; j < ctx->track_count; j++) {
        if (ctx->tracks[j]->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
          already_reported = 1;
          break;
        }
      }
      if (already_reported) continue;

      uint32_t reporter_ssrc = rtp_session_get_ssrc(track->rtp_session);
      rtcp_rr_block_t blocks[31];
      int block_count = 0;
      for (int j = 0; j < ctx->track_count && block_count < 31; j++) {
        turbo_media_track_t *recv_track = ctx->tracks[j];
        if (recv_track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
          if (rtp_session_get_remote_ssrc(recv_track->rtp_session) != 0) {
            rtp_session_build_rr_block(recv_track->rtp_session, 0, &blocks[block_count++]);
          }
        }
      }
      if (block_count > 0) {
        if (rtcp_compound_add_rr(&rtcp, reporter_ssrc, blocks, block_count) != 0 ||
            media_append_cname(ctx, &rtcp, reporter_ssrc) != 0)
          continue;

        /* Also send REMB for video */
        if (track->type == TURBO_RTC_MEDIA_TRACK_VIDEO) {
          uint32_t remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
          if (remote_ssrc != 0) {
            rtcp_compound_add_remb(&rtcp, reporter_ssrc, remote_ssrc, 2000000); // 2 Mbps
          }
        }
      }
    }

    size_t len = rtcp_compound_finish(&rtcp);
    if (len > 0) {
      /* Protect and send */
      if (media_srtcp_protect(ctx, buf, &len, sizeof(buf)) < 0) continue;
      if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY)
        rtp_session_record_sent_sr(track->rtp_session, &sr, get_time_ms());
      turbo_dc_peer_send_transport_data(ctx->peer, buf, len);
    }
  }
  ctx->last_rtcp_time = now;
}

/* Process all jitter buffers */
static void process_jitter_buffers(turbo_media_context_t *ctx, uint64_t now) {
  jitter_buffer_t *buffers[TURBO_MEDIA_MAX_TRACKS];
  size_t count = 0;
  for (int i = 0; i < ctx->track_count; ++i) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (track && track->jitter &&
        atomic_load(&track->state) == TURBO_MEDIA_STATE_ACTIVE &&
        (track->direction & TURBO_MEDIA_DIRECTION_RECVONLY))
      buffers[count++] = track->jitter;
  }
  /* Only the media owner establishes groups and retires queued packets.
   * No SDP-only name or local arrival clock supplies an SR anchor. */
  jitter_buffer_synchronize(buffers, count, now);
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track || atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) continue;
    if (!(track->direction & TURBO_MEDIA_DIRECTION_RECVONLY)) continue;

    if (track->jitter) {
      uint8_t payload_data[RTP_MAX_PACKET];
      uint8_t *frame_data = ctx->receive_frame;
      size_t payload_len;
      uint32_t timestamp;
      int marker = 0;

      while (jitter_buffer_get_ex(track->jitter, payload_data, sizeof(payload_data), &payload_len,
                                  &timestamp, &marker, now) == 1) {
        size_t frame_len = payload_len;
        int frame_complete = 1;

        if (track->decoder) {
          turbo_codec_t *decoder = (turbo_codec_t *)track->decoder;
          size_t decoded_cap = media_decoded_frame_capacity(track);
          uint8_t *decoded = (uint8_t *)malloc(decoded_cap);
          size_t decoded_len = decoded_cap;

          if (!decoded) {
            break;
          }

          if (track->type == TURBO_RTC_MEDIA_TRACK_VIDEO && decoder->ops &&
              decoder->ops->depacketize) {
            frame_len = sizeof(ctx->receive_frame);
            frame_complete = 0;
            if (decoder->ops->depacketize(decoder->decoder_ctx, payload_data, payload_len,
                                          frame_data, &frame_len,
                                          &frame_complete) != TURBO_CODEC_OK) {
              free(decoded);
              media_request_keyframe(track);
              continue;
            }

            if (!frame_complete && !marker) {
              free(decoded);
              continue;
            }
            if (marker) {
              frame_complete = 1;
            }
          } else {
            if (payload_len > sizeof(ctx->receive_frame)) {
              free(decoded);
              continue;
            }
            memcpy(frame_data, payload_data, payload_len);
          }

          if (!frame_complete) {
            free(decoded);
            continue;
          }

          if (turbo_codec_decode((turbo_codec_t *)track->decoder, frame_data, frame_len, decoded,
                                 &decoded_len) == TURBO_CODEC_OK) {
            if (track->frame_cb) {
              track->frame_cb(track, decoded, decoded_len, timestamp, track->user_data);
            }
            track->stats.frames_recv++;
          } else if (track->type == TURBO_RTC_MEDIA_TRACK_VIDEO) {
            /* Decoding failed, likely due to packet loss, request keyframe */
            media_request_keyframe(track);
          }
          free(decoded);
        } else {
          /* No decoder, just deliver as is (might be pass-through) */
          if (track->frame_cb) {
            track->frame_cb(track, payload_data, payload_len, timestamp, track->user_data);
          }
          track->stats.frames_recv++;
        }
      }

      /* Eligibility and retry cadence belong to each missing sequence,
       * not a track-wide throttle that delays newly detected gaps. */
      send_nack_for_track(track, ctx, now);
    }
  }
}

/* Send NACK for a specific track */
static void send_nack_for_track(turbo_media_track_t *track, turbo_media_context_t *ctx,
                                uint64_t now) {
  uint16_t missing[16];
  ice_path_rtt_t path;
  /* No selected path is different from a connected but unmeasured
   * path. Do not spend a missing sequence's bounded retry budget
   * during ICE restart/disconnect. Keep its deadline and prior attempts.
   * Standalone media uses its external transport's deadline-only policy. */
  const turbo_ice_path_status_t status = ctx->ice_owner ?
      turbo_ice_owner_get_path_rtt(ctx->ice_owner, &path) :
      TURBO_ICE_PATH_UNMEASURED;
  if (status == TURBO_ICE_PATH_UNAVAILABLE) return;
  /* A measured zero is real; include the initial processing allowance. */
  const uint32_t repair_ms = status == TURBO_ICE_PATH_MEASURED ?
      path.rtt_ms + 5u : 0u;
  const int missing_count = jitter_buffer_get_missing(track->jitter, missing, 16, now, repair_ms);
  if (missing_count == 0) return;
  const uint32_t our_ssrc = rtp_session_get_ssrc(track->rtp_session);
  const uint32_t remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
  if (!remote_ssrc) return;
  uint8_t nack_buf[RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN];
  size_t nack_len = RTP_MAX_PACKET;
  /* Use the existing canonical RFC 4585 encoder for all eligible
   * gaps, including disjoint PID/BLP blocks and sequence wrap. */
  if (nack_build_rtcp(our_ssrc, remote_ssrc, missing, missing_count,
        nack_buf, &nack_len) != 0 ||
      media_srtcp_protect(ctx, nack_buf, &nack_len, sizeof(nack_buf)) < 0)
    return;
  jitter_buffer_record_nack(track->jitter, missing, missing_count, now, repair_ms);
  turbo_dc_peer_send_transport_data(ctx->peer, nack_buf, nack_len);
}

static int media_feed_data(turbo_media_context_t *ctx, const uint8_t *data, size_t len) {
  uint8_t packet_buf[RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN];
  const uint8_t *packet = data;
  size_t packet_len = len;
  uint8_t packet_type;
  int looks_rtcp;

  if (!ctx || !data || len < 4) return -1;
  if (len > sizeof(packet_buf)) return -1;
  packet_type = data[1];
  looks_rtcp = packet_type >= RTCP_SR && packet_type <= RTCP_PSFB;

  if (!looks_rtcp && len < 12) return -1;

  if (looks_rtcp) {
    {
      size_t srtcp_len = len;
      memcpy(packet_buf, data, len);
      if (media_srtcp_unprotect(ctx, packet_buf, &srtcp_len) == 0) {
#if defined(_WIN32) && (defined(_MSC_VER) || defined(__clang__))
        /* Windows can raise SEH here when a bad or racing control packet
         * reaches the RTCP dispatcher. Treat it as a dropped feedback
         * packet instead of taking down the whole media pipeline. */
        __try {
#endif
          int parsed = rtcp_compound_parse(packet_buf, srtcp_len, on_rtcp_packet, ctx);
          if (parsed > 0) {
            return 0;
          }
#if defined(_WIN32) && (defined(_MSC_VER) || defined(__clang__))
        } __except (EXCEPTION_EXECUTE_HANDLER) {
          return 0;
        }
#endif
        return 0;
      }
      return 0;
    }
  }

  rtp_packet_t pkt;
  memset(&pkt, 0, sizeof(pkt));
  pkt.header.version = (uint8_t)((data[0] >> 6) & 0x03);
  pkt.header.payload_type = (uint8_t)(data[1] & 0x7F);
  pkt.header.sequence = (uint16_t)(((uint16_t)data[2] << 8) | data[3]);
  pkt.header.ssrc = read_u32(data + 8);
  if (pkt.header.version != RTP_VERSION) {
    return -1;
  }

  /* Find track for this SSRC */
  turbo_media_track_t *track = NULL;
  turbo_media_track_t *single_recv_track = NULL;
  int recv_track_count = 0;
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *t = ctx->tracks[i];
    if (t && (t->direction & TURBO_MEDIA_DIRECTION_RECVONLY)) {
      single_recv_track = t;
      recv_track_count++;
      uint32_t remote_ssrc = rtp_session_get_remote_ssrc(t->rtp_session);
      if (remote_ssrc != 0) {
        if (pkt.header.ssrc == remote_ssrc) {
          track = t;
          break;
        }
      } else {
        /* First packet, match by payload type as fallback */
        if (pkt.header.payload_type == t->payload_type) {
          track = t;
          /* Don't break yet, specific SSRC match is better */
        }
      }
    }
  }

  if (!track && recv_track_count == 1) {
    track = single_recv_track;
  }

  if (!track) return -1;

  /* WebRTC media is accepted only after SRTP authentication succeeds. */
  {
    size_t srtp_len = len;
    memcpy(packet_buf, data, len);
    if (media_track_srtp_unprotect(track, packet_buf, &srtp_len) != 0) {
      track->stats.packets_lost++;
      return -1;
    }
    packet = packet_buf;
    packet_len = srtp_len;
  }
  if (rtp_packet_parse(&pkt, packet, packet_len) != 0) {
    track->stats.packets_lost++;
    return -1;
  }

  if (rtp_session_recv(track->rtp_session, &pkt) != 0) {
    track->stats.packets_lost++;
    return -1;
  }
  track->stats.packets_recv++;
  track->stats.bytes_recv += pkt.payload_len;

  if (pkt.payload_len == 0) {
    return 0;
  }

  /* Extract TWCC sequence number if present */
  if (track->twcc_receiver && track->transport_cc_ext_id > 0 && pkt.header.extension) {
    uint8_t twcc_data[2];
    uint8_t twcc_len;
    if (rtp_packet_get_extension(&pkt, (uint8_t)track->transport_cc_ext_id, twcc_data, &twcc_len) ==
            0 &&
        twcc_len == 2) {
      uint16_t twcc_seq = ((uint16_t)twcc_data[0] << 8) | twcc_data[1];
      uint64_t arrival_time_us = get_time_ms() * 1000;
      twcc_receiver_register_packet(track->twcc_receiver, twcc_seq, arrival_time_us);
    }
  }

  if (track->rtp_packet_cb) {
    track->rtp_packet_cb(track, packet, packet_len, track->user_data);
  }

  /* Auxiliary RTP payloads such as RFC 4733 telephone-event share the
   audio SSRC but are not encoded media. Raw packet consumers receive them
   above; only the negotiated primary codec enters jitter/decode. */
  if (pkt.header.payload_type != track->payload_type) {
    return 0;
  }

  if (!track->jitter) return -1;

  /* Insert into jitter buffer */
  return jitter_buffer_put(track->jitter, &pkt, get_time_ms());
}

typedef struct {
  turbo_media_context_t *ctx;
  const uint8_t *data;
  size_t len;
} media_receive_operation_t;

static int media_feed_data_owner(void *context) {
  const media_receive_operation_t *operation = context;
  return media_feed_data(operation->ctx, operation->data, operation->len);
}

int turbo_media_feed_data(turbo_media_context_t *ctx, const uint8_t *data, size_t len) {
  media_receive_operation_t operation = {.ctx = ctx, .data = data, .len = len};
  return media_run_on_owner(ctx, media_feed_data_owner, &operation);
}

static void handle_rtcp_pli(turbo_media_context_t *ctx, const rtcp_pli_t *pli) {
  /* Find SENDONLY track by media SSRC */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
      if (rtp_session_get_ssrc(track->rtp_session) == pli->media_ssrc) {
        if (track->encoder) {
          turbo_codec_request_keyframe((turbo_codec_t *)track->encoder);
        }
        break;
      }
    }
  }
}

static void handle_rtcp_fir(turbo_media_context_t *ctx, const rtcp_fir_t *fir) {
  /* Similar to PLI */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
      if (rtp_session_get_ssrc(track->rtp_session) == fir->media_ssrc) {
        if (track->encoder) {
          turbo_codec_request_keyframe((turbo_codec_t *)track->encoder);
        }
        break;
      }
    }
  }
}

static void on_rtcp_packet(int type, const void *data, size_t len, void *user_data) {
  turbo_media_context_t *ctx = (turbo_media_context_t *)user_data;
  const uint8_t *packet = (const uint8_t *)data;

  if (!packet || len < 4) {
    return;
  }

  switch (type) {
  case RTCP_SR: {
    rtcp_sr_t sr;

    size_t body_len = len;
    if (packet[0] & 0x20u) {
      const size_t padding = packet[len - 1u];
      if (!padding || padding > len - 4u) break;
      body_len -= padding;
    }
    if (body_len < 28u + (size_t)(packet[0] & 0x1fu) * 24u) break;

    memset(&sr, 0, sizeof(sr));
    sr.ssrc = read_u32(packet + 4);
    sr.ntp_sec = read_u32(packet + 8);
    sr.ntp_frac = read_u32(packet + 12);
    sr.rtp_ts = read_u32(packet + 16);
    sr.packet_count = read_u32(packet + 20);
    sr.octet_count = read_u32(packet + 24);
    handle_rtcp_sr(ctx, &sr);
    const uint8_t block_count = packet[0] & 0x1fu;
    for (uint8_t i = 0; i < block_count; ++i) {
      rtcp_rr_block_t block;
      parse_rtcp_rr_block(packet + 28u + (size_t)i * 24u, &block);
      handle_rtcp_rr(ctx, &block);
    }
    break;
  }

  case RTCP_SDES: {
    /* SRTCP authentication has already succeeded. An SDES chunk may
     * name any of the negotiated receive SSRCs, not just the first. */
    for (int i = 0; i < ctx->track_count; ++i) {
      turbo_media_track_t *track = ctx->tracks[i];
      if (!(track->direction & TURBO_MEDIA_DIRECTION_RECVONLY))
        continue;
      const uint32_t remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
      uint32_t ssrc;
      const char *cname;
      size_t cname_len;
      if (remote_ssrc &&
          rtcp_sdes_find_cname(packet, len, &remote_ssrc, &ssrc, &cname, &cname_len) == 0) {
        if (track->jitter)
          jitter_buffer_record_cname(track->jitter, ssrc, cname, cname_len);
        if (track->cname_cb)
          track->cname_cb(track, ssrc, cname, cname_len, track->user_data);
      }
    }
    break;
  }

  case RTCP_RR: {
    uint8_t block_count = packet[0] & 0x1F;

    if (len < 8 + ((size_t)block_count * 24u)) {
      break;
    }

    for (uint8_t i = 0; i < block_count; ++i) {
      rtcp_rr_block_t block;
      parse_rtcp_rr_block(packet + 8 + ((size_t)i * 24u), &block);
      handle_rtcp_rr(ctx, &block);
    }
    break;
  }
  case RTCP_RTPFB: {
    uint8_t fmt = packet[0] & 0x1F;
    if (fmt == RTCP_NACK) {
      handle_rtcp_nack(ctx, data, len);
    } else if (fmt == 15) { /* TWCC feedback */
      rtcp_twcc_t *twcc = (rtcp_twcc_t *)calloc(1, sizeof(*twcc));
      if (twcc) {
        if (rtcp_parse_twcc(packet, len, twcc) == 0) {
          handle_rtcp_twcc(ctx, twcc);
        }
        free(twcc);
      }
    }
    break;
  }
  case RTCP_PSFB: {
    handle_rtcp_psfb(ctx, data, len);
    break;
  }
  }
}

/* Handle RTCP Sender Report */
static void handle_rtcp_sr(turbo_media_context_t *ctx, const rtcp_sr_t *sr) {
  /* Find RECVONLY track by sender SSRC */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
      const uint32_t remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
      if (remote_ssrc && remote_ssrc == sr->ssrc) {
        rtp_session_process_sr(track->rtp_session, sr);
        const uint64_t ntp = ((uint64_t)sr->ntp_sec << 32u) | sr->ntp_frac;
        if (track->jitter)
          jitter_buffer_record_sender_report(track->jitter, sr->ssrc, ntp, sr->rtp_ts);
        if (track->sender_report_cb)
          track->sender_report_cb(track, sr->ssrc, ntp, sr->rtp_ts, track->user_data);
        break;
      }
    }
  }
}

/* Handle RTCP Receiver Report */
static void handle_rtcp_rr(turbo_media_context_t *ctx, const rtcp_rr_block_t *block) {
  if (!ctx || !block) {
    return;
  }

  /* Find SENDONLY track by source SSRC */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
      if (rtp_session_get_ssrc(track->rtp_session) == block->ssrc) {
        rtp_session_process_rr(track->rtp_session, block, get_time_ms());
        break;
      }
    }
  }
}

/* Handle RTCP PSFB (Payload-Specific Feedback) */
static void handle_rtcp_psfb(turbo_media_context_t *ctx, const void *data, size_t len) {
  uint8_t fmt = ((const uint8_t *)data)[0] & 0x1F;
  if (fmt == RTCP_PLI) {
    rtcp_pli_t pli;
    pli.sender_ssrc = read_u32((const uint8_t *)data + 4);
    pli.media_ssrc = read_u32((const uint8_t *)data + 8);
    handle_rtcp_pli(ctx, &pli);
  } else if (fmt == RTCP_FIR) {
    rtcp_fir_t fir;
    fir.sender_ssrc = read_u32((const uint8_t *)data + 4);
    fir.media_ssrc = read_u32((const uint8_t *)data + 8);
    handle_rtcp_fir(ctx, &fir);
  } else if (fmt == RTCP_REMB) {
    handle_rtcp_remb(ctx, data, len);
  }
}

/* Handle RTCP REMB (Receiver Estimated Maximum Bitrate) */
static void handle_rtcp_remb(turbo_media_context_t *ctx, const void *data, size_t len) {
  const uint8_t *packet = (const uint8_t *)data;
  uint8_t num_ssrcs;
  uint8_t exp;
  uint32_t mantissa;
  uint32_t bitrate;
  uint64_t bitrate64;
  size_t ssrcs_offset = 20;
  int matched = 0;

  if (!ctx || !packet || len < 24) {
    return;
  }

  if (packet[12] != 'R' || packet[13] != 'E' || packet[14] != 'M' || packet[15] != 'B') {
    return;
  }

  num_ssrcs = packet[16];
  if (num_ssrcs == 0 || len < ssrcs_offset + ((size_t)num_ssrcs * 4U)) {
    return;
  }

  exp = (uint8_t)((packet[17] >> 2) & 0x3FU);
  mantissa =
      (((uint32_t)packet[17] & 0x03U) << 16) | ((uint32_t)packet[18] << 8) | (uint32_t)packet[19];
  bitrate64 = ((uint64_t)mantissa) << exp;
  bitrate = bitrate64 > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)bitrate64;
  if (bitrate == 0) {
    return;
  }

  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    uint32_t track_ssrc;

    if (!track || !(track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) ||
        track->type != TURBO_RTC_MEDIA_TRACK_VIDEO || !track->rtp_session) {
      continue;
    }

    track_ssrc = rtp_session_get_ssrc(track->rtp_session);
    for (uint8_t j = 0; j < num_ssrcs; ++j) {
      uint32_t remb_ssrc = read_u32(packet + ssrcs_offset + ((size_t)j * 4U));
      if (track_ssrc == remb_ssrc) {
        apply_track_target_bitrate(track, bitrate);
        matched = 1;
        break;
      }
    }
  }

  if (!matched && num_ssrcs == 1 && read_u32(packet + ssrcs_offset) == 0) {
    for (int i = 0; i < ctx->track_count; i++) {
      turbo_media_track_t *track = ctx->tracks[i];
      if (track->direction & TURBO_MEDIA_DIRECTION_SENDONLY &&
          track->type == TURBO_RTC_MEDIA_TRACK_VIDEO) {
        apply_track_target_bitrate(track, bitrate);
      }
    }
  }
}

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
static int capture_device_id(capture_type_t type, int device_index, char *device_id,
                             size_t device_id_len) {
  device_id[0] = '\0';
  if (device_index < 0) {
    return 0;
  }

#ifdef _WIN32
  snprintf(device_id, device_id_len, "%d", device_index);
  return 0;
#else
  capture_device_t devices[SALTS_CAPTURE_MAX_DEVICES];
  int count;

  if (type == SALTS_CAPTURE_TYPE_AUDIO) {
    count = capture_list_audio_devices(devices, SALTS_CAPTURE_MAX_DEVICES);
  } else {
    count = capture_list_video_devices(devices, SALTS_CAPTURE_MAX_DEVICES);
  }
  if (count <= device_index) {
    return -1;
  }

  strncpy(device_id, devices[device_index].id, device_id_len - 1);
  device_id[device_id_len - 1] = '\0';
  return 0;
#endif
}

static int capture_find_native_i420_mode(
    video_device_t *device,
    int width,
    int height,
    int framerate,
    video_native_mode_t *selected_mode) {
  video_native_mode_t modes[MEDIA_MAX_NATIVE_VIDEO_MODES];
  size_t mode_count = 0;

  if (!device || !selected_mode || width <= 0 || height <= 0 || framerate <= 0) return -1;
  if (video_device_list_modes(device, modes, MEDIA_MAX_NATIVE_VIDEO_MODES,
                                    &mode_count) != SALTS_CAPTURE_OK ||
      mode_count == 0) {
    return -1;
  }

  for (size_t i = 0; i < mode_count; ++i) {
    const video_native_mode_t *mode = &modes[i];
    if (mode->format == SALTS_VIDEO_CAPTURE_FORMAT_I420 &&
        mode->width == width && mode->height == height &&
        (uint64_t)mode->framerate_numerator ==
            (uint64_t)(uint32_t)framerate * mode->framerate_denominator) {
      *selected_mode = *mode;
      return 0;
    }
  }
  return -1;
}

/* =============================================================================
 * Audio Capture Callbacks
 * ============================================================================= */

static void on_audio_captured(capture_t *capture, const uint8_t *samples, size_t len,
                              uint64_t timestamp, void *user_data) {
  turbo_media_track_t *track = (turbo_media_track_t *)user_data;
  turbo_speech_audio_frame_t speech_frame;
  turbo_recognition_audio_frame_t recognition_frame;
  if (!track || !atomic_load(&track->capture_running) ||
      media_work_enter(track->ctx) != 0) return;
  if (!atomic_load(&track->capture_running) ||
      atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) {
    media_work_leave(track->ctx);
    return;
  }

  if (track->asr) {
    speech_frame.data = samples;
    speech_frame.len = len;
    speech_frame.format.sample_rate = track->config.audio.sample_rate;
    speech_frame.format.channels = track->config.audio.channels;
    speech_frame.format.bits_per_sample = 16;
    speech_frame.timestamp_us = timestamp;
    (void)turbo_asr_write_frame(track->asr, &speech_frame);
  }

  if (track->voice_detector || track->voice_fingerprint) {
    recognition_frame.data = samples;
    recognition_frame.len = len;
    recognition_frame.format.sample_rate = track->config.audio.sample_rate;
    recognition_frame.format.channels = track->config.audio.channels;
    recognition_frame.format.sample_format = TURBO_RECOGNITION_AUDIO_S16;
    recognition_frame.timestamp_us = timestamp;
    if (track->voice_detector) {
      (void)turbo_voice_detector_write(track->voice_detector, &recognition_frame);
    }
    if (track->voice_fingerprint) {
      (void)turbo_fingerprint_extractor_write_audio(track->voice_fingerprint,
                                                    &recognition_frame);
    }
  }

  /* Capture clocks are microseconds; RTP pacing is owned by the track. */
  (void)media_send_captured_frame(track, samples, len);
  media_work_leave(track->ctx);
}

static void on_video_captured(capture_t *capture, const uint8_t *frame, size_t len, int width,
                              int height, uint64_t timestamp, void *user_data) {
  turbo_media_track_t *track = (turbo_media_track_t *)user_data;
  if (!track || !atomic_load(&track->capture_running) ||
      media_work_enter(track->ctx) != 0) return;
  if (!atomic_load(&track->capture_running) ||
      atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) {
    media_work_leave(track->ctx);
    return;
  }

  (void)timestamp;
  (void)width;
  (void)height;

  /* Capture clocks are microseconds; RTP pacing is owned by the track. */
  (void)media_send_captured_frame(track, frame, len);
  media_work_leave(track->ctx);
}
#endif

/* =============================================================================
 * Track Functions
 * ============================================================================= */

static turbo_media_track_t *media_prepare_track(turbo_media_context_t *ctx,
    const turbo_media_track_config_t *config) {
  int audio_rtp_clock_rate = 0;
  if (!ctx || !config) return NULL;
  if (config->type != TURBO_RTC_MEDIA_TRACK_AUDIO && config->type != TURBO_RTC_MEDIA_TRACK_VIDEO)
    return NULL;
  if (config->direction < TURBO_MEDIA_DIRECTION_SENDONLY ||
      config->direction > TURBO_MEDIA_DIRECTION_SENDRECV)
    return NULL;

  if (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    const char *codec_name = media_audio_codec_name(config->codec);
    turbo_audio_codec_config_t codec_config = {
        .sample_rate = config->audio.sample_rate,
        .channels = config->audio.channels,
        .bitrate = config->audio.bitrate,
        .frame_size_ms = config->audio.frame_size_ms,
        .enable_fec = config->audio.enable_fec,
        .enable_dtx = config->audio.enable_dtx,
        .complexity = 5,
    };
    if (!codec_name ||
        turbo_codec_validate_audio_config(codec_name, &codec_config) !=
            TURBO_CODEC_OK) {
      return NULL;
    }
    audio_rtp_clock_rate = turbo_codec_audio_rtp_clock_rate(codec_name);
    if (audio_rtp_clock_rate <= 0) {
      return NULL;
    }
  }

  turbo_media_track_t *track = (turbo_media_track_t *)calloc(1, sizeof(turbo_media_track_t));
  if (!track) return NULL;

  track->ctx = ctx;
  track->type = config->type;
  track->direction = config->direction;
  track->codec_type = config->codec;
  track->payload_type = (uint8_t)config->codec;
  atomic_init(&track->state, TURBO_MEDIA_STATE_IDLE);
#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  atomic_init(&track->capture_running, 0);
#endif

  /* Copy config */
  if (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    memcpy(&track->config.audio, &config->audio, sizeof(turbo_audio_config_t));
  } else {
    memcpy(&track->config.video, &config->video, sizeof(turbo_video_config_t));
  }

  /* Create RTP session */
  rtp_session_config_t rtp_cfg = {.ssrc = 0, /* Will be generated */
                                  .payload_type = track->payload_type,
                                  .clock_rate = (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO)
                                                    ? audio_rtp_clock_rate
                                                    : RTP_CLOCK_VIDEO,
                                  .is_audio = (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO)};
  track->rtp_session = rtp_session_create(&rtp_cfg);
  if (!track->rtp_session) goto fail;
  track->rtp_clock_rate = rtp_cfg.clock_rate;

  /* Create TWCC tracker for send tracks */
  if (config->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
    track->twcc_tracker = twcc_tracker_create();
    if (!track->twcc_tracker) goto fail;
    apply_track_target_bitrate(track, media_default_track_bitrate(config->type, config));
  }

  /* Create TWCC receiver for receive tracks */
  if (config->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
    uint32_t ssrc = rtp_session_get_ssrc(track->rtp_session);
    track->twcc_receiver = twcc_receiver_create(ssrc);
    if (!track->twcc_receiver) goto fail;
    track->last_twcc_feedback_time = get_time_ms();
  }

  /* Create history for send tracks */
  if (config->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
    track->history = rtp_history_create(128, RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN);
    if (!track->history) goto fail;
  }

  /* Create jitter buffer for receive tracks */
  if (config->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
    uint32_t delay =
        config->jitter_buffer_ms ? config->jitter_buffer_ms : TURBO_MEDIA_JITTER_DEFAULT;
    track->jitter = jitter_buffer_create(rtp_cfg.clock_rate, delay, 2048);
    if (!track->jitter) goto fail;
  }

  if (media_setup_new_track_srtp_if_ready(track) != 0) goto fail;

  return track;

fail:
  turbo_media_discard_prepared_track(track);
  return NULL;
}

static void media_commit_prepared_track(turbo_media_track_t *track) {
  turbo_media_context_t *ctx = track->ctx;
  ctx->tracks[ctx->track_count++] = track;
}

typedef struct {
  turbo_media_context_t *ctx;
  const turbo_media_track_config_t *config;
  int publish;
  turbo_media_track_t *track;
} media_track_create_operation_t;

static int media_create_track_owner(void *context) {
  media_track_create_operation_t *operation = context;
  if (operation->publish &&
      operation->ctx->track_count >= TURBO_MEDIA_MAX_TRACKS)
    return -1;
  operation->track = media_prepare_track(operation->ctx, operation->config);
  if (!operation->track) return -1;
  if (operation->publish) media_commit_prepared_track(operation->track);
  return 0;
}

/* Ordinary addition and detached SDP preparation share the allocator and
 * observe SRTP readiness on the DataChannel owner. */
turbo_media_track_t *turbo_media_prepare_track(turbo_media_context_t *ctx,
    const turbo_media_track_config_t *config) {
  media_track_create_operation_t operation = {.ctx = ctx, .config = config};
  return media_run_on_owner(ctx, media_create_track_owner, &operation) == 0
      ? operation.track : NULL;
}

turbo_media_track_t *turbo_media_add_track(turbo_media_context_t *ctx,
    const turbo_media_track_config_t *config) {
  media_track_create_operation_t operation = {
    .ctx = ctx, .config = config, .publish = 1
  };
  return media_run_on_owner(ctx, media_create_track_owner, &operation) == 0
      ? operation.track : NULL;
}

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
turbo_media_track_t *turbo_media_add_screen_track(turbo_media_context_t *ctx, int screen_index,
                                                  int fps) {
  turbo_media_track_config_t config = {.type = TURBO_RTC_MEDIA_TRACK_VIDEO,
                                       .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
                                       .codec = TURBO_CODEC_VP8,
                                       .video = {.width = 1920,
                                                 .height = 1080,
                                                 .framerate = fps > 0 ? fps : 30,
                                                 .bitrate = 2000000,
                                                 .keyframe_interval = 60},
                                       .jitter_buffer_ms = 0};

  turbo_media_track_t *track = turbo_media_add_track(ctx, &config);
  if (track) {
    turbo_capture_config_t cap_cfg = {
        .type = TURBO_MEDIA_CAPTURE_SCREEN, .device_index = screen_index, .video = config.video};
    if (turbo_media_track_set_capture(track, &cap_cfg) != 0) {
      turbo_media_remove_track(track);
      return NULL;
    }
  }
  return track;
}

turbo_media_track_t *turbo_media_add_audio_track(turbo_media_context_t *ctx, int device_index) {
  turbo_media_track_config_t config = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
      .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
      .codec = TURBO_CODEC_OPUS,
      .audio = {.sample_rate = 48000, .channels = 2, .bitrate = 64000, .frame_size_ms = 20}};

  turbo_media_track_t *track = turbo_media_add_track(ctx, &config);
  if (track) {
    turbo_capture_config_t cap_cfg = {.type = TURBO_MEDIA_CAPTURE_MICROPHONE,
                                      .device_index = device_index,
                                      .audio = config.audio};
    if (turbo_media_track_set_capture(track, &cap_cfg) != 0) {
      turbo_media_remove_track(track);
      return NULL;
    }
  }
  return track;
}

turbo_media_track_t *turbo_media_add_video_track(turbo_media_context_t *ctx, int device_index) {
  turbo_media_track_config_t config = {.type = TURBO_RTC_MEDIA_TRACK_VIDEO,
                                       .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
                                       .codec = TURBO_CODEC_VP8,
                                       .video = {.width = 1280,
                                                 .height = 720,
                                                 .framerate = 30,
                                                 .bitrate = 2000000,
                                                 .keyframe_interval = 60}};

  turbo_media_track_t *track = turbo_media_add_track(ctx, &config);
  if (track) {
    turbo_capture_config_t cap_cfg = {
        .type = TURBO_MEDIA_CAPTURE_CAMERA, .device_index = device_index, .video = config.video};
    if (turbo_media_track_set_capture(track, &cap_cfg) != 0) {
      turbo_media_remove_track(track);
      return NULL;
    }
  }
  return track;
}
#endif

void turbo_media_remove_track(turbo_media_track_t *track) {
  if (!track) return;
  turbo_media_context_t *ctx = track->ctx;
  media_work_quiesce(ctx, track);
  media_remove_track(track);
  media_work_resume(ctx);
}

static void media_remove_track(turbo_media_track_t *track) {
  media_stop_track(track);

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  /* This path runs only after the external control owner drains work.
   * Detached SDP tracks never own a device. */
  if (track->capture) {
    capture_destroy((capture_t *)track->capture);
    track->capture = NULL;
  }
#endif

  /* Remove from context */
  turbo_media_context_t *ctx = track->ctx;
  for (int i = 0; i < ctx->track_count; i++) {
    if (ctx->tracks[i] == track) {
      /* Shift remaining tracks */
      for (int j = i; j < ctx->track_count - 1; j++) {
        ctx->tracks[j] = ctx->tracks[j + 1];
      }
      ctx->tracks[--ctx->track_count] = NULL;
      break;
    }
  }

  turbo_media_discard_prepared_track(track);
}

/* Shared release for unpublished tracks and stopped, detached live tracks. */
void turbo_media_discard_prepared_track(turbo_media_track_t *track) {
  turbo_media_context_t *ctx = track->ctx;
  if (track->rtp_session) {
    rtp_session_destroy(track->rtp_session);
  }
  if (track->jitter) {
    jitter_buffer_destroy(track->jitter);
  }
  sync_mutex_lock(&ctx->srtp_mutex);
  if (track->srtp_send_session) {
    srtp_session_destroy(track->srtp_send_session);
    track->srtp_send_session = NULL;
  }
  if (track->srtp_recv_session) {
    srtp_session_destroy(track->srtp_recv_session);
    track->srtp_recv_session = NULL;
  }
  sync_mutex_unlock(&ctx->srtp_mutex);
  if (track->twcc_tracker) {
    twcc_tracker_destroy(track->twcc_tracker);
  }
  if (track->twcc_receiver) {
    twcc_receiver_destroy(track->twcc_receiver);
  }
  if (track->history) {
    rtp_history_destroy(track->history);
  }
  free(track);
}

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
int turbo_media_track_set_capture(turbo_media_track_t *track,
                                  const turbo_capture_config_t *config) {
  if (!track || !config ||
      turbo_dc_peer_is_on_owner(track->ctx->peer) ||
      !(track->direction & TURBO_MEDIA_DIRECTION_SENDONLY))
    return -1;
  const turbo_media_state_t state = atomic_load(&track->state);
  if (state != TURBO_MEDIA_STATE_IDLE && state != TURBO_MEDIA_STATE_STOPPED)
    return -1;
  if (config->type == TURBO_MEDIA_CAPTURE_MICROPHONE) {
    if (track->type != TURBO_RTC_MEDIA_TRACK_AUDIO) return -1;
  } else if (config->type == TURBO_MEDIA_CAPTURE_CAMERA ||
             config->type == TURBO_MEDIA_CAPTURE_SCREEN) {
    if (track->type != TURBO_RTC_MEDIA_TRACK_VIDEO) return -1;
  } else {
    return -1;
  }

  /* Only the external control owner replaces a stopped device. Its
   * callbacks cannot enter media work while capture_running is false. */
  if (track->capture) {
    capture_destroy((capture_t *)track->capture);
    track->capture = NULL;
  }

  if (config->type == TURBO_MEDIA_CAPTURE_MICROPHONE) {
    char device_id[128];
    audio_capture_config_t audio_cfg = {.sample_rate = config->audio.sample_rate,
                                              .channels = config->audio.channels,
                                              .bits_per_sample = 16, /* Standard for Opus input */
                                              .frame_size_ms = config->audio.frame_size_ms};

    if (capture_device_id(SALTS_CAPTURE_TYPE_AUDIO, config->device_index, device_id,
                          sizeof(device_id)) != 0) {
      return -1;
    }

    track->capture = audio_capture_create(device_id[0] ? device_id : NULL, &audio_cfg);
    if (!track->capture) return -1;

    audio_capture_set_callback((capture_t *)track->capture, on_audio_captured, track);
    return 0;
  }

  if (config->type == TURBO_MEDIA_CAPTURE_CAMERA) {
    char device_id[128];
    video_device_t *device = NULL;
    video_native_mode_t native_mode;
    capture_t *capture = NULL;

    if (capture_device_id(SALTS_CAPTURE_TYPE_VIDEO, config->device_index, device_id,
                          sizeof(device_id)) != 0) {
      return -1;
    }

    if (video_device_open(device_id[0] ? device_id : NULL,
                                &device) != SALTS_CAPTURE_OK) {
      return -1;
    }
    if (capture_find_native_i420_mode(device, config->video.width,
                                      config->video.height,
                                      config->video.framerate,
                                      &native_mode) != 0) {
      video_device_close(device);
      return -1;
    }

    if (video_device_create_capture(device, &native_mode, &capture) !=
        SALTS_CAPTURE_OK) {
      video_device_close(device);
      return -1;
    }
    video_device_close(device);
    track->capture = capture;

    video_capture_set_callback((capture_t *)track->capture, on_video_captured, track);
    return 0;
  }

  if (config->type == TURBO_MEDIA_CAPTURE_SCREEN) {
    screen_capture_config_t screen_cfg = {.monitor_index = config->device_index,
                                                .framerate = config->video.framerate,
                                                .capture_cursor = 1,
                                                .capture_audio = 0};

    track->capture = screen_capture_create(&screen_cfg);
    if (!track->capture) return -1;

    screen_capture_set_callback((capture_t *)track->capture, on_video_captured, track);
    return 0;
  }

  return -1;
}
#endif

int turbo_media_track_attach_asr(turbo_media_track_t *track, turbo_asr_t *asr) {
  turbo_speech_audio_format_t asr_format;
  if (!track || !asr || track->type != TURBO_RTC_MEDIA_TRACK_AUDIO) return -1;
  if (atomic_load(&track->state) != TURBO_MEDIA_STATE_IDLE && atomic_load(&track->state) != TURBO_MEDIA_STATE_STOPPED) {
    return -1;
  }
  if (track->asr && track->asr != asr) return -1;
  if (turbo_asr_get_state(asr) != TURBO_SPEECH_STATE_RUNNING) return -1;
  if (turbo_asr_get_audio_format(asr, &asr_format) != TURBO_SPEECH_OK) return -1;
  if (asr_format.sample_rate != track->config.audio.sample_rate ||
      asr_format.channels != track->config.audio.channels || asr_format.bits_per_sample != 16) {
    return -1;
  }
  track->asr = asr;
  return 0;
}

int turbo_media_track_detach_asr(turbo_media_track_t *track, turbo_asr_t *asr) {
  if (!track || !asr || track->asr != asr) return -1;
  if (atomic_load(&track->state) != TURBO_MEDIA_STATE_IDLE && atomic_load(&track->state) != TURBO_MEDIA_STATE_STOPPED) {
    return -1;
  }
  track->asr = NULL;
  return 0;
}

static int track_voice_format_matches(const turbo_media_track_t *track,
                                      const turbo_recognition_audio_format_t *format) {
  return format->sample_rate == track->config.audio.sample_rate &&
         format->channels == track->config.audio.channels &&
         format->sample_format == TURBO_RECOGNITION_AUDIO_S16;
}

static int track_is_quiescent_audio(const turbo_media_track_t *track) {
  return track && track->type == TURBO_RTC_MEDIA_TRACK_AUDIO &&
         (atomic_load(&track->state) == TURBO_MEDIA_STATE_IDLE || atomic_load(&track->state) == TURBO_MEDIA_STATE_STOPPED);
}

int turbo_media_track_attach_voice_detector(turbo_media_track_t *track,
                                            turbo_voice_detector_t *detector) {
  turbo_recognition_audio_format_t format;
  if (!track_is_quiescent_audio(track) || !detector) return -1;
  if (track->voice_detector && track->voice_detector != detector) return -1;
  if (turbo_voice_detector_get_state(detector) != TURBO_RECOGNITION_STATE_RUNNING ||
      turbo_voice_detector_get_audio_format(detector, &format) != TURBO_RECOGNITION_OK ||
      !track_voice_format_matches(track, &format)) {
    return -1;
  }
  track->voice_detector = detector;
  return 0;
}

int turbo_media_track_detach_voice_detector(turbo_media_track_t *track,
                                            turbo_voice_detector_t *detector) {
  if (!track_is_quiescent_audio(track) || !detector || track->voice_detector != detector) return -1;
  track->voice_detector = NULL;
  return 0;
}

int turbo_media_track_attach_voice_fingerprint(turbo_media_track_t *track,
                                               turbo_fingerprint_extractor_t *extractor) {
  turbo_recognition_audio_format_t format;
  if (!track_is_quiescent_audio(track) || !extractor) return -1;
  if (track->voice_fingerprint && track->voice_fingerprint != extractor) return -1;
  if (turbo_fingerprint_extractor_get_state(extractor) != TURBO_RECOGNITION_STATE_RUNNING ||
      turbo_fingerprint_extractor_get_domain(extractor) != TURBO_FINGERPRINT_VOICE ||
      turbo_fingerprint_extractor_get_audio_format(extractor, &format) != TURBO_RECOGNITION_OK ||
      !track_voice_format_matches(track, &format)) {
    return -1;
  }
  track->voice_fingerprint = extractor;
  return 0;
}

int turbo_media_track_detach_voice_fingerprint(turbo_media_track_t *track,
                                               turbo_fingerprint_extractor_t *extractor) {
  if (!track_is_quiescent_audio(track) || !extractor || track->voice_fingerprint != extractor) {
    return -1;
  }
  track->voice_fingerprint = NULL;
  return 0;
}

typedef enum {
  MEDIA_TRACK_USER_DATA,
  MEDIA_TRACK_FRAME_CB,
  MEDIA_TRACK_STATE_CB,
  MEDIA_TRACK_KEYFRAME_CB,
  MEDIA_TRACK_RTP_CB,
  MEDIA_TRACK_SR_CB,
  MEDIA_TRACK_CNAME_CB,
  MEDIA_TRACK_PAYLOAD_TYPE,
  MEDIA_TRACK_REMOTE_SSRC,
  MEDIA_TRACK_TRANSPORT_CC
} media_track_field_t;

typedef union {
  void * user_data;
  turbo_rtc_media_frame_cb frame_cb;
  turbo_media_state_cb state_cb;
  turbo_media_keyframe_cb keyframe_cb;
  turbo_media_rtp_packet_cb rtp_cb;
  turbo_media_sender_report_cb sr_cb;
  turbo_media_cname_cb cname_cb;
  uint8_t payload_type;
  uint32_t remote_ssrc;
  int transport_cc;
} media_track_value_t;

typedef struct {
  turbo_media_track_t *track;
  media_track_field_t field;
  int read;
  media_track_value_t value;
} media_track_field_operation_t;

/* Shared owner-only mutations: also used by the infallible SDP commit. */
static void media_set_payload_type(turbo_media_track_t *track, uint8_t value) {
  track->payload_type = value;
  rtp_session_set_payload_type(track->rtp_session, value);
}

static void media_set_remote_ssrc(turbo_media_track_t *track, uint32_t value) {
  if (track->jitter && rtp_session_get_remote_ssrc(track->rtp_session) != value)
    jitter_buffer_reset(track->jitter);
  rtp_session_set_remote_ssrc(track->rtp_session, value);
}

static void media_set_transport_cc(turbo_media_track_t *track, int value) {
  track->transport_cc_ext_id = (value >= 1 && value <= 14) ? value : 0;
}

static int media_track_field_owner(void *context) {
  media_track_field_operation_t *operation = context;
  turbo_media_track_t *track = operation->track;
  switch (operation->field) {
  case MEDIA_TRACK_USER_DATA:
    if (operation->read) operation->value.user_data = track->user_data;
    else track->user_data = operation->value.user_data;
    break;
  case MEDIA_TRACK_FRAME_CB:
    track->frame_cb = operation->value.frame_cb;
    break;
  case MEDIA_TRACK_STATE_CB:
    track->state_cb = operation->value.state_cb;
    break;
  case MEDIA_TRACK_KEYFRAME_CB:
    track->keyframe_cb = operation->value.keyframe_cb;
    break;
  case MEDIA_TRACK_RTP_CB:
    track->rtp_packet_cb = operation->value.rtp_cb;
    break;
  case MEDIA_TRACK_SR_CB:
    track->sender_report_cb = operation->value.sr_cb;
    break;
  case MEDIA_TRACK_CNAME_CB:
    track->cname_cb = operation->value.cname_cb;
    break;
  case MEDIA_TRACK_PAYLOAD_TYPE:
    if (operation->read) operation->value.payload_type = track->payload_type;
    else media_set_payload_type(track, operation->value.payload_type);
    break;
  case MEDIA_TRACK_REMOTE_SSRC:
    if (operation->read) operation->value.remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
    else media_set_remote_ssrc(track, operation->value.remote_ssrc);
    break;
  case MEDIA_TRACK_TRANSPORT_CC:
    if (operation->read) operation->value.transport_cc = track->transport_cc_ext_id;
    else media_set_transport_cc(track, operation->value.transport_cc);
    break;
  }
  return 0;
}

static int media_track_field(turbo_media_track_t *track, media_track_field_t field,
    int read, media_track_value_t *value) {
  if (!track) return -1;
  media_track_field_operation_t operation = {
    .track = track, .field = field, .read = read, .value = *value
  };
  int result = media_run_on_owner(track->ctx, media_track_field_owner, &operation);
  if (result == 0 && read) *value = operation.value;
  return result;
}

/* The enclosing DTLS commit owns this operation. No new lease, dispatch,
 * allocation or application callback is needed at publication. */
int turbo_media_publish_remote_track(turbo_media_track_t *track, uint8_t payload_type,
    int transport_cc_ext_id, uint32_t remote_ssrc, int prepared, int notify) {
  media_set_payload_type(track, payload_type);
  media_set_transport_cc(track, transport_cc_ext_id);
  if (remote_ssrc) media_set_remote_ssrc(track, remote_ssrc);
  if (prepared) media_commit_prepared_track(track);
  if (!notify || track->remote_notified) return 0;
  track->remote_notified = 1;
  return 1;
}

void turbo_media_track_set_user_data(turbo_media_track_t *track, void * user_data) {
  media_track_value_t value = {.user_data = user_data};
  (void)media_track_field(track, MEDIA_TRACK_USER_DATA, 0, &value);
}

void turbo_media_track_on_frame(turbo_media_track_t *track, turbo_rtc_media_frame_cb cb) {
  media_track_value_t value = {.frame_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_FRAME_CB, 0, &value);
}

void turbo_media_track_on_state(turbo_media_track_t *track, turbo_media_state_cb cb) {
  media_track_value_t value = {.state_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_STATE_CB, 0, &value);
}

void turbo_media_track_on_keyframe_request(turbo_media_track_t *track, turbo_media_keyframe_cb cb) {
  media_track_value_t value = {.keyframe_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_KEYFRAME_CB, 0, &value);
}

void turbo_media_track_on_rtp_packet(turbo_media_track_t *track, turbo_media_rtp_packet_cb cb) {
  media_track_value_t value = {.rtp_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_RTP_CB, 0, &value);
}

void turbo_media_track_on_sender_report(turbo_media_track_t *track, turbo_media_sender_report_cb cb) {
  media_track_value_t value = {.sr_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_SR_CB, 0, &value);
}

void turbo_media_track_on_cname(turbo_media_track_t *track, turbo_media_cname_cb cb) {
  media_track_value_t value = {.cname_cb = cb};
  (void)media_track_field(track, MEDIA_TRACK_CNAME_CB, 0, &value);
}

void * turbo_media_track_get_user_data(turbo_media_track_t *track) {
  media_track_value_t value = {0};
  return media_track_field(track, MEDIA_TRACK_USER_DATA, 1, &value) == 0
      ? value.user_data : NULL;
}

int turbo_media_track_start(turbo_media_track_t *track) {
  if (!track || media_work_enter(track->ctx) != 0) return -1;
  turbo_media_context_t *ctx = track->ctx;
  int result;
#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  int started_capture = 0;
  if (track->capture && !atomic_load(&track->capture_running)) {
    /* Never start a device from the transport owner: capture APIs may
     * wait for a producer callback. That callback may submit to this owner.
     * Keep delivery disabled until the owner has activated the codecs. */
    if (turbo_dc_peer_is_on_owner(ctx->peer) ||
        capture_start((capture_t *)track->capture) != 0) {
      media_work_leave(ctx);
      return -1;
    }
    started_capture = 1;
  }
#endif
  result = turbo_dc_peer_run_on_owner(ctx->peer, media_start_track, track);
#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  if (started_capture) {
    if (result == 0)
      atomic_store(&track->capture_running, 1);
    else
      capture_stop((capture_t *)track->capture);
  }
#endif
  media_work_leave(ctx);
  return result;
}

static void media_release_codecs(turbo_media_track_t *track) {
  if (track->encoder) {
    turbo_codec_destroy((turbo_codec_t *)track->encoder);
    track->encoder = NULL;
  }
  if (track->decoder) {
    turbo_codec_destroy((turbo_codec_t *)track->decoder);
    track->decoder = NULL;
  }
}

/* Canonical codec activation, including DTLS-driven receive activation.
 * This owner operation never starts a microphone, camera or screen. */
static int media_start_track(void *context) {
  turbo_media_track_t *track = context;
  const turbo_media_state_t state = atomic_load(&track->state);
  if (state == TURBO_MEDIA_STATE_ACTIVE) return 0;
  if (state != TURBO_MEDIA_STATE_IDLE && state != TURBO_MEDIA_STATE_STOPPED)
    return -1;

  atomic_store(&track->state, TURBO_MEDIA_STATE_STARTING);

  if (((track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) && init_encoder(track) != 0) ||
      ((track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) && init_decoder(track) != 0)) {
    media_release_codecs(track);
    atomic_store(&track->state, TURBO_MEDIA_STATE_ERROR);
    return -1;
  }

  atomic_store(&track->state, TURBO_MEDIA_STATE_ACTIVE);

  if ((track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) &&
      track->type == TURBO_RTC_MEDIA_TRACK_VIDEO && track->encoder) {
    turbo_codec_request_keyframe((turbo_codec_t *)track->encoder);
  }

  if (track->state_cb) {
    track->state_cb(track, atomic_load(&track->state), track->user_data);
  }

  return 0;
}

/* Initialize encoder for send-only track */
static int init_encoder(turbo_media_track_t *track) {
  const char *codec_name;

  if (track->encoder) return 0;

  if (track->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    turbo_audio_codec_config_t cfg = {.sample_rate = track->config.audio.sample_rate,
                                      .channels = track->config.audio.channels,
                                      .bitrate = track->config.audio.bitrate,
                                      .frame_size_ms = track->config.audio.frame_size_ms,
                                      .enable_fec = track->config.audio.enable_fec,
                                      .enable_dtx = track->config.audio.enable_dtx,
                                      .complexity = 5};
    codec_name = media_audio_codec_name(track->codec_type);
    if (!codec_name) {
      return -1;
    }
    track->encoder = turbo_codec_create_encoder(codec_name, &cfg);
  } else if (track->type == TURBO_RTC_MEDIA_TRACK_VIDEO) {
    turbo_video_codec_config_t cfg = {.width = track->config.video.width,
                                      .height = track->config.video.height,
                                      .framerate = track->config.video.framerate,
                                      .bitrate = track->config.video.bitrate,
                                      .keyframe_interval = track->config.video.keyframe_interval,
                                      .threads = 0,
                                      .quality = 30};
    codec_name = media_video_codec_name(track->codec_type);
    if (!codec_name) {
      return -1;
    }
    track->encoder = turbo_codec_create_encoder(codec_name, &cfg);
  }

  return track->encoder ? 0 : -1;
}

/* Initialize decoder for recv-only track */
static int init_decoder(turbo_media_track_t *track) {
  const char *codec_name = NULL;

  if (track->decoder) return 0;

  if (track->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    turbo_audio_codec_config_t cfg = {
        .sample_rate = track->config.audio.sample_rate,
        .channels = track->config.audio.channels,
        .bitrate = track->config.audio.bitrate,
        .frame_size_ms = track->config.audio.frame_size_ms,
        .enable_fec = track->config.audio.enable_fec,
        .enable_dtx = track->config.audio.enable_dtx,
        .complexity = 5};
    codec_name = media_audio_codec_name(track->codec_type);
    if (!codec_name) {
      return -1;
    }
    track->decoder = turbo_codec_create_decoder(codec_name, &cfg);
  } else if (track->type == TURBO_RTC_MEDIA_TRACK_VIDEO) {
    turbo_video_codec_config_t cfg = {.width = track->config.video.width,
                                      .height = track->config.video.height};
    codec_name = media_video_codec_name(track->codec_type);
    if (!codec_name) {
      return -1;
    }
    track->decoder = turbo_codec_create_decoder(codec_name, &cfg);
  }

  return track->decoder ? 0 : -1;
}

void turbo_media_track_stop(turbo_media_track_t *track) {
  if (!track) return;
  turbo_media_context_t *ctx = track->ctx;
  media_work_quiesce(ctx, track);
  media_stop_track(track);
  media_work_resume(ctx);
}

static void media_stop_track(turbo_media_track_t *track) {
  if (atomic_load(&track->state) == TURBO_MEDIA_STATE_STOPPED) return;

  atomic_store(&track->state, TURBO_MEDIA_STATE_STOPPING);

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
  /* Admission is closed and all admitted work is drained. Revoke capture
   * delivery before joining its producer, outside the DataChannel owner. */
  if (atomic_exchange(&track->capture_running, 0))
    capture_stop((capture_t *)track->capture);
#endif

  /* Exclusive ownership has transferred to the quiescent control owner. */
  media_release_codecs(track);

  if (track->jitter) jitter_buffer_reset(track->jitter);
  /* Partial track construction may not own an RTP session yet. */
  if (track->rtp_session) rtp_session_reset_rtt(track->rtp_session);
  atomic_store(&track->state, TURBO_MEDIA_STATE_STOPPED);

  if (track->state_cb) {
    track->state_cb(track, atomic_load(&track->state), track->user_data);
  }
}

int turbo_media_track_send_frame(turbo_media_track_t *track, const uint8_t *data, size_t len,
                                 uint64_t timestamp) {
  if (!track || !data) return -1;
  media_send_operation_t operation = {
    .track = track, .kind = MEDIA_SEND_FRAME, .data = data, .len = len,
    .timestamp = timestamp
  };
  return media_run_on_owner(track->ctx, media_send_owner, &operation);
}

static int media_send_frame(turbo_media_track_t *track, const uint8_t *data, size_t len,
                            uint64_t timestamp) {
  if (!track || !data) return -1;
  if (atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) return -1;
  if (!(track->direction & TURBO_MEDIA_DIRECTION_SENDONLY)) return -1;

  if (track->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    size_t frame_bytes;
    size_t frame_samples;
    size_t expected_len;

    if (track->config.audio.sample_rate <= 0 ||
        track->config.audio.channels <= 0 ||
        track->config.audio.frame_size_ms <= 0) {
      return -1;
    }
    frame_bytes =
        (size_t)track->config.audio.channels * sizeof(int16_t);
    frame_samples =
        (size_t)track->config.audio.sample_rate *
        (size_t)track->config.audio.frame_size_ms / 1000u;
    expected_len = frame_samples * frame_bytes;
    if (frame_samples == 0u || expected_len == 0u || len != expected_len) {
      return -1;
    }
  }

  if (!track->encoder || !track->rtp_session) return -1;

  turbo_codec_t *codec = (turbo_codec_t *)track->encoder;
  uint8_t *encoded = track->ctx->send_frame;
  size_t encoded_len = sizeof(track->ctx->send_frame);
  turbo_encoded_frame_t info;
  turbo_rtp_fragment_t fragments[TURBO_CODEC_MAX_PACKETS];
  int fragment_count = 0;
  uint64_t send_time_us = get_time_ms() * 1000;

  if (turbo_codec_encode(codec, data, len, encoded, &encoded_len, &info) != TURBO_CODEC_OK) {
    return -1;
  }

  memset(fragments, 0, sizeof(fragments));
  if (codec->ops && codec->ops->packetize) {
    fragment_count = codec->ops->packetize(codec->encoder_ctx, &info, fragments,
                                           TURBO_CODEC_MAX_PACKETS, MEDIA_RTP_PAYLOAD_MTU);
    if (fragment_count < 0) {
      return -1;
    }
  }

  if (fragment_count == 0) {
    fragments[0].data = encoded;
    fragments[0].len = encoded_len;
    fragments[0].marker = 1;
    fragments[0].fragment_start = 1;
    fragments[0].fragment_end = 1;
    fragment_count = 1;
  }

  for (int i = 0; i < fragment_count; i++) {
    uint8_t rtp_buf[RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN];
    rtp_packet_t pkt;
    int rtp_len;
    if (timestamp != 0) {
      rtp_len =
          rtp_session_send_with_timestamp(track->rtp_session, fragments[i].data, fragments[i].len,
                                          fragments[i].marker || fragments[i].fragment_end,
                                          (uint32_t)timestamp, &pkt, rtp_buf, sizeof(rtp_buf));
    } else {
      rtp_len = rtp_session_send(track->rtp_session, fragments[i].data, fragments[i].len,
                                 fragments[i].marker || fragments[i].fragment_end, &pkt, rtp_buf,
                                 sizeof(rtp_buf));
    }
    if (rtp_len <= 0) {
      continue;
    }

    if (track->twcc_tracker && track->transport_cc_ext_id > 0) {
      uint16_t twcc_seq =
          twcc_tracker_register_packet(track->twcc_tracker, (size_t)rtp_len + 8, send_time_us);
      uint8_t twcc_data[2];
      twcc_data[0] = (uint8_t)(twcc_seq >> 8);
      twcc_data[1] = (uint8_t)(twcc_seq & 0xFF);
      if (rtp_packet_add_extension(&pkt, (uint8_t)track->transport_cc_ext_id, twcc_data,
                                   sizeof(twcc_data)) == 0) {
        rtp_len = rtp_packet_serialize(&pkt, rtp_buf, sizeof(rtp_buf));
        if (rtp_len <= 0) {
          continue;
        }
      }
    }

    {
      size_t srtp_len = (size_t)rtp_len;
      int protect_result = media_track_srtp_protect(track, rtp_buf, &srtp_len, sizeof(rtp_buf));
      if (protect_result < 0) return -1;
      if (protect_result == 0) {
        rtp_len = (int)srtp_len;
      }
    }

    if (track->history) {
      rtp_history_put(track->history, pkt.header.sequence, rtp_buf, (size_t)rtp_len);
    }

    turbo_dc_peer_send_transport_data(track->ctx->peer, rtp_buf, (size_t)rtp_len);
    track->relaying_rtp = 0;

    track->stats.packets_sent++;
    track->stats.bytes_sent += rtp_len;
  }

  if (track->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
    uint32_t samples =
        (uint32_t)(track->config.audio.sample_rate * track->config.audio.frame_size_ms / 1000);
    rtp_session_advance_timestamp(track->rtp_session, samples);
  } else {
    uint32_t ticks =
        (uint32_t)(RTP_CLOCK_VIDEO /
                   (track->config.video.framerate > 0 ? track->config.video.framerate : 30));
    if (ticks == 0) {
      ticks = RTP_CLOCK_VIDEO / 30;
    }
    rtp_session_advance_timestamp(track->rtp_session, ticks);
  }

  track->stats.frames_sent++;

  return 0;
}

static int media_send_speech_frame(turbo_media_track_t *track,
                                   const turbo_speech_audio_frame_t *frame) {
  size_t bytes_per_frame;
  size_t expected_samples;
  size_t expected_bytes;
  if (!track || !frame || !frame->data || frame->len == 0 ||
      track->type != TURBO_RTC_MEDIA_TRACK_AUDIO) {
    return -1;
  }
  if (frame->format.sample_rate != track->config.audio.sample_rate ||
      frame->format.channels != track->config.audio.channels ||
      frame->format.bits_per_sample != 16) {
    return -1;
  }
  bytes_per_frame = (size_t)frame->format.channels * sizeof(int16_t);
  expected_samples =
      (size_t)track->config.audio.sample_rate * (size_t)track->config.audio.frame_size_ms / 1000U;
  expected_bytes = expected_samples * bytes_per_frame;
  if (expected_samples == 0 || frame->len != expected_bytes) return -1;
  return media_send_frame(track, frame->data, frame->len, 0);
}

int turbo_media_track_send_speech_frame(turbo_media_track_t *track,
                                        const turbo_speech_audio_frame_t *frame) {
  if (!track || !frame) return -1;
  media_send_operation_t operation = {
    .track = track, .kind = MEDIA_SEND_SPEECH, .speech = frame
  };
  return media_run_on_owner(track->ctx, media_send_owner, &operation);
}

static int media_send_rtp_packet(turbo_media_track_t *track, const uint8_t *packet,
    size_t len, const turbo_media_rtp_sender_clock_t *source_clock) {
  rtp_packet_t incoming;
  rtp_packet_t outgoing;
  uint8_t rtp_buf[RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN];
  int rtp_len;

  if (!track || !packet) return -1;
  if (atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE) return -1;
  if (!(track->direction & TURBO_MEDIA_DIRECTION_SENDONLY)) return -1;
  if (!track->ctx || !track->ctx->peer || !track->rtp_session) return -1;

  memset(&incoming, 0, sizeof(incoming));
  if (rtp_packet_parse(&incoming, packet, len) != 0) {
    return -1;
  }

  rtp_len = rtp_session_send_with_timestamp(
      track->rtp_session, incoming.payload, incoming.payload_len, incoming.header.marker,
      incoming.header.timestamp, &outgoing, rtp_buf, sizeof(rtp_buf));
  if (rtp_len <= 0) {
    return -1;
  }

  /* Raw RTP forwarding must retain the negotiated dynamic payload type.
   rtp_session_send_with_timestamp() supplies sequence/SSRC but otherwise
   defaults to the track's primary codec payload type. */
  outgoing.header.payload_type = incoming.header.payload_type;
  rtp_buf[1] = (uint8_t)((rtp_buf[1] & 0x80u) |
                         (incoming.header.payload_type & 0x7fu));

  {
    size_t srtp_len = (size_t)rtp_len;
    int protect_result = media_track_srtp_protect(track, rtp_buf, &srtp_len, sizeof(rtp_buf));
    if (protect_result < 0) {
      return -1;
    }
    if (protect_result == 0) {
      rtp_len = (int)srtp_len;
    }
  }

  if (track->history) {
    rtp_history_put(track->history, outgoing.header.sequence, rtp_buf, (size_t)rtp_len);
  }

  turbo_dc_peer_send_transport_data(track->ctx->peer, rtp_buf, (size_t)rtp_len);
  track->relaying_rtp = source_clock != NULL;
  if (source_clock) {
    track->relay_clock = *source_clock;
    track->relay_clock_timestamp = outgoing.header.timestamp;
    track->relay_clock_sent_ms = get_time_ms();
  }
  track->stats.packets_sent++;
  track->stats.bytes_sent += (uint64_t)rtp_len;

  return 0;
}

int turbo_media_track_send_rtp_packet(turbo_media_track_t *track, const uint8_t *packet,
    size_t len, const turbo_media_rtp_sender_clock_t *source_clock) {
  if (!track || !packet) return -1;
  media_send_operation_t operation = {
    .track = track, .kind = MEDIA_SEND_RTP, .data = packet, .len = len,
    .source_clock = source_clock
  };
  return media_run_on_owner(track->ctx, media_send_owner, &operation);
}

static int media_request_keyframe_owner(void *context) {
  media_request_keyframe(context);
  return 0;
}

void turbo_media_track_request_keyframe(turbo_media_track_t *track) {
  if (track)
    (void)media_run_on_owner(track->ctx, media_request_keyframe_owner, track);
}

static void media_request_keyframe(turbo_media_track_t *track) {
  if (!track || !track->ctx) return;
  if (track->direction & TURBO_MEDIA_DIRECTION_RECVONLY) {
    /* We are receiving, send PLI to the remote sender */
    uint8_t buf[RTP_MAX_PACKET];
    rtcp_compound_t rtcp;
    rtcp_compound_init(&rtcp, buf, sizeof(buf));

    uint32_t our_ssrc = 0;
    /* Find any SENDONLY track to use its SSRC as reporter */
    for (int i = 0; i < track->ctx->track_count; i++) {
      if (track->ctx->tracks[i]->direction & TURBO_MEDIA_DIRECTION_SENDONLY) {
        our_ssrc = rtp_session_get_ssrc(track->ctx->tracks[i]->rtp_session);
        break;
      }
    }

    uint32_t remote_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
    if (remote_ssrc != 0) {
      rtcp_compound_add_pli(&rtcp, our_ssrc, remote_ssrc);
      size_t len = rtcp_compound_finish(&rtcp);

      /* Protect and send */
      if (media_srtcp_protect(track->ctx, buf, &len, sizeof(buf)) < 0) return;
      turbo_dc_peer_send_transport_data(track->ctx->peer, buf, len);
    }
  } else {
    /* We are sending, if someone requested a keyframe from us, handled in RTCP parsing */
  }
}

typedef struct {
  turbo_media_track_t *track;
  turbo_media_stats_t *stats;
} media_stats_operation_t;

static int media_get_stats_owner(void *context) {
  const media_stats_operation_t *operation = context;
  const turbo_media_track_t *track = operation->track;
  *operation->stats = track->stats;
  operation->stats->rtt_ms = rtp_session_get_rtt_ms(track->rtp_session, get_time_ms());
  return 0;
}

void turbo_media_track_get_stats(turbo_media_track_t *track, turbo_media_stats_t *stats) {
  if (!track || !stats) return;
  media_stats_operation_t operation = {.track = track, .stats = stats};
  (void)media_run_on_owner(track->ctx, media_get_stats_owner, &operation);
}

turbo_media_state_t turbo_media_track_get_state(turbo_media_track_t *track) {
  return track ? (turbo_media_state_t)atomic_load(&track->state) : TURBO_MEDIA_STATE_IDLE;
}

turbo_rtc_media_track_type_t turbo_media_track_get_type(turbo_media_track_t *track) {
  return track ? track->type : TURBO_RTC_MEDIA_TRACK_AUDIO;
}

turbo_media_direction_t turbo_media_track_get_direction(turbo_media_track_t *track) {
  return track ? track->direction : TURBO_MEDIA_DIRECTION_SENDRECV;
}

turbo_codec_type_t turbo_media_track_get_codec(turbo_media_track_t *track) {
  return track ? track->codec_type : TURBO_CODEC_OPUS;
}

uint8_t turbo_media_track_get_payload_type(turbo_media_track_t *track) {
  media_track_value_t value = {0};
  return media_track_field(track, MEDIA_TRACK_PAYLOAD_TYPE, 1, &value) == 0
      ? value.payload_type : 0;
}

void turbo_media_track_set_payload_type(turbo_media_track_t *track, uint8_t payload_type) {
  media_track_value_t value = {.payload_type = payload_type};
  (void)media_track_field(track, MEDIA_TRACK_PAYLOAD_TYPE, 0, &value);
}

uint32_t turbo_media_track_get_ssrc(turbo_media_track_t *track) {
  return track && track->rtp_session ? rtp_session_get_ssrc(track->rtp_session) : 0;
}

uint32_t turbo_media_track_get_remote_ssrc(turbo_media_track_t *track) {
  media_track_value_t value = {0};
  return media_track_field(track, MEDIA_TRACK_REMOTE_SSRC, 1, &value) == 0
      ? value.remote_ssrc : 0;
}

void turbo_media_track_set_remote_ssrc(turbo_media_track_t *track, uint32_t ssrc) {
  media_track_value_t value = {.remote_ssrc = ssrc};
  (void)media_track_field(track, MEDIA_TRACK_REMOTE_SSRC, 0, &value);
}

typedef enum {
  MEDIA_PLAYOUT_SYNCHRONIZED,
  MEDIA_PLAYOUT_PHASE,
  MEDIA_PLAYOUT_RATE
} media_playout_query_t;

typedef struct {
  const turbo_media_track_t *track;
  media_playout_query_t query;
  union {
    int64_t *phase;
    double *rate;
  } output;
} media_playout_operation_t;

static int media_observe_playout_owner(void *context) {
  const media_playout_operation_t *operation = context;
  const turbo_media_track_t *track = operation->track;
  if (!track->jitter || atomic_load(&track->state) != TURBO_MEDIA_STATE_ACTIVE)
    return -1;
  if (operation->query == MEDIA_PLAYOUT_RATE) {
    if (!(track->direction & TURBO_MEDIA_DIRECTION_RECVONLY)) return -1;
    return jitter_buffer_sender_rate_error_ppm(track->jitter, operation->output.rate);
  }
  const int synchronized = track->jitter->sync_members >= 2u;
  if (operation->query == MEDIA_PLAYOUT_SYNCHRONIZED) return synchronized;
  if (!synchronized) return -1;
  return jitter_buffer_playout_phase_error_ms(track->jitter, operation->output.phase);
}

int turbo_media_track_playout_synchronized(const turbo_media_track_t *track) {
  if (!track) return 0;
  media_playout_operation_t operation = {
    .track = track, .query = MEDIA_PLAYOUT_SYNCHRONIZED
  };
  return media_run_on_owner(track->ctx, media_observe_playout_owner, &operation) > 0;
}

int turbo_media_track_playout_phase_error_ms(const turbo_media_track_t *track,
    int64_t *error_ms) {
  if (!track || !error_ms) return -1;
  media_playout_operation_t operation = {
    .track = track, .query = MEDIA_PLAYOUT_PHASE, .output.phase = error_ms
  };
  return media_run_on_owner(track->ctx, media_observe_playout_owner, &operation);
}

int turbo_media_track_sender_rate_error_ppm(const turbo_media_track_t *track,
    double *ppm) {
  if (!track || !ppm) return -1;
  media_playout_operation_t operation = {
    .track = track, .query = MEDIA_PLAYOUT_RATE, .output.rate = ppm
  };
  return media_run_on_owner(track->ctx, media_observe_playout_owner, &operation);
}

void turbo_media_track_set_transport_cc_ext_id(turbo_media_track_t *track, int ext_id) {
  media_track_value_t value = {.transport_cc = ext_id};
  (void)media_track_field(track, MEDIA_TRACK_TRANSPORT_CC, 0, &value);
}

int turbo_media_track_get_transport_cc_ext_id(turbo_media_track_t *track) {
  media_track_value_t value = {0};
  return media_track_field(track, MEDIA_TRACK_TRANSPORT_CC, 1, &value) == 0
      ? value.transport_cc : 0;
}

#if defined(TURBO_MEDIA_PRODUCT_CLIENT)
/* =============================================================================
 * Client Device Enumeration
 * ============================================================================= */

int turbo_media_list_audio_inputs(turbo_media_device_t *devices, int max_count) {
  capture_device_t cap_devices[SALTS_CAPTURE_MAX_DEVICES];
  int count = capture_list_audio_devices(
      cap_devices, max_count < SALTS_CAPTURE_MAX_DEVICES ? max_count : SALTS_CAPTURE_MAX_DEVICES);
  if (count < 0) return 0;

  for (int i = 0; i < count; i++) {
    devices[i].index = cap_devices[i].index;
    strncpy(devices[i].name, cap_devices[i].name, sizeof(devices[i].name) - 1);
    strncpy(devices[i].id, cap_devices[i].id, sizeof(devices[i].id) - 1);
    devices[i].is_default = cap_devices[i].is_default;
  }
  return count;
}

int turbo_media_list_video_inputs(turbo_media_device_t *devices, int max_count) {
  capture_device_t cap_devices[SALTS_CAPTURE_MAX_DEVICES];
  int count = capture_list_video_devices(
      cap_devices, max_count < SALTS_CAPTURE_MAX_DEVICES ? max_count : SALTS_CAPTURE_MAX_DEVICES);
  if (count < 0) return 0;

  for (int i = 0; i < count; i++) {
    devices[i].index = cap_devices[i].index;
    strncpy(devices[i].name, cap_devices[i].name, sizeof(devices[i].name) - 1);
    strncpy(devices[i].id, cap_devices[i].id, sizeof(devices[i].id) - 1);
    devices[i].is_default = cap_devices[i].is_default;
  }
  return count;
}

int turbo_media_list_screens(turbo_media_device_t *devices, int max_count) {
  capture_device_t cap_devices[SALTS_CAPTURE_MAX_DEVICES];
  int count = capture_list_screens(
      cap_devices, max_count < SALTS_CAPTURE_MAX_DEVICES ? max_count : SALTS_CAPTURE_MAX_DEVICES);
  if (count < 0) return 0;

  for (int i = 0; i < count; i++) {
    devices[i].index = cap_devices[i].index;
    strncpy(devices[i].name, cap_devices[i].name, sizeof(devices[i].name) - 1);
    strncpy(devices[i].id, cap_devices[i].id, sizeof(devices[i].id) - 1);
    devices[i].is_default = cap_devices[i].is_default;
  }
  return count;
}
#endif

/* Handle incoming RTCP NACK (retransmission request) */
static void handle_rtcp_nack(turbo_media_context_t *ctx, const void *data, size_t len) {
  uint32_t sender_ssrc = 0;
  uint32_t media_ssrc = 0;
  uint16_t seq_nums[64];
  int seq_count = 0;

  if (!ctx || !data || len < 16) return;
  if (nack_parse_rtcp((const uint8_t *)data, len, &sender_ssrc, &media_ssrc, seq_nums, &seq_count,
                      (int)(sizeof(seq_nums) / sizeof(seq_nums[0]))) != 0) {
    return;
  }
  if (seq_count <= 0) {
    return;
  }

  /* Find matching track */
  turbo_media_track_t *track = NULL;
  for (int i = 0; i < ctx->track_count; i++) {
    if (ctx->tracks[i] && (ctx->tracks[i]->direction & TURBO_MEDIA_DIRECTION_SENDONLY)) {
      if (rtp_session_get_ssrc(ctx->tracks[i]->rtp_session) == media_ssrc) {
        track = ctx->tracks[i];
        break;
      }
    }
  }

  if (!track || !track->history) return;

  uint8_t rtp_buf[RTP_MAX_PACKET + SRTP_MAX_TRAILER_LEN];
  size_t rtp_len;

  for (int i = 0; i < seq_count; i++) {
    rtp_len = sizeof(rtp_buf);
    if (rtp_history_get(track->history, seq_nums[i], rtp_buf, &rtp_len, sizeof(rtp_buf)) == 0) {
      turbo_dc_peer_send_transport_data(ctx->peer, rtp_buf, rtp_len);
    }
  }
}

/* =============================================================================
 * TWCC Functions
 * ============================================================================= */

/* Handle incoming TWCC feedback (sender side) */
static void handle_rtcp_twcc(turbo_media_context_t *ctx, const rtcp_twcc_t *twcc) {
  if (!ctx || !twcc) return;

  /* Find track by media SSRC */
  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track || !track->twcc_tracker) continue;

    if ((track->direction & TURBO_MEDIA_DIRECTION_SENDONLY) &&
        rtp_session_get_ssrc(track->rtp_session) == twcc->media_ssrc) {

      /* Process feedback and get bandwidth estimation */
      twcc_bwe_result_t bwe;
      if (twcc_tracker_process_feedback(track->twcc_tracker, twcc, &bwe) == 0) {
        apply_track_target_bitrate(track, bwe.target_bitrate_bps);

        /* Update stats */
        track->stats.bitrate_bps = bwe.estimated_bw_bps;
        track->stats.fraction_lost = bwe.packet_loss_ratio;
      }
      break;
    }
  }
}

/* Send TWCC feedback (receiver side) */
static void send_twcc_feedback(turbo_media_context_t *ctx, uint64_t now) {
  if (!ctx) return;

  for (int i = 0; i < ctx->track_count; i++) {
    turbo_media_track_t *track = ctx->tracks[i];
    if (!track || !track->twcc_receiver) continue;

    /* Check if it's time to send feedback (every 100ms) */
    if (now - track->last_twcc_feedback_time < 100) continue;

    /* Generate TWCC feedback */
    rtcp_twcc_t *twcc = (rtcp_twcc_t *)calloc(1, sizeof(*twcc));
    int result;

    if (!twcc) {
      continue;
    }
    result = twcc_receiver_generate_feedback(track->twcc_receiver, twcc);

    if (result == 1) {
      /* Set media SSRC to remote sender's SSRC */
      twcc->media_ssrc = rtp_session_get_remote_ssrc(track->rtp_session);
      if (twcc->media_ssrc == 0) {
        free(twcc);
        continue;
      }

      /* Build RTCP compound packet with TWCC */
      uint8_t buf[RTP_MAX_PACKET];
      rtcp_compound_t rtcp;
      rtcp_compound_init(&rtcp, buf, sizeof(buf));

      /* Add TWCC feedback */
      rtcp_compound_add_twcc(&rtcp, twcc);

      size_t len = rtcp_compound_finish(&rtcp);

      if (len > 0) {
        /* WebRTC media feedback must never leave the process without SRTCP. */
        {
          size_t srtcp_len = len;
          int protect_result = media_srtcp_protect(ctx, buf, &srtcp_len, sizeof(buf));
          if (protect_result < 0) {
            track->last_twcc_feedback_time = now;
            free(twcc);
            continue;
          }
          if (protect_result == 0) {
            len = srtcp_len;
          }
        }

        /* Send over ICE transport */
        turbo_dc_peer_send_transport_data(ctx->peer, buf, len);
      }

      track->last_twcc_feedback_time = now;
    }
    free(twcc);
  }
}
