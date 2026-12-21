#include "tinytest.h"
#include "turbo_datachannel.h"
#include "turbo_media_engine.h"
#include "turbo_peer_connection.h"
#include "turbo_rtp.h"
#include <threads/threads.h>
#include <core/clock.h>
#include <stdatomic.h>

enum {
  TEST_TOO_MANY_ICE_SERVERS = 5,
  TEST_SDP_BUFFER_SIZE = 8192,
  TEST_ICE_CREDENTIAL_SIZE = 128,
  TEST_PEER_PUMP_ITERATIONS = 128,
  TEST_PEER_PUMP_INTERVAL_MS = 1
};

#define TEST_SHA256_FINGERPRINT \
  "00:01:02:03:04:05:06:07:08:09:0A:0B:0C:0D:0E:0F:" \
  "10:11:12:13:14:15:16:17:18:19:1A:1B:1C:1D:1E:1F"

#define TEST_PEER_SDP_PREFIX \
  "v=0\r\n" \
  "o=- 1 1 IN IP4 127.0.0.1\r\n" \
  "s=-\r\n" \
  "t=0 0\r\n" \
  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n" \
  "c=IN IP4 0.0.0.0\r\n" \
  "a=mid:0\r\n" \
  "a=ice-ufrag:test\r\n" \
  "a=ice-pwd:test-remote-password-123\r\n"

typedef struct {
  int call_count;
  turbo_peer_state_t last_state;
  atomic_uint candidate_count;
  atomic_uint candidate_rejected;
} test_peer_state_context_t;

typedef struct {
  int call_count;
  turbo_media_track_t *last_track;
  int first_visible_track_count;
  int rejected_retirements;
  const char *offer;
  int rejected_control_reentry;
} test_remote_track_context_t;

static void on_test_peer_state(turbo_peer_connection_t *peer,
                               turbo_peer_state_t state,
                               void *user_data) {
  test_peer_state_context_t *context =
      (test_peer_state_context_t *)user_data;
  (void)peer;

  context->call_count++;
  context->last_state = state;
}

/* Real host-candidate notification can run on the ICE owner rather than
 * DataChannel. It must not synchronously retire either borrowed object. */
static void on_test_ice_candidate(turbo_peer_connection_t *peer,
    const char *candidate, void *user_data) {
  test_peer_state_context_t *context = user_data;
  turbo_media_context_t *media = turbo_peer_connection_get_media_context(peer);
  if (candidate && media &&
      turbo_peer_connection_destroy(peer) == -1 &&
      turbo_media_destroy(media) == -1)
    atomic_fetch_add_explicit(&context->candidate_rejected, 1u, memory_order_relaxed);
  atomic_fetch_add_explicit(&context->candidate_count, 1u, memory_order_release);
}

static void on_test_remote_track(turbo_peer_connection_t *peer,
                                 turbo_media_track_t *track,
                                 void *user_data) {
  test_remote_track_context_t *context =
      (test_remote_track_context_t *)user_data;
  if (!context->call_count)
    context->first_visible_track_count = turbo_media_get_track_count(
        turbo_peer_connection_get_media_context(peer));
  turbo_media_context_t *media = turbo_peer_connection_get_media_context(peer);
  if (turbo_media_track_stop(track) == -1 &&
      turbo_media_remove_track(track) == -1 &&
      turbo_media_destroy(media) == -1 &&
      turbo_peer_connection_destroy(peer) == -1)
    ++context->rejected_retirements;
  if (context->offer) {
    char output[TEST_SDP_BUFFER_SIZE];
    static const char fragment[] =
        "m=video 9 UDP/TLS/RTP/SAVPF 120\r\na=mid:video-main\r\n"
        "a=end-of-candidates\r\n";
    const turbo_media_track_config_t config = {
        .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
        .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
        .codec = TURBO_CODEC_PCMU,
        .audio = {.sample_rate = 8000, .channels = 1, .frame_size_ms = 20}};
    if (turbo_media_add_track(media, &config) == NULL &&
        turbo_peer_connection_add_track_ex(peer, &config) == NULL &&
        turbo_peer_connection_set_remote_description(peer, "offer", context->offer) == -1 &&
        turbo_peer_connection_create_offer(peer, output, sizeof(output)) == -1 &&
        turbo_peer_connection_create_answer(peer, output, sizeof(output)) == -1 &&
        turbo_peer_connection_restart_ice(peer) == -1 &&
        turbo_peer_connection_add_ice_candidate(peer,
            "candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host") == -1 &&
        turbo_peer_connection_apply_remote_ice_sdpfrag(peer, fragment,
            sizeof(fragment) - 1u) == TURBO_ICE_SDPFRAG_REJECTED &&
        turbo_peer_connection_create_local_ice_sdpfrag(peer, output, sizeof(output)) == -1 &&
        turbo_peer_connection_poll(peer) == -1) {
      turbo_media_track_set_user_data(track, context);
      if (turbo_media_track_get_user_data(track) == context)
        ++context->rejected_control_reentry;
    }
  }
  context->call_count++;
  context->last_track = track;
}

static int copy_sdp_attribute(const char *sdp, const char *prefix,
                              char *value, size_t value_size) {
  const char *start;
  const char *end;
  size_t length;

  if (!sdp || !prefix || !value || value_size == 0) return -1;
  start = strstr(sdp, prefix);
  if (!start) return -1;
  start += strlen(prefix);
  end = strstr(start, "\r\n");
  if (!end) return -1;
  length = (size_t)(end - start);
  if (length == 0 || length >= value_size) return -1;
  memcpy(value, start, length);
  value[length] = '\0';
  return 0;
}

static void count_transport_send(void *transport, const void *data, size_t len) {
  int *send_count = (int *)transport;
  (void)data;
  (void)len;
  (*send_count)++;
}

/* An executing DataChannel command must observe the pre-publication
 * registry and metadata even while a control caller is trying to change them. */
typedef struct {
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;
  turbo_media_track_t *first;
  const turbo_media_track_config_t *config;
  turbo_media_track_t *added;
  atomic_int owner_entered;
  atomic_int release_owner;
  atomic_int control_entered;
  atomic_int control_done;
  int owner_result;
  int observed_count;
  uint8_t observed_payload;
  uint32_t observed_ssrc;
  int original_payload;
} media_registry_owner_test_t;

static int observe_blocked_registry(void *context) {
  media_registry_owner_test_t *test = context;
  atomic_store_explicit(&test->owner_entered, 1, memory_order_release);
  while (!atomic_load_explicit(&test->release_owner, memory_order_acquire))
    sleep_ms(1);
  test->observed_count = turbo_media_get_track_count(test->media);
  test->observed_payload = turbo_media_track_get_payload_type(test->first);
  test->observed_ssrc = turbo_media_track_get_remote_ssrc(test->first);
  return 0;
}

static void run_blocked_registry_owner(void *context) {
  media_registry_owner_test_t *test = context;
  test->owner_result = turbo_dc_peer_run_on_owner(test->peer,
      observe_blocked_registry, test);
}

static void update_registry_control(void *context) {
  media_registry_owner_test_t *test = context;
  atomic_store_explicit(&test->control_entered, 1, memory_order_release);
  turbo_media_track_set_payload_type(test->first, 112);
  turbo_media_track_set_remote_ssrc(test->first, UINT32_C(0x12345678));
  turbo_media_track_set_transport_cc_ext_id(test->first, 5);
  turbo_media_track_set_user_data(test->first, test->media);
  test->added = turbo_media_add_track(test->media, test->config);
  atomic_store_explicit(&test->control_done, 1, memory_order_release);
}

static int qualify_registry_owner(turbo_dc_peer_t *peer, turbo_media_context_t *media,
    turbo_media_track_t *track, const turbo_media_track_config_t *config) {
  media_registry_owner_test_t test = {
    .peer = peer, .media = media, .first = track, .config = config,
    .owner_result = -1, .original_payload = turbo_media_track_get_payload_type(track)
  };
  atomic_init(&test.owner_entered, 0);
  atomic_init(&test.release_owner, 0);
  atomic_init(&test.control_entered, 0);
  atomic_init(&test.control_done, 0);
  sync_thread_t owner_thread, control_thread;
  if (sync_thread_create(&owner_thread, run_blocked_registry_owner, &test) != 0)
    return -1;
  int control_started = 0, held = 0, result = -1;
  uint64_t deadline = monotonic_ms() + 3000u;
  while (!atomic_load_explicit(&test.owner_entered, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  if (!atomic_load_explicit(&test.owner_entered, memory_order_acquire)) goto done;
  if (sync_thread_create(&control_thread, update_registry_control, &test) != 0)
    goto done;
  control_started = 1;
  deadline = monotonic_ms() + 3000u;
  while (!atomic_load_explicit(&test.control_entered, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  if (!atomic_load_explicit(&test.control_entered, memory_order_acquire)) goto done;
  deadline = monotonic_ms() + 30u;
  while (!atomic_load_explicit(&test.control_done, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  held = !atomic_load_explicit(&test.control_done, memory_order_acquire);
done:
  atomic_store_explicit(&test.release_owner, 1, memory_order_release);
  sync_thread_join(&owner_thread);
  sync_thread_destroy(&owner_thread);
  if (control_started) {
    sync_thread_join(&control_thread);
    sync_thread_destroy(&control_thread);
  }
  if (held && test.owner_result == 0 && test.observed_count == 1 &&
      test.observed_payload == test.original_payload && test.observed_ssrc == 0 &&
      test.added && turbo_media_get_track_count(media) == 2 &&
      turbo_media_get_track(media, 1) == test.added &&
      turbo_media_track_get_payload_type(track) == 112 &&
      turbo_media_track_get_remote_ssrc(track) == UINT32_C(0x12345678) &&
      turbo_media_track_get_transport_cc_ext_id(track) == 5 &&
      turbo_media_track_get_user_data(track) == media)
    result = 0;
  if (test.added) turbo_media_remove_track(test.added);
  if (turbo_media_get_track_count(media) != 1 || turbo_media_get_track(media, 0) != track)
    result = -1;
  return result;
}

typedef struct {
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;
  unsigned active_count;
  unsigned stopped_count;
  unsigned rejected_retirements;
  int wrong_owner;
} media_codec_lifecycle_test_t;

static void on_codec_lifecycle_state(turbo_media_track_t *track,
    turbo_media_state_t state, void *context) {
  media_codec_lifecycle_test_t *test = context;
  if (turbo_media_track_get_state(track) != state)
    test->wrong_owner = 1;
  if (state == TURBO_MEDIA_STATE_ACTIVE || state == TURBO_MEDIA_STATE_STOPPED) {
    /* ACTIVE owns a runtime lease; STOPPED owns the retirement gate.
     * Neither callback may synchronously acquire the same gate. */
    if (turbo_media_track_stop(track) == -1 &&
        turbo_media_remove_track(track) == -1 &&
        turbo_media_destroy(test->media) == -1 &&
        turbo_media_track_get_state(track) == state)
      ++test->rejected_retirements;
    else
      test->wrong_owner = 1;
  }
  if (state == TURBO_MEDIA_STATE_ACTIVE) {
    if (!turbo_dc_peer_is_on_owner(test->peer)) test->wrong_owner = 1;
    ++test->active_count;
  } else if (state == TURBO_MEDIA_STATE_STOPPED) {
    if (turbo_dc_peer_is_on_owner(test->peer)) test->wrong_owner = 1;
    ++test->stopped_count;
  }
}

static void qualify_codec_lifecycle(turbo_dc_peer_t *peer, turbo_media_context_t *media,
    turbo_media_track_t *track) {
  media_codec_lifecycle_test_t test = {.peer = peer, .media = media};
  turbo_media_track_set_user_data(track, &test);
  turbo_media_track_on_state(track, on_codec_lifecycle_state);
  check_equal(turbo_media_track_start(track), 0);
  check_equal(turbo_media_track_get_state(track), TURBO_MEDIA_STATE_ACTIVE);
  check_equal(turbo_media_track_start(track), 0);
  check_equal(test.active_count, 1u);
  check_equal(turbo_media_track_stop(track), 0);
  check_equal(turbo_media_track_get_state(track), TURBO_MEDIA_STATE_STOPPED);
  check_equal(turbo_media_get_track_count(media), 1);
  check_true(turbo_media_get_track(media, 0) == track);
  check_equal(turbo_media_track_start(track), 0);
  check_equal(turbo_media_track_get_state(track), TURBO_MEDIA_STATE_ACTIVE);
  check_equal(turbo_media_track_stop(track), 0);
  check_equal(test.active_count, 2u);
  check_equal(test.stopped_count, 2u);
  check_equal(test.rejected_retirements, 4u);
  check_equal(test.wrong_owner, 0);
  turbo_media_track_on_state(track, NULL);
  turbo_media_track_set_user_data(track, NULL);
}

static void test_media_context_attach_tracks_and_detach(void) {
  turbo_dc_config_t dc_config = {
      .is_server = 0,
      .transport = TURBO_DC_TRANSPORT_ICE,
  };
  turbo_media_track_config_t track_config = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
      .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
      .codec = TURBO_CODEC_PCMU,
      .audio =
          {
              .sample_rate = 8000,
              .channels = 1,
              .frame_size_ms = 20,
          },
  };
  int user_value = 42;
  turbo_dc_context_t *dc = turbo_dc_context_create(&dc_config);
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;
  turbo_media_track_t *track;

  check_not_null(dc);
  peer = turbo_dc_peer_create(dc, NULL, 0, NULL);
  check_not_null(peer);
  media = turbo_media_create(peer, &user_value);
  check_not_null(media);
  check_true(turbo_media_get_user_data(media) == &user_value);
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track = turbo_media_add_track(media, &track_config);
  check_not_null(track);
  check_equal((int)(turbo_media_get_track_count(media)), (int)(1));
  check_true(turbo_media_get_track(media, 0) == track);
  check_equal((int)(turbo_media_track_get_type(track)), (int)(TURBO_RTC_MEDIA_TRACK_AUDIO));
  check_equal((int)(turbo_media_setup_srtp(media)), (int)(-1));
  check_equal(qualify_registry_owner(peer, media, track, &track_config), 0);
  qualify_codec_lifecycle(peer, media, track);
  check_equal(turbo_media_remove_track(track), 0);
  check_equal(turbo_media_get_track_count(media), 0);

  check_equal(turbo_media_destroy(media), 0);
  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(dc);
}

static void test_media_track_rejects_invalid_configuration(void) {
  turbo_dc_config_t dc_config = {
      .is_server = 0,
      .transport = TURBO_DC_TRANSPORT_ICE,
  };
  turbo_media_track_config_t track_config = {
      .type = (turbo_rtc_media_track_type_t)99,
      .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
      .codec = TURBO_CODEC_PCMU,
  };
  turbo_dc_context_t *dc = turbo_dc_context_create(&dc_config);
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;

  check_not_null(dc);
  peer = turbo_dc_peer_create(dc, NULL, 0, NULL);
  check_not_null(peer);
  media = turbo_media_create(peer, NULL);
  check_not_null(media);

  check_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track_config.type = TURBO_RTC_MEDIA_TRACK_AUDIO;
  track_config.direction = (turbo_media_direction_t)0;
  check_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track_config.direction = TURBO_MEDIA_DIRECTION_RECVONLY;
  track_config.codec = TURBO_CODEC_PCMU;
  track_config.audio.sample_rate = 44100;
  track_config.audio.channels = 1;
  track_config.audio.frame_size_ms = 20;
  check_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track_config.audio.sample_rate = 8000;
  track_config.audio.channels = 3;
  check_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track_config.audio.channels = 1;
  track_config.audio.frame_size_ms = 15;
  check_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(0));

  track_config.audio.frame_size_ms = 20;
  check_not_null(turbo_media_add_track(media, &track_config));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(1));

  turbo_media_destroy(media);
  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(dc);
}

static void test_rtcp_parser_accepts_minimum_packet(void) {
  uint8_t receiver_report[] = {0x80, RTCP_RR, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01};
  check_equal((int)(rtcp_compound_parse(receiver_report, sizeof(receiver_report), NULL, NULL)), (int)(1));
}

static void test_media_rejects_unprotected_rtp_send(void) {
  turbo_dc_config_t dc_config = {
      .is_server = 0,
      .transport = TURBO_DC_TRANSPORT_ICE,
  };
  turbo_media_track_config_t track_config = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
      .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
      .codec = TURBO_CODEC_PCMU,
      .audio =
          {
              .sample_rate = 8000,
              .channels = 1,
              .bitrate = 64000,
              .frame_size_ms = 20,
          },
  };
  static const uint8_t rtp_packet[] = {
      0x80, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x12, 0x34, 0x56, 0x78, 0x7f,
  };
  int send_count = 0;
  turbo_dc_context_t *dc = turbo_dc_context_create(&dc_config);
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;
  turbo_media_track_t *track;

  check_not_null(dc);
  peer = turbo_dc_peer_create(dc, NULL, 0, NULL);
  check_not_null(peer);
  check_equal((int)(turbo_dc_peer_set_external_transport(peer, &send_count, count_transport_send)), (int)(0));
  media = turbo_media_create(peer, NULL);
  check_not_null(media);
  track = turbo_media_add_track(media, &track_config);
  check_not_null(track);
  check_equal((int)(turbo_media_track_start(track)), (int)(0));

  check_equal((int)(turbo_media_track_send_rtp_packet(track, rtp_packet, sizeof(rtp_packet), NULL)), (int)(-1));
  check_equal((int)(send_count), (int)(0));

  turbo_media_destroy(media);
  check_equal((int)(turbo_dc_peer_set_external_transport(peer, NULL, NULL)), (int)(0));
  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(dc);
}

static void test_media_rejects_unprotected_rtp_receive(void) {
  turbo_dc_config_t dc_config = {
      .is_server = 0,
      .transport = TURBO_DC_TRANSPORT_ICE,
  };
  turbo_media_track_config_t track_config = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
      .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
      .codec = TURBO_CODEC_PCMU,
      .audio =
          {
              .sample_rate = 8000,
              .channels = 1,
              .frame_size_ms = 20,
          },
  };
  static const uint8_t rtp_packet[] = {
      0x80, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x12, 0x34, 0x56, 0x78, 0x7f,
  };
  turbo_media_stats_t stats = {0};
  turbo_dc_context_t *dc = turbo_dc_context_create(&dc_config);
  turbo_dc_peer_t *peer;
  turbo_media_context_t *media;
  turbo_media_track_t *track;

  check_not_null(dc);
  peer = turbo_dc_peer_create(dc, NULL, 0, NULL);
  check_not_null(peer);
  media = turbo_media_create(peer, NULL);
  check_not_null(media);
  track = turbo_media_add_track(media, &track_config);
  check_not_null(track);
  check_equal((int)(turbo_media_track_start(track)), (int)(0));

  check_equal((int)(turbo_media_feed_data(media, rtp_packet, sizeof(rtp_packet))), (int)(-1));
  turbo_media_track_get_stats(track, &stats);
  check_equal((uint64_t)(stats.packets_recv), (uint64_t)(0));

  turbo_media_destroy(media);
  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(dc);
}

static void test_peer_connection_rejects_invalid_turbonet_ice_configuration(void) {
  const char *stun_servers[] = {"stun:127.0.0.1:3478"};
  const char *turn_servers[] = {"turn:user:password@127.0.0.1:9"};
  turbo_peer_config_t config = {0};

  config.stun_server_count = TEST_TOO_MANY_ICE_SERVERS;
  config.stun_servers = stun_servers;
  check_null(turbo_peer_connection_create(&config, NULL));

  config.stun_server_count = 1;
  config.stun_servers = NULL;
  check_null(turbo_peer_connection_create(&config, NULL));

  config.stun_server_count = 0;
  config.turn_server_count = 1;
  config.turn_servers = NULL;
  check_null(turbo_peer_connection_create(&config, NULL));

  config.turn_servers = turn_servers;
  config.turn_servers[0] = "turn:missing-credentials@127.0.0.1:9";
  check_null(turbo_peer_connection_create(&config, NULL));
}

static void test_peer_connection_accepts_turbonet_turn_configuration(void) {
  const char *turn_servers[] = {"turn:user:password@127.0.0.1:9"};
  turbo_peer_config_t config = {0};
  turbo_peer_connection_t *peer;

  config.allow_loopback = 1;
  config.disable_datachannel = 1;
  config.turn_servers = turn_servers;
  config.turn_server_count = 1;

  peer = turbo_peer_connection_create(&config, NULL);
  check_not_null(peer);
  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_requires_valid_remote_fingerprint(void) {
  static const char valid_sdp[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char missing_fingerprint_sdp[] =
      TEST_PEER_SDP_PREFIX
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char malformed_fingerprint_sdp[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 AA:BB:CC:DD\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char unsupported_hash_sdp[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-1 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char unsupported_multi_transport_sdp[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n"
      "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:1\r\n"
      "a=ice-ufrag:other\r\n"
      "a=ice-pwd:other-remote-password-456\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:111 opus/48000/2\r\n";
  static const char bundled_distinct_transport_sdp[] =
      "v=0\r\n"
      "o=- 1 1 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "a=group:BUNDLE 0 1\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:0\r\n"
      "a=ice-ufrag:video\r\n"
      "a=ice-pwd:video-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n"
      "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:1\r\n"
      "a=ice-ufrag:audio\r\n"
      "a=ice-pwd:audio-remote-password-456\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:111 opus/48000/2\r\n";
  turbo_peer_config_t config = {0};
  turbo_peer_connection_t *peer;

  config.allow_loopback = 1;
  config.disable_datachannel = 1;
  peer = turbo_peer_connection_create(&config, NULL);
  check_not_null(peer);

  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "offer", missing_fingerprint_sdp)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "offer", malformed_fingerprint_sdp)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "offer", unsupported_hash_sdp)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "offer", unsupported_multi_transport_sdp)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "pranswer", valid_sdp)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", bundled_distinct_transport_sdp)), (int)(0));
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", valid_sdp)), (int)(0));

  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_propagates_datachannel_close(void) {
  test_peer_state_context_t state_context = {0};
  atomic_init(&state_context.candidate_count, 0);
  atomic_init(&state_context.candidate_rejected, 0);
  turbo_peer_callbacks_t callbacks = {
      .on_state_change = on_test_peer_state,
      .on_ice_candidate = on_test_ice_candidate
  };
  turbo_peer_config_t config = {
      .allow_loopback = 1,
      .user_data = &state_context
  };
  turbo_peer_connection_t *peer =
      turbo_peer_connection_create(&config, &callbacks);
  turbo_dc_peer_t *dc_peer;

  check_not_null(peer);
  dc_peer = turbo_peer_connection_get_dc_peer(peer);
  check_not_null(dc_peer);
  char offer[TEST_SDP_BUFFER_SIZE];
  check_greater(turbo_peer_connection_create_offer(peer, offer, sizeof(offer)), 0);
  const unsigned candidates = atomic_load_explicit(&state_context.candidate_count,
      memory_order_acquire);
  check_greater(candidates, 0u);
  check_equal(atomic_load_explicit(&state_context.candidate_rejected,
      memory_order_acquire), candidates);

  turbo_dc_peer_close(dc_peer);
  check_equal((int)(state_context.call_count), (int)(1));
  check_equal((int)(state_context.last_state), (int)(TURBO_PEER_STATE_DISCONNECTED));

  turbo_dc_peer_close(dc_peer);
  check_equal((int)(state_context.call_count), (int)(1));

  turbo_peer_connection_destroy(peer);
}

/* Block a real ICE candidate notification and retire the peer from the
 * external control owner. The track's STOPPED callback is the witness that
 * resource retirement did not start while the ICE callback was borrowed. */
typedef struct {
  turbo_peer_connection_t *peer;
  atomic_int entered;
  atomic_int release;
  atomic_int callback_returning;
  atomic_int destroy_entered;
  atomic_int destroy_done;
  atomic_int stopped;
  atomic_int wrong_order;
  int destroy_result;
} ice_peer_retirement_test_t;

static void on_blocked_ice_candidate(turbo_peer_connection_t *peer,
    const char *candidate, void *context) {
  ice_peer_retirement_test_t *test = context;
  (void)peer;
  (void)candidate;
  atomic_store_explicit(&test->entered, 1, memory_order_release);
  while (!atomic_load_explicit(&test->release, memory_order_acquire))
    sleep_ms(1);
  atomic_store_explicit(&test->callback_returning, 1, memory_order_release);
}

static void on_ice_retirement_track_state(turbo_media_track_t *track,
    turbo_media_state_t state, void *context) {
  ice_peer_retirement_test_t *test = context;
  (void)track;
  if (state != TURBO_MEDIA_STATE_STOPPED) return;
  if (!atomic_load_explicit(&test->callback_returning, memory_order_acquire))
    atomic_store_explicit(&test->wrong_order, 1, memory_order_release);
  atomic_fetch_add_explicit(&test->stopped, 1, memory_order_release);
}

static void destroy_ice_peer(void *context) {
  ice_peer_retirement_test_t *test = context;
  atomic_store_explicit(&test->destroy_entered, 1, memory_order_release);
  test->destroy_result = turbo_peer_connection_destroy(test->peer);
  atomic_store_explicit(&test->destroy_done, 1, memory_order_release);
}

static void test_peer_connection_drains_ice_before_media_retirement(void) {
  ice_peer_retirement_test_t test = {.destroy_result = -1};
  atomic_init(&test.entered, 0);
  atomic_init(&test.release, 0);
  atomic_init(&test.callback_returning, 0);
  atomic_init(&test.destroy_entered, 0);
  atomic_init(&test.destroy_done, 0);
  atomic_init(&test.stopped, 0);
  atomic_init(&test.wrong_order, 0);
  const turbo_peer_config_t config = {
      .allow_loopback = 1, .disable_datachannel = 1, .user_data = &test};
  const turbo_peer_callbacks_t callbacks = {.on_ice_candidate = on_blocked_ice_candidate};
  test.peer = turbo_peer_connection_create(&config, &callbacks);
  check_not_null(test.peer);
  if (!test.peer) return;

  sync_thread_t destroy_thread;
  int started = 0, held = 0;
  uint64_t deadline = monotonic_ms() + 3000u;
  while (!atomic_load_explicit(&test.entered, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  if (!atomic_load_explicit(&test.entered, memory_order_acquire)) goto done;

  const turbo_media_track_config_t track_config = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
      .codec = TURBO_CODEC_PCMU,
      .audio = {.sample_rate = 8000, .channels = 1, .frame_size_ms = 20}};
  turbo_media_track_t *track = turbo_peer_connection_add_track_ex(test.peer, &track_config);
  if (!track) goto done;
  turbo_media_track_set_user_data(track, &test);
  turbo_media_track_on_state(track, on_ice_retirement_track_state);
  if (turbo_media_track_start(track) != 0) goto done;

  if (sync_thread_create(&destroy_thread, destroy_ice_peer, &test) != 0) goto done;
  started = 1;
  deadline = monotonic_ms() + 3000u;
  while (!atomic_load_explicit(&test.destroy_entered, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  if (!atomic_load_explicit(&test.destroy_entered, memory_order_acquire)) goto done;
  deadline = monotonic_ms() + 50u;
  while (!atomic_load_explicit(&test.stopped, memory_order_acquire) &&
      !atomic_load_explicit(&test.destroy_done, memory_order_acquire) &&
      monotonic_ms() < deadline) sleep_ms(1);
  held = !atomic_load_explicit(&test.stopped, memory_order_acquire) &&
      !atomic_load_explicit(&test.destroy_done, memory_order_acquire);
done:
  atomic_store_explicit(&test.release, 1, memory_order_release);
  if (started) {
    sync_thread_join(&destroy_thread);
    sync_thread_destroy(&destroy_thread);
  }
  if (!started || test.destroy_result != 0)
    turbo_peer_connection_destroy(test.peer);
  check_true(held);
  check_equal(test.destroy_result, 0);
  check_equal(atomic_load_explicit(&test.stopped, memory_order_acquire), 1);
  check_equal(atomic_load_explicit(&test.wrong_order, memory_order_acquire), 0);
}

static turbo_peer_connection_t *create_test_peer(void) {
  turbo_peer_config_t config = {
      .allow_loopback = 1,
      .disable_datachannel = 1
  };
  return turbo_peer_connection_create(&config, NULL);
}

static void pump_test_peer(turbo_peer_connection_t *peer) {
  for (int i = 0; i < TEST_PEER_PUMP_ITERATIONS; ++i) {
    turbo_peer_connection_poll(peer);
    sleep_ms(TEST_PEER_PUMP_INTERVAL_MS);
  }
}

static void test_peer_connection_negotiates_dtls_setup_role(void) {
  static const char offer_actpass[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char answer_active[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:active\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char answer_passive[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:passive\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  turbo_peer_connection_t *peer = create_test_peer();

  check_not_null(peer);
  turbo_dc_peer_t *dc_peer = turbo_peer_connection_get_dc_peer(peer);
  check_false(turbo_dc_peer_is_dtls_server(dc_peer));
  char invalid_offer[TEST_SDP_BUFFER_SIZE];
  int length = snprintf(invalid_offer, sizeof(invalid_offer),
      "%sa=candidate:bad 1 UDP 2130706431 127.0.0.1 65536 typ host\r\n",
      offer_actpass);
  check_true(length > 0 && (size_t)length < sizeof(invalid_offer));
  check_equal(turbo_peer_connection_set_remote_description(
      peer, "offer", invalid_offer), -1);
  check_false(turbo_dc_peer_is_dtls_server(dc_peer));
  check_equal(turbo_media_get_track_count(
      turbo_peer_connection_get_media_context(peer)), 0);
  check_equal(turbo_peer_connection_create_answer(
      peer, invalid_offer, sizeof(invalid_offer)), -1);

  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", offer_actpass)), (int)(0));
  check_true(turbo_dc_peer_is_dtls_server(dc_peer));
  /* The hash is validated even when the fingerprint text is unchanged. */
  static const char wrong_hash_offer[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-1 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  check_equal(turbo_peer_connection_set_remote_description(
      peer, "offer", wrong_hash_offer), -1);
  check_true(turbo_dc_peer_is_dtls_server(dc_peer));
  turbo_peer_connection_destroy(peer);

  peer = create_test_peer();
  check_not_null(peer);
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "answer", answer_active)), (int)(0));
  check_true(turbo_dc_peer_is_dtls_server(
      turbo_peer_connection_get_dc_peer(peer)));
  turbo_peer_connection_destroy(peer);

  peer = create_test_peer();
  check_not_null(peer);
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "answer", answer_passive)), (int)(0));
  check_false(turbo_dc_peer_is_dtls_server(
      turbo_peer_connection_get_dc_peer(peer)));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "answer", offer_actpass)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "offer", answer_active)), (int)(-1));
  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_answer_uses_offered_payload_type(void) {
  static const char offer[] =
      "v=0\r\n"
      "o=- 1 1 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 120\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:video-main\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:120 VP8/90000\r\n";
  test_remote_track_context_t track_context = {.offer = offer};
  turbo_peer_config_t peer_config = {
      .allow_loopback = 1,
      .disable_datachannel = 1,
      .user_data = &track_context
  };
  turbo_peer_callbacks_t callbacks = {
      .on_track = on_test_remote_track
  };
  turbo_peer_connection_t *peer =
      turbo_peer_connection_create(&peer_config, &callbacks);
  turbo_media_context_t *media;
  turbo_media_track_t *receive_track;
  char answer[8192];

  check_not_null(peer);
  receive_track = turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_RECVONLY);
  check_not_null(receive_track);
  media = turbo_peer_connection_get_media_context(peer);
  check_not_null(media);
  check_equal((int)(turbo_media_get_track_count(media)), (int)(1));

  check_equal((int)(turbo_peer_connection_set_remote_description(peer, "offer", offer)), (int)(0));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(1));
  check_equal((int)(track_context.call_count), (int)(1));
  check_true(track_context.last_track == receive_track);
  check_equal(track_context.rejected_retirements, 1);
  check_equal(track_context.rejected_control_reentry, 1);
  check_true(turbo_media_track_get_user_data(receive_track) == &track_context);
  check_equal((int)(turbo_peer_connection_set_remote_description(peer, "offer", offer)), (int)(0));
  check_equal((int)(track_context.call_count), (int)(1));
  check_equal((int)(turbo_media_get_track_count(media)), (int)(1));
  check_greater(turbo_peer_connection_create_answer(peer, answer, sizeof(answer)), 0);
  check_not_null(strstr(
      answer, "m=video 9 UDP/TLS/RTP/SAVPF 120\r\n"));
  check_not_null(strstr(answer, "a=rtpmap:120 VP8/90000\r\n"));

  check_equal(turbo_peer_connection_poll(peer), 0);
  /* A normal external registry operation is still admitted after notification. */
  turbo_media_track_t *added = turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_AUDIO, TURBO_MEDIA_DIRECTION_SENDONLY);
  check_not_null(added);
  check_equal(turbo_media_get_track_count(media), 2);
  check_equal(turbo_media_remove_track(added), 0);
  check_equal(turbo_media_get_track_count(media), 1);
  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_prepares_remote_track_batch(void) {
  static const char offer_prefix[] =
      "v=0\r\n"
      "o=- 1 1 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n";
  static const char video[] =
      "m=video 9 UDP/TLS/RTP/SAVPF 120\r\n"
      "a=mid:0\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:120 VP8/90000\r\n";
  static const char audio[] =
      "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
      "a=mid:1\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:111 opus/48000/2\r\n";
  static const char extra_audio[] =
      "m=audio 9 UDP/TLS/RTP/SAVPF 112\r\n"
      "a=mid:2\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:112 opus/48000/2\r\n";
  test_remote_track_context_t observed = {0};
  turbo_peer_config_t config = {
      .allow_loopback = 1, .disable_datachannel = 1, .user_data = &observed
  };
  turbo_peer_callbacks_t callbacks = {.on_track = on_test_remote_track};
  turbo_peer_connection_t *peer = turbo_peer_connection_create(&config, &callbacks);
  char offer[TEST_SDP_BUFFER_SIZE];
  check_not_null(peer);
  turbo_media_context_t *media = turbo_peer_connection_get_media_context(peer);
  turbo_media_track_t *existing = turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_RECVONLY);
  check_not_null(existing);
  const uint8_t original_pt = turbo_media_track_get_payload_type(existing);

  /* Leave exactly one slot. Two new receive tracks cannot be admitted. */
  for (int i = 1; i < TURBO_MEDIA_MAX_TRACKS - 1; ++i)
    check_not_null(turbo_peer_connection_add_track(
        peer, TURBO_RTC_MEDIA_TRACK_AUDIO, TURBO_MEDIA_DIRECTION_SENDONLY));
  check_equal(turbo_media_get_track_count(media), TURBO_MEDIA_MAX_TRACKS - 1);
  int length = snprintf(offer, sizeof(offer), "%sa=group:BUNDLE 0 1 2\r\n%s%s%s",
      offer_prefix, video, audio, extra_audio);
  check_true(length > 0 && (size_t)length < sizeof(offer));
  check_equal(turbo_peer_connection_set_remote_description(peer, "offer", offer), -1);
  check_equal(turbo_media_get_track_count(media), TURBO_MEDIA_MAX_TRACKS - 1);
  check_equal(turbo_media_track_get_payload_type(existing), original_pt);
  check_equal(observed.call_count, 0);
  check_equal(turbo_peer_connection_create_answer(peer, offer, sizeof(offer)), -1);

  /* An ICE rejection after preparation must discard the detached track. */
  length = snprintf(offer, sizeof(offer), "%sa=group:BUNDLE 0 1\r\n%s"
      "a=candidate:bad 1 UDP 2130706431 127.0.0.1 65536 typ host\r\n%s",
      offer_prefix, video, audio);
  check_true(length > 0 && (size_t)length < sizeof(offer));
  check_equal(turbo_peer_connection_set_remote_description(peer, "offer", offer), -1);
  check_equal(turbo_media_get_track_count(media), TURBO_MEDIA_MAX_TRACKS - 1);
  check_equal(turbo_media_track_get_payload_type(existing), original_pt);
  check_equal(observed.call_count, 0);

  /* A valid retry publishes both updates before the first track callback. */
  length = snprintf(offer, sizeof(offer), "%sa=group:BUNDLE 0 1\r\n%s%s",
      offer_prefix, video, audio);
  check_true(length > 0 && (size_t)length < sizeof(offer));
  check_equal(turbo_peer_connection_set_remote_description(peer, "offer", offer), 0);
  check_equal(turbo_media_get_track_count(media), TURBO_MEDIA_MAX_TRACKS);
  check_equal((int)turbo_media_track_get_payload_type(existing), 120);
  check_equal(observed.call_count, 2);
  check_equal(observed.first_visible_track_count, TURBO_MEDIA_MAX_TRACKS);
  check_equal(observed.rejected_retirements, 2);
  check_equal(turbo_peer_connection_set_remote_description(peer, "offer", offer), 0);
  check_equal(observed.call_count, 2);
  check_equal(turbo_media_get_track_count(media), TURBO_MEDIA_MAX_TRACKS);
  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_answer_preserves_rejected_media_sections(void) {
  static const char unsupported_video_offer[] =
      "v=0\r\n"
      "o=- 1 1 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 120\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:video-x\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:120 AV1/90000\r\n";
  static const char datachannel_offer[] =
      "v=0\r\n"
      "o=- 1 1 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:data\r\n"
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sctp-port:5000\r\n";
  turbo_peer_connection_t *peer = create_test_peer();
  char answer[8192];

  check_not_null(peer);
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", unsupported_video_offer)), (int)(0));
  check_greater(turbo_peer_connection_create_answer(peer, answer, sizeof(answer)), 0);
  check_not_null(strstr(
      answer, "m=video 0 UDP/TLS/RTP/SAVPF 120\r\n"));
  check_not_null(strstr(answer, "a=mid:video-x\r\n"));
  turbo_peer_connection_destroy(peer);

  peer = create_test_peer();
  check_not_null(peer);
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", datachannel_offer)), (int)(0));
  check_greater(turbo_peer_connection_create_answer(peer, answer, sizeof(answer)), 0);
  check_not_null(strstr(
      answer,
      "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"));
  check_not_null(strstr(answer, "a=mid:data\r\n"));
  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_local_ice_restart_changes_credentials(void) {
  turbo_peer_connection_t *peer = create_test_peer();
  turbo_media_track_t *track;
  char first_offer[TEST_SDP_BUFFER_SIZE];
  char restart_offer[TEST_SDP_BUFFER_SIZE];
  char first_ufrag[TEST_ICE_CREDENTIAL_SIZE];
  char restart_ufrag[TEST_ICE_CREDENTIAL_SIZE];

  check_not_null(peer);
  track = turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_SENDONLY);
  check_not_null(track);
  check_greater(turbo_peer_connection_create_offer(
             peer, first_offer, sizeof(first_offer)), 0);
  check_equal((int)(copy_sdp_attribute(
             first_offer, "a=ice-ufrag:", first_ufrag, sizeof(first_ufrag))), (int)(0));

  pump_test_peer(peer);
  check_equal((int)(turbo_peer_connection_restart_ice(peer)), (int)(0));
  check_greater(turbo_peer_connection_create_offer(
             peer, restart_offer, sizeof(restart_offer)), 0);
  check_equal((int)(copy_sdp_attribute(
             restart_offer, "a=ice-ufrag:", restart_ufrag,
             sizeof(restart_ufrag))), (int)(0));
  check_true(strcmp(first_ufrag, restart_ufrag) != 0);

  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_completes_local_ice_restart_with_new_answer(void) {
  static const char first_answer[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:passive\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char restart_answer[] =
      "v=0\r\n"
      "o=- 2 2 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:0\r\n"
      "a=ice-ufrag:restart-remote\r\n"
      "a=ice-pwd:restart-remote-password-456\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:passive\r\n"
      "a=recvonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  turbo_peer_connection_t *peer = create_test_peer();
  char offer[TEST_SDP_BUFFER_SIZE];

  check_not_null(peer);
  check_not_null(turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_SENDONLY));
  check_greater(turbo_peer_connection_create_offer(peer, offer, sizeof(offer)), 0);
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "answer", first_answer)), (int)(0));

  pump_test_peer(peer);
  check_equal((int)(turbo_peer_connection_restart_ice(peer)), (int)(0));
  check_greater(turbo_peer_connection_create_offer(peer, offer, sizeof(offer)), 0);
  check_equal((int)(turbo_peer_connection_set_remote_description(
              peer, "answer", first_answer)), (int)(-1));
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "answer", restart_answer)), (int)(0));

  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_answers_remote_ice_restart(void) {
  static const char first_offer[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char restart_offer[] =
      "v=0\r\n"
      "o=- 2 2 IN IP4 127.0.0.1\r\n"
      "s=-\r\n"
      "t=0 0\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
      "c=IN IP4 0.0.0.0\r\n"
      "a=mid:0\r\n"
      "a=ice-ufrag:remote-restart\r\n"
      "a=ice-pwd:remote-restart-password-456\r\n"
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  turbo_peer_connection_t *peer = create_test_peer();
  char first_answer[TEST_SDP_BUFFER_SIZE];
  char restart_answer[TEST_SDP_BUFFER_SIZE];
  char first_ufrag[TEST_ICE_CREDENTIAL_SIZE];
  char restart_ufrag[TEST_ICE_CREDENTIAL_SIZE];
  char invalid_offer[TEST_SDP_BUFFER_SIZE];
  static const char *const invalid_candidates[] = {
      "a=candidate:2 1 UDP 2130706431 127.0.0.1 65536 typ host\r\n",
      "a=candidate:2 1 UDP 2130706431 127.0.0.1 41001 typ host ufrag test\r\n"
  };

  check_not_null(peer);
  check_not_null(turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_RECVONLY));
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", first_offer)), (int)(0));
  check_greater(turbo_peer_connection_create_answer(
             peer, first_answer, sizeof(first_answer)), 0);
  check_equal((int)(copy_sdp_attribute(
             first_answer, "a=ice-ufrag:", first_ufrag, sizeof(first_ufrag))), (int)(0));

  pump_test_peer(peer);
  for (size_t i = 0; i < sizeof(invalid_candidates) / sizeof(invalid_candidates[0]); ++i) {
    int length = snprintf(invalid_offer, sizeof(invalid_offer),
        "%sa=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host ufrag remote-restart\r\n%s"
        "a=end-of-candidates\r\n", restart_offer, invalid_candidates[i]);
    check_true(length > 0 && (size_t)length < sizeof(invalid_offer));
    check_equal(turbo_peer_connection_set_remote_description(peer, "offer", invalid_offer), -1);
    check_greater(turbo_peer_connection_create_local_ice_sdpfrag(
        peer, restart_answer, sizeof(restart_answer)), 0);
    check_equal(copy_sdp_attribute(restart_answer, "a=ice-ufrag:", restart_ufrag,
                                  sizeof(restart_ufrag)), 0);
    check_equal(strcmp(first_ufrag, restart_ufrag), 0);
    static const char old_credentials[] =
        "a=ice-ufrag:test\r\na=ice-pwd:test-remote-password-123\r\n";
    check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
        peer, old_credentials, sizeof(old_credentials) - 1u), 0);
  }
  check_equal((int)(turbo_peer_connection_set_remote_description(
             peer, "offer", restart_offer)), (int)(0));
  check_greater(turbo_peer_connection_create_answer(
             peer, restart_answer, sizeof(restart_answer)), 0);
  check_equal((int)(copy_sdp_attribute(
             restart_answer, "a=ice-ufrag:", restart_ufrag,
             sizeof(restart_ufrag))), (int)(0));
  check_true(strcmp(first_ufrag, restart_ufrag) != 0);

  turbo_peer_connection_destroy(peer);
}

static void test_peer_connection_applies_trickle_ice_sdpfrag_restart(void) {
  static const char offer[] =
      TEST_PEER_SDP_PREFIX
      "a=fingerprint:sha-256 " TEST_SHA256_FINGERPRINT "\r\n"
      "a=setup:actpass\r\n"
      "a=sendonly\r\n"
      "a=rtpmap:96 VP8/90000\r\n";
  static const char same_generation_fragment[] =
      "a=ice-ufrag:test\r\n"
      "a=ice-pwd:test-remote-password-123\r\n";
  static const char restart_fragment[] =
      "a=ice-ufrag:fragment-restart\r\n"
      "a=ice-pwd:fragment-restart-password-456\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
      "a=mid:0\r\n"
      "a=end-of-candidates\r\n";
  static const char incomplete_restart_fragment[] =
      "a=ice-ufrag:missing-password\r\n";
  static const char bad_batch[] =
      "a=ice-ufrag:bad-restart\r\n"
      "a=ice-pwd:bad-restart-password-123\r\n"
      "a=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host ufrag bad-restart\r\n"
      "a=candidate:2 1 UDP 2130706431 127.0.0.1 65536 typ host\r\n";
  static const char *const invalid_scopes[] = {
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:unknown\r\na=end-of-candidates\r\n",
      "m=audio 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\na=end-of-candidates\r\n",
      "m=video 9 UDP/DTLS/SCTP 96\r\na=mid:0\r\na=end-of-candidates\r\n",
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=end-of-candidates\r\n",
      "a=mid:0\r\na=end-of-candidates\r\n",
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\n"
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\na=end-of-candidates\r\n",
      "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\na=end-of-candidates\r\n"
      "a=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host\r\n"
  };
  static const char stale_candidate[] =
      "a=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host ufrag test\r\n";
  static const char untagged_candidate[] =
      "a=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host\r\n";
  turbo_peer_connection_t *peer = create_test_peer();
  char first_answer[TEST_SDP_BUFFER_SIZE];
  char local_fragment[TEST_SDP_BUFFER_SIZE];
  char first_ufrag[TEST_ICE_CREDENTIAL_SIZE];
  char restart_ufrag[TEST_ICE_CREDENTIAL_SIZE];

  check_not_null(peer);
  check_not_null(turbo_peer_connection_add_track(
      peer, TURBO_RTC_MEDIA_TRACK_VIDEO, TURBO_MEDIA_DIRECTION_RECVONLY));
  check_equal((int)(turbo_peer_connection_set_remote_description(peer, "offer", offer)), (int)(0));
  check_greater(turbo_peer_connection_create_answer(
             peer, first_answer, sizeof(first_answer)), 0);
  check_equal((int)(copy_sdp_attribute(
             first_answer, "a=ice-ufrag:", first_ufrag, sizeof(first_ufrag))), (int)(0));

  check_equal((int)(turbo_peer_connection_apply_remote_ice_sdpfrag(
             peer, same_generation_fragment,
             strlen(same_generation_fragment))), (int)(0));
  check_equal((int)(turbo_peer_connection_apply_remote_ice_sdpfrag(
              peer, incomplete_restart_fragment,
              strlen(incomplete_restart_fragment))), (int)(-1));
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
             peer, bad_batch, sizeof(bad_batch) - 1u), TURBO_ICE_SDPFRAG_REJECTED);
  for (size_t i = 0; i < sizeof(invalid_scopes) / sizeof(invalid_scopes[0]); ++i) {
    char invalid_fragment[1024];
    int length = snprintf(invalid_fragment, sizeof(invalid_fragment),
        "a=ice-ufrag:bad-scope\r\na=ice-pwd:bad-scope-password-123\r\n%s",
        invalid_scopes[i]);
    check_true(length > 0 && (size_t)length < sizeof(invalid_fragment));
    check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
        peer, invalid_fragment, (size_t)length), TURBO_ICE_SDPFRAG_REJECTED);
  }
  check_greater(turbo_peer_connection_create_local_ice_sdpfrag(
             peer, local_fragment, sizeof(local_fragment)), 0);
  check_equal(copy_sdp_attribute(local_fragment, "a=ice-ufrag:", restart_ufrag,
             sizeof(restart_ufrag)), 0);
  check_equal(strcmp(first_ufrag, restart_ufrag), 0);
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
             peer, same_generation_fragment, sizeof(same_generation_fragment) - 1u), 0);
  check_equal((int)(turbo_peer_connection_apply_remote_ice_sdpfrag(
             peer, restart_fragment, strlen(restart_fragment))), (int)(1));
  check_greater(turbo_peer_connection_create_local_ice_sdpfrag(
             peer, local_fragment, sizeof(local_fragment)), 0);
  check_equal((int)(copy_sdp_attribute(
             local_fragment, "a=ice-ufrag:", restart_ufrag,
             sizeof(restart_ufrag))), (int)(0));
  check_true(strcmp(first_ufrag, restart_ufrag) != 0);
  check_not_null(strstr(local_fragment, "m=video 9 UDP/TLS/RTP/SAVPF 96"));
  check_not_null(strstr(local_fragment, "a=mid:0\r\n"));
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
      peer, stale_candidate, sizeof(stale_candidate) - 1u), TURBO_ICE_SDPFRAG_REJECTED);
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
      peer, restart_fragment, sizeof(restart_fragment) - 1u), 0);
  check_equal(turbo_peer_connection_restart_ice(peer), 0);
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
      peer, untagged_candidate, sizeof(untagged_candidate) - 1u), TURBO_ICE_SDPFRAG_REJECTED);
  check_equal(turbo_peer_connection_add_ice_candidate(peer, untagged_candidate + 2), -1);
  check_equal(turbo_peer_connection_apply_remote_ice_sdpfrag(
      peer, restart_fragment, sizeof(restart_fragment) - 1u), TURBO_ICE_SDPFRAG_REJECTED);

  turbo_peer_connection_destroy(peer);
}

typedef struct {
  atomic_int state;
} test_connected_peer_ctx_t;

static void on_connected_peer_state(turbo_peer_connection_t *peer,
                                    turbo_peer_state_t state,
                                    void *user_data) {
  test_connected_peer_ctx_t *ctx = (test_connected_peer_ctx_t *)user_data;
  (void)peer;
  atomic_store(&ctx->state, (int)state);
}

typedef struct {
  atomic_uint count;
  turbo_media_track_t *last_track;
} test_keyframe_cb_ctx_t;

static void on_test_keyframe_request(turbo_media_track_t *track, void *user_data) {
  test_keyframe_cb_ctx_t *ctx = (test_keyframe_cb_ctx_t *)user_data;
  ctx->last_track = track;
  atomic_fetch_add(&ctx->count, 1u);
}

static void test_media_track_force_keyframe_and_pli_callback(void) {
  test_connected_peer_ctx_t sender_state = {0};
  test_connected_peer_ctx_t receiver_state = {0};
  test_keyframe_cb_ctx_t kf_ctx = {0};
  atomic_init(&sender_state.state, (int)TURBO_PEER_STATE_NEW);
  atomic_init(&receiver_state.state, (int)TURBO_PEER_STATE_NEW);
  atomic_init(&kf_ctx.count, 0u);

  turbo_peer_config_t sender_cfg = {
      .allow_loopback = 1,
      .disable_datachannel = 1,
      .user_data = &sender_state
  };
  turbo_peer_config_t receiver_cfg = {
      .allow_loopback = 1,
      .disable_datachannel = 1,
      .user_data = &receiver_state
  };
  turbo_peer_callbacks_t peer_cb = {
      .on_state_change = on_connected_peer_state
  };

  turbo_peer_connection_t *sender = turbo_peer_connection_create(&sender_cfg, &peer_cb);
  turbo_peer_connection_t *receiver = turbo_peer_connection_create(&receiver_cfg, &peer_cb);
  check_not_null(sender);
  check_not_null(receiver);

  turbo_media_track_config_t audio_cfg = {
      .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
      .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
      .codec = TURBO_CODEC_PCMU,
      .audio = {.sample_rate = 8000, .channels = 1, .bitrate = 64000, .frame_size_ms = 20}
  };
  turbo_media_track_config_t video_send_cfg = {
      .type = TURBO_RTC_MEDIA_TRACK_VIDEO,
      .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
      .codec = TURBO_CODEC_VP8,
      .video = {.width = 64, .height = 64, .framerate = 15, .bitrate = 150000, .keyframe_interval = 30}
  };
  turbo_media_track_config_t video_recv_cfg = {
      .type = TURBO_RTC_MEDIA_TRACK_VIDEO,
      .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
      .codec = TURBO_CODEC_VP8,
      .video = {.width = 64, .height = 64, .framerate = 15, .bitrate = 150000, .keyframe_interval = 30}
  };

  turbo_media_track_t *audio_track = turbo_peer_connection_add_track_ex(sender, &audio_cfg);
  turbo_media_track_t *send_track = turbo_peer_connection_add_track_ex(sender, &video_send_cfg);
  turbo_media_track_t *recv_track = turbo_peer_connection_add_track_ex(receiver, &video_recv_cfg);
  check_not_null(audio_track);
  check_not_null(send_track);
  check_not_null(recv_track);

  /* Validate force_keyframe contract on invalid/incompatible tracks. */
  check_equal(turbo_media_track_force_keyframe(NULL), -1);
  check_equal(turbo_media_track_force_keyframe(audio_track), -1);
  check_equal(turbo_media_track_force_keyframe(recv_track), -1);
  check_equal(turbo_media_track_force_keyframe(send_track), 0);

  /* Remove the extra audio track before SDP negotiation so only video is offered. */
  check_equal(turbo_media_remove_track(audio_track), 0);

  turbo_media_track_set_user_data(send_track, &kf_ctx);
  turbo_media_track_on_keyframe_request(send_track, on_test_keyframe_request);

  char offer[TEST_SDP_BUFFER_SIZE];
  char answer[TEST_SDP_BUFFER_SIZE];
  check_greater(turbo_peer_connection_create_offer(sender, offer, sizeof(offer)), 0);
  check_equal(turbo_peer_connection_set_remote_description(receiver, "offer", offer), 0);
  check_greater(turbo_peer_connection_create_answer(receiver, answer, sizeof(answer)), 0);
  check_equal(turbo_peer_connection_set_remote_description(sender, "answer", answer), 0);

  uint64_t deadline = monotonic_ms() + 5000u;
  while (monotonic_ms() < deadline) {
    turbo_peer_connection_poll(sender);
    turbo_peer_connection_poll(receiver);
    if (atomic_load(&sender_state.state) == (int)TURBO_PEER_STATE_CONNECTED &&
        atomic_load(&receiver_state.state) == (int)TURBO_PEER_STATE_CONNECTED) {
      break;
    }
    sleep_ms(2);
  }
  check_equal(atomic_load(&sender_state.state), (int)TURBO_PEER_STATE_CONNECTED);
  check_equal(atomic_load(&receiver_state.state), (int)TURBO_PEER_STATE_CONNECTED);

  check_equal(turbo_media_track_start(send_track), 0);
  check_equal(turbo_media_track_force_keyframe(send_track), 0);

  uint8_t i420_frame[64 * 64 * 3 / 2];
  memset(i420_frame, 128, sizeof(i420_frame));
  check_equal(turbo_media_track_send_frame(send_track, i420_frame, sizeof(i420_frame), 0), 0);

  if (turbo_media_track_get_remote_ssrc(recv_track) == 0) {
    turbo_media_track_set_remote_ssrc(recv_track, turbo_media_track_get_ssrc(send_track));
  }
  turbo_media_track_request_keyframe(recv_track);

  deadline = monotonic_ms() + 3000u;
  while (monotonic_ms() < deadline && atomic_load(&kf_ctx.count) == 0u) {
    turbo_peer_connection_poll(sender);
    turbo_peer_connection_poll(receiver);
    sleep_ms(2);
  }
  check_greater(atomic_load(&kf_ctx.count), 0u);
  check_true(kf_ctx.last_track == send_track);

  turbo_peer_connection_destroy(receiver);
  turbo_peer_connection_destroy(sender);
}

spec("test_media_engine") {
  it("test_media_context_attach_tracks_and_detach") { test_media_context_attach_tracks_and_detach(); };
  it("test_media_track_rejects_invalid_configuration") { test_media_track_rejects_invalid_configuration(); };
  it("test_rtcp_parser_accepts_minimum_packet") { test_rtcp_parser_accepts_minimum_packet(); };
  it("test_media_rejects_unprotected_rtp_send") { test_media_rejects_unprotected_rtp_send(); };
  it("test_media_rejects_unprotected_rtp_receive") { test_media_rejects_unprotected_rtp_receive(); };
  it("test_peer_connection_rejects_invalid_turbonet_ice_configuration") { test_peer_connection_rejects_invalid_turbonet_ice_configuration(); };
  it("test_peer_connection_accepts_turbonet_turn_configuration") { test_peer_connection_accepts_turbonet_turn_configuration(); };
  it("test_peer_connection_requires_valid_remote_fingerprint") { test_peer_connection_requires_valid_remote_fingerprint(); };
  it("test_peer_connection_propagates_datachannel_close") { test_peer_connection_propagates_datachannel_close(); };
  it("test_peer_connection_drains_ice_before_media_retirement") { test_peer_connection_drains_ice_before_media_retirement(); };
  it("test_peer_connection_negotiates_dtls_setup_role") { test_peer_connection_negotiates_dtls_setup_role(); };
  it("test_peer_connection_answer_uses_offered_payload_type") { test_peer_connection_answer_uses_offered_payload_type(); };
  it("test_peer_connection_prepares_remote_track_batch") { test_peer_connection_prepares_remote_track_batch(); };
  it("test_peer_connection_answer_preserves_rejected_media_sections") { test_peer_connection_answer_preserves_rejected_media_sections(); };
  it("test_peer_connection_local_ice_restart_changes_credentials") { test_peer_connection_local_ice_restart_changes_credentials(); };
  it("test_peer_connection_completes_local_ice_restart_with_new_answer") { test_peer_connection_completes_local_ice_restart_with_new_answer(); };
  it("test_peer_connection_answers_remote_ice_restart") { test_peer_connection_answers_remote_ice_restart(); };
  it("test_peer_connection_applies_trickle_ice_sdpfrag_restart") { test_peer_connection_applies_trickle_ice_sdpfrag_restart(); };
  it("test_media_track_force_keyframe_and_pli_callback") { test_media_track_force_keyframe_and_pli_callback(); };
}
