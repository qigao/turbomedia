/**
 * Jitter Buffer Tests
 */
#include "jitter_buffer.h"
#include "tinytest.h"
#include "turbo_rtp.h"
#include "turbo_nack.h"
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/* =============================================================================
 * Helper Functions
 * ============================================================================= */

static rtp_packet_t make_packet(uint16_t seq, uint32_t ts, const uint8_t *payload, size_t len) {
  rtp_packet_t pkt = {
      .header = {.version = 2, .sequence = seq, .timestamp = ts, .ssrc = 0x12345678},
      .payload = (uint8_t *)payload,
      .payload_len = len};
  return pkt;
}

/* =============================================================================
 * Creation/Destruction Tests
 * ============================================================================= */

void test_jitter_buffer_create(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 50, 1500);
  check_not_null(jb);
  check_equal((uint32_t)(jitter_buffer_get_delay(jb)), (uint32_t)(50));
  check_true(jitter_buffer_is_empty(jb));
  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_create_null_on_zero(void) {
  check_true(jitter_buffer_create(0, 50, 1500) == NULL);
  check_true(jitter_buffer_create(48000, 50, 0) == NULL);
}

/* =============================================================================
 * Put/Get Tests
 * ============================================================================= */

void test_jitter_buffer_put_single(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 20, 1500);
  check_not_null(jb);

  uint8_t payload[] = {0x01, 0x02, 0x03, 0x04};
  rtp_packet_t pkt = make_packet(1, 960, payload, sizeof(payload));

  int result = jitter_buffer_put(jb, &pkt, 0);
  check_equal((int)(result), (int)(0));
  check_equal((int)(jitter_buffer_get_count(jb)), (int)(1));

  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_put_get_sequence(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 0, 1500); /* No delay */
  check_not_null(jb);

  uint8_t payload1[] = {0x11, 0x22};
  uint8_t payload2[] = {0x33, 0x44};
  uint8_t payload3[] = {0x55, 0x66};

  rtp_packet_t pkt1 = make_packet(100, 960, payload1, sizeof(payload1));
  rtp_packet_t pkt2 = make_packet(101, 1920, payload2, sizeof(payload2));
  rtp_packet_t pkt3 = make_packet(102, 2880, payload3, sizeof(payload3));

  /* Insert in order */
  jitter_buffer_put(jb, &pkt1, 0);
  jitter_buffer_put(jb, &pkt2, 10);
  jitter_buffer_put(jb, &pkt3, 20);

  check_equal((int)(jitter_buffer_get_count(jb)), (int)(3));

  /* Get packets */
  uint8_t out[256];
  size_t out_len;
  uint32_t ts;

  int result = jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 100);
  check_equal((int)(result), (int)(1));
  check_equal((size_t)(out_len), (size_t)(2));
  check_equal(out, payload1, out_len);

  result = jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 110);
  check_equal((int)(result), (int)(1));
  check_equal(out, payload2, out_len);

  result = jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 120);
  check_equal((int)(result), (int)(1));
  check_equal(out, payload3, out_len);

  check_true(jitter_buffer_is_empty(jb));

  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_get_ex_returns_marker(void) {
  jitter_buffer_t *jb = jitter_buffer_create(90000, 0, 1500);
  check_not_null(jb);

  uint8_t payload[] = {0x99, 0x88};
  rtp_packet_t pkt = make_packet(321, 90000, payload, sizeof(payload));
  pkt.header.marker = 1;

  check_equal((int)(jitter_buffer_put(jb, &pkt, 0)), (int)(0));

  uint8_t out[256];
  size_t out_len = 0;
  uint32_t ts = 0;
  int marker = 0;

  check_equal((int)(jitter_buffer_get_ex(jb, out, sizeof(out), &out_len, &ts, &marker, 0)), (int)(1));
  check_equal((size_t)(out_len), (size_t)(sizeof(payload)));
  check_equal(out, payload, out_len);
  check_equal((uint32_t)(ts), (uint32_t)(90000));
  check_equal((int)(marker), (int)(1));

  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_reorder(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 0, 1500);
  check_not_null(jb);

  uint8_t payload1[] = {0xAA};
  uint8_t payload2[] = {0xBB};
  uint8_t payload3[] = {0xCC};

  rtp_packet_t pkt1 = make_packet(200, 960, payload1, 1);
  rtp_packet_t pkt2 = make_packet(201, 1920, payload2, 1);
  rtp_packet_t pkt3 = make_packet(202, 2880, payload3, 1);

  /* Reorder even the initial head before its first retirement. */
  check_equal(jitter_buffer_put(jb, &pkt2, 0), 0);
  check_equal(jitter_buffer_put(jb, &pkt3, 5), 0);
  check_equal(jitter_buffer_put(jb, &pkt1, 10), 0);

  /* Should get in order: 1, 2, 3 */
  uint8_t out[256];
  size_t out_len;
  uint32_t ts;

  check_equal(jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 100), 1);
  check_equal((uint8_t)(out[0]), (uint8_t)(0xAA));

  check_equal(jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 110), 1);
  check_equal((uint8_t)(out[0]), (uint8_t)(0xBB));

  check_equal(jitter_buffer_get(jb, out, sizeof(out), &out_len, &ts, 120), 1);
  check_equal((uint8_t)(out[0]), (uint8_t)(0xCC));

  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_duplicate(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 20, 1500);
  check_not_null(jb);

  uint8_t payload[] = {0x12, 0x34};
  rtp_packet_t pkt = make_packet(500, 960, payload, sizeof(payload));

  int result1 = jitter_buffer_put(jb, &pkt, 0);
  check_equal((int)(result1), (int)(0));

  int result2 = jitter_buffer_put(jb, &pkt, 5);
  check_equal((int)(result2), (int)(1)); /* Duplicate returns 1 */

  check_equal((int)(jitter_buffer_get_count(jb)), (int)(1));

  jitter_buffer_destroy(jb);
}

void test_jitter_buffer_late_packet(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 50, 1500);
  check_not_null(jb);
  uint8_t payload[] = {0xff};
  const uint32_t start = UINT32_C(0xfffffff0);
  rtp_packet_t first = make_packet(65534u, start, payload, 1);
  rtp_packet_t recovered = make_packet(65535u, start + 960u, payload, 1);
  rtp_packet_t future = make_packet(0u, start + 1920u, payload, 1);
  rtp_packet_t late = make_packet(1u, start + 2880u, payload, 1);
  rtp_packet_t next = make_packet(2u, start + 3840u, payload, 1);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  uint16_t missing[4];

  check_equal(jitter_buffer_put(jb, &first, 1000), 0);
  check_equal(jitter_buffer_put(jb, &future, 1001), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1049), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1050), 1);
  check_equal(ts, start);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1069), 0);
  check_equal(jb->packets_lost, 0u);
  check_equal(jitter_buffer_get_missing(jb, missing, 4, 1069u, 0u), 1);
  check_equal(missing[0], 65535u);
  check_equal(jitter_buffer_get_missing(jb, missing, 4, 1069u, 21u), 0);

  /* A repaired packet is already due, not delayed by another full
   * arrival-based buffer interval. Both sequence and timestamp wrap. */
  check_equal(jitter_buffer_put(jb, &recovered, 1070), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1070), 1);
  check_equal(ts, start + 960u);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1089), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1090), 1);
  check_equal(ts, start + 1920u);
  check_equal(jb->packets_lost, 0u);

  check_equal(jitter_buffer_put(jb, &next, 1091), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1129), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 4, 1129u, 0u), 1);
  check_equal(missing[0], 1u);
  check_equal(jitter_buffer_get_missing(jb, missing, 4, 1129u, 1u), 0);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1130), 1);
  check_equal(ts, start + 3840u);
  check_equal(jb->packets_lost, 1u);
  check_equal(jitter_buffer_put(jb, &late, 1131), -1);
  check_equal(jb->packets_late, 1u);
  check_equal(jitter_buffer_get_missing(jb, missing, 4, 1131u, 0u), 0);
  check_true(jitter_buffer_is_empty(jb));
  jitter_buffer_destroy(jb);
}

/* =============================================================================
 * Delay Tests
 * ============================================================================= */

void test_jitter_buffer_delay_enforcement(void) {
  /* Two clocks with distinct timestamp origins, one burst arrival.
   * The buffers pace by RTP sampling time, not individual arrival delay. */
  jitter_buffer_t *audio = jitter_buffer_create(48000, 50, 1500);
  jitter_buffer_t *video = jitter_buffer_create(90000, 50, 1500);
  check_not_null(audio);
  check_not_null(video);
  const uint8_t payload[] = {0x01};
  rtp_packet_t a0 = make_packet(10, 48000, payload, sizeof(payload));
  rtp_packet_t a1 = make_packet(11, 48960, payload, sizeof(payload));
  rtp_packet_t v0 = make_packet(20, 90000, payload, sizeof(payload));
  rtp_packet_t v1 = make_packet(21, 91800, payload, sizeof(payload));
  rtp_packet_t v2 = make_packet(22, 91800, payload, sizeof(payload));
  v2.header.marker = 1;
  check_equal(jitter_buffer_put(audio, &a0, 1000), 0);
  check_equal(jitter_buffer_put(audio, &a1, 1000), 0);
  check_equal(jitter_buffer_put(video, &v0, 1000), 0);
  check_equal(jitter_buffer_put(video, &v1, 1000), 0);
  check_equal(jitter_buffer_put(video, &v2, 1000), 0);
  check_equal(jitter_buffer_get_jitter(audio), 1u);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  int marker;
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1049), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1049), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1050), 1);
  check_equal(ts, 48000u);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1050), 1);
  check_equal(ts, 90000u);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1069), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1069), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1070), 1);
  check_equal(ts, 48960u);
  check_equal(jitter_buffer_get_ex(video, out, sizeof(out), &len, &ts, &marker, 1070), 1);
  check_equal(ts, 91800u);
  check_equal(marker, 0);
  check_equal(jitter_buffer_get_ex(video, out, sizeof(out), &len, &ts, &marker, 1070), 1);
  check_equal(ts, 91800u);
  check_equal(marker, 1);
  check_true(jitter_buffer_is_empty(audio));
  check_true(jitter_buffer_is_empty(video));

  /* Explicit reset creates a fresh local clock, even with a lower tick. */
  jitter_buffer_reset(video);
  check_equal(jitter_buffer_get_jitter(video), 0u);
  rtp_packet_t fresh = make_packet(1, 7, payload, sizeof(payload));
  check_equal(jitter_buffer_put(video, &fresh, 2000), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 2049), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 2050), 1);
  check_equal(ts, 7u);
  jitter_buffer_destroy(video);
  jitter_buffer_destroy(audio);
}

void test_jitter_buffer_shared_sender_clock(void) {
  const uint64_t ntp = UINT64_C(0x1234567800000000);
  const char cname[] = "same-sender";
  const uint32_t audio_ssrc = 0x01020304u;
  const uint32_t video_ssrc = 0x05060708u;
  jitter_buffer_t *audio = jitter_buffer_create(48000u, 50u, 1500u);
  jitter_buffer_t *video = jitter_buffer_create(90000u, 50u, 1500u);
  jitter_buffer_t *other = jitter_buffer_create(48000u, 50u, 1500u);
  check_not_null(audio);
  check_not_null(video);
  check_not_null(other);
  if (!audio || !video || !other) goto done;
  jitter_buffer_t *buffers[] = {audio, video, other};
  static const uint8_t payload[] = {0xaa};
  const uint32_t a_ts = UINT32_C(0xfffffff0);
  rtp_packet_t a0 = make_packet(10u, a_ts, payload, sizeof(payload));
  rtp_packet_t a1 = make_packet(11u, a_ts + 960u, payload, sizeof(payload));
  rtp_packet_t v0 = make_packet(20u, 90000u, payload, sizeof(payload));
  rtp_packet_t v1 = make_packet(21u, 91800u, payload, sizeof(payload));
  rtp_packet_t o0 = make_packet(30u, 48000u, payload, sizeof(payload));
  a0.header.ssrc = a1.header.ssrc = audio_ssrc;
  v0.header.ssrc = v1.header.ssrc = video_ssrc;
  o0.header.ssrc = 0x09020304u;

  check_equal(jitter_buffer_put(audio, &a0, 1000u), 0);
  check_equal(jitter_buffer_put(audio, &a1, 1001u), 0);
  check_equal(jitter_buffer_put(video, &v0, 1030u), 0);
  check_equal(jitter_buffer_put(video, &v1, 1031u), 0);
  check_equal(jitter_buffer_put(other, &o0, 1040u), 0);

  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, ntp, a_ts), 0);
  check_equal(jitter_buffer_record_cname(audio, audio_ssrc, cname, sizeof(cname)-1u), 0);
  check_equal(jitter_buffer_record_cname(video, video_ssrc, cname, sizeof(cname)-1u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 0u);
  check_equal(jitter_buffer_record_sender_report(video, audio_ssrc, ntp, 90000u), -1);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, 0u, 90000u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 0u);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, ntp, 90000u), 0);
  check_equal(jitter_buffer_record_cname(other, o0.header.ssrc, "other", 5u), 0);
  check_equal(jitter_buffer_record_sender_report(other, o0.header.ssrc, ntp, 48000u), 0);

  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 2u);
  check_equal(audio->sync_members, 2u);
  check_equal(video->sync_members, 2u);
  check_equal(other->sync_members, 0u);
  check_equal(audio->sync_delay_ms, 30u);
  check_equal(video->sync_delay_ms, 0u);
  check_equal(audio->sync_ntp, video->sync_ntp);
  check_equal(audio->sync_local_ms, 1080);
  check_equal(video->sync_local_ms, 1080);
  double ppm = 123.0;
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), -1);
  int64_t phase = 123;
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 0);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
  check_equal(phase, 0);
  phase = 123;
  check_equal(jitter_buffer_playout_phase_error_ms(other, &phase), -1);
  check_equal(phase, 123);

  /* A stable group is not retimed by periodic SR or a stale report. */
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      ntp + (UINT64_C(1) << 32u), a_ts + 48000u), 0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, ntp, a_ts), 0);
  check_equal(audio->sr_ntp, ntp + (UINT64_C(1) << 32u));
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > -0.01 && ppm < 0.01);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 2u);
  check_equal(audio->sync_delay_ms, 30u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 0);
  /* Opposite accumulated SR phase offsets: the audio RTP clock has
   * advanced 10 ms too far and the video clock 10 ms too little.
   * Keep the original packet deadlines while observing both signs. */
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      ntp + (UINT64_C(2) << 32u), a_ts + 96480u), 0);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc,
      ntp + (UINT64_C(2) << 32u), 90000u + 179100u), 0);
  /* These extreme intervals remain observable as phase offsets,
   * but no longer qualify as a filtered rate measurement. */
  ppm = 123.0;
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), -1);
  check_true(ppm == 123.0);
  /* Duplicate and older reports cannot revive the invalid estimate. */
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc,
      ntp + (UINT64_C(2) << 32u), 90000u), 0);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, ntp, 90000u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 2u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 10);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
  check_equal(phase, -10);
  check_equal(audio->sync_delay_ms, 30u);
  check_equal(video->sync_delay_ms, 0u);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1079u), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1079u), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1080u), 1);
  check_equal(ts, a_ts);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1080u), 1);
  check_equal(ts, 90000u);
  check_equal(jitter_buffer_get(other, out, sizeof(out), &len, &ts, 1089u), 0);
  check_equal(jitter_buffer_get(other, out, sizeof(out), &len, &ts, 1090u), 1);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1099u), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1099u), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1100u), 1);
  check_equal(ts, a_ts + 960u);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1100u), 1);
  check_equal(ts, 91800u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 10);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
  check_equal(phase, -10);

  /* No clock and changed identity dissolve the old group. */
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, 0u, 91800u), 0);
  ppm = 123.0;
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 0u);
  /* Group loss cannot revive the other track's rejected interval. */
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(audio->sync_delay_ms, 0u);
  phase = 123;
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), -1);
  check_equal(phase, 123);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), -1);
  check_equal(phase, 123);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, ntp, 90000u), 0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      ntp + (UINT64_C(3) << 32u), a_ts + 144000u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 2u);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc,
      ntp + (UINT64_C(1) << 32u), 180000u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), 0);
  check_true(ppm > -0.01 && ppm < 0.01);
  check_equal(jitter_buffer_record_cname(video, video_ssrc, "different", 9u), 0);
  check_equal(video->has_sr, 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(video, &ppm), -1);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 0u);

  /* A new source epoch starts local; a 600 ms phase adjustment would
   * exceed the existing maximum delay, so no synchronized group forms. */
  jitter_buffer_reset(audio);
  jitter_buffer_reset(video);
  check_equal(audio->cname_len, 0u);
  check_equal(audio->has_sr, 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_equal(jitter_buffer_put(audio, &a0, 2000u), 0);
  check_equal(jitter_buffer_put(video, &v0, 2600u), 0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, ntp, a_ts), 0);
  check_equal(jitter_buffer_record_sender_report(video, video_ssrc, ntp, 90000u), 0);
  check_equal(jitter_buffer_record_cname(audio, audio_ssrc, cname, sizeof(cname)-1u), 0);
  check_equal(jitter_buffer_record_cname(video, video_ssrc, cname, sizeof(cname)-1u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 3u, 1030u), 0u);
  check_equal(audio->sync_delay_ms, 0u);
  check_equal(video->sync_delay_ms, 0u);

  /* Fractional NTP interval across both NTP and RTP wrap: 2.5 seconds
   * at 48 kHz with 12 excess ticks is exactly +100 ppm. */
  jitter_buffer_reset(audio);
  const uint64_t wrap_ntp = UINT64_C(0xffffffff80000000);
  const uint64_t next_ntp = wrap_ntp + (UINT64_C(5) << 31u);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, wrap_ntp, a_ts), 0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, next_ntp,
      a_ts + 120012u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > 99.99 && ppm < 100.01);
  /* A half-modulus RTP delta cannot be interpreted as a rate. */
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      next_ntp + (UINT64_C(1) << 32u), a_ts + 120012u + UINT32_C(0x80000000)), 0);
  ppm = 123.0;
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_true(ppm == 123.0);
  /* Recover from that interval using the next accepted pair only. */
  const uint32_t last_ts = a_ts + 120012u + UINT32_C(0x80000000);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      next_ntp + (UINT64_C(2) << 32u), last_ts + 48000u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > -0.01 && ppm < 0.01);
  /* A nominal elapsed interval exceeding half a timestamp cycle is
   * ambiguous even if its modular RTP delta happens to be positive. */
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      next_ntp + (UINT64_C(50002) << 32u), last_ts + 96000u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);

  /* Duration weighting: +100 ppm seeds; +300 over 5 s yields
   * 166.6667 ppm; -100 over 20 s yields -11.1111 ppm. */
  jitter_buffer_reset(audio);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc, ntp, a_ts), 0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      ntp + (UINT64_C(10) << 32u), a_ts + 480048u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > 99.99 && ppm < 100.01);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      ntp + (UINT64_C(15) << 32u), a_ts + 480048u + 240072u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > 166.65 && ppm < 166.69);
  const uint32_t filtered_ts = a_ts + 480048u + 240072u + 959904u;
  const uint64_t filtered_ntp = ntp + (UINT64_C(35) << 32u);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      filtered_ntp, filtered_ts), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > -11.13 && ppm < -11.09);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      filtered_ntp, filtered_ts + 96000u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > -11.13 && ppm < -11.09);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      filtered_ntp + (UINT64_C(1) << 32u), filtered_ts + 52800u), 0);
  ppm = 123.0;
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_true(ppm == 123.0);
  check_equal(jitter_buffer_record_sender_report(audio, audio_ssrc,
      filtered_ntp + (UINT64_C(11) << 32u), filtered_ts + 52800u + 480048u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > 99.99 && ppm < 100.01);
done:
  jitter_buffer_destroy(audio);
  jitter_buffer_destroy(video);
  jitter_buffer_destroy(other);
}

void test_jitter_buffer_bounded_clock_slew(void) {
  const uint64_t ntp = UINT64_C(0x1234567800000000);
  const uint32_t a_ts = UINT32_C(0xfffffff0);
  const uint32_t v_ts = 90000u;
  const uint8_t payload[] = {0x33};
  jitter_buffer_t *audio = jitter_buffer_create(48000u, 50u, 1500u);
  jitter_buffer_t *video = jitter_buffer_create(90000u, 50u, 1500u);
  check_not_null(audio);
  check_not_null(video);
  if (!audio || !video) goto done;
  jitter_buffer_t *buffers[] = {audio, video};
  jitter_buffer_set_delay_bounds(video, 10u, 52u);
  rtp_packet_t a = make_packet(10u, a_ts, payload, sizeof(payload));
  rtp_packet_t v = make_packet(20u, v_ts, payload, sizeof(payload));
  a.header.ssrc = 1u;
  v.header.ssrc = 2u;
  check_equal(jitter_buffer_put(audio, &a, 1000u), 0);
  check_equal(jitter_buffer_put(video, &v, 1030u), 0);
  check_equal(jitter_buffer_record_cname(audio, 1u, "av", 2u), 0);
  check_equal(jitter_buffer_record_cname(video, 2u, "av", 2u), 0);
  check_equal(jitter_buffer_record_sender_report(audio, 1u, ntp, a_ts), 0);
  check_equal(jitter_buffer_record_sender_report(video, 2u, ntp, v_ts), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1030u), 2u);
  check_equal(audio->sync_delay_ms, 30u);
  check_equal(video->sync_delay_ms, 0u);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  int64_t phase;
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1080u), 1);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1080u), 1);

  /* +/-100 ppm accumulates +/-1 ms every ten seconds. Verify the
   * corrected actual packet release deadlines on both tracks. */
  for (uint32_t i = 1; i <= 2u; ++i) {
    const uint64_t report_ntp = ntp + ((uint64_t)i * 10u << 32u);
    const uint64_t poll_ms = 1030u + (uint64_t)i * 10000u;
    a.header.sequence = (uint16_t)(10u + i);
    v.header.sequence = (uint16_t)(20u + i);
    a.header.timestamp = a_ts + i * 480048u;
    v.header.timestamp = v_ts + i * 899910u;
    check_equal(jitter_buffer_record_sender_report(audio, 1u, report_ntp, a.header.timestamp), 0);
    check_equal(jitter_buffer_record_sender_report(video, 2u, report_ntp, v.header.timestamp), 0);
    check_equal(jitter_buffer_put(audio, &a, poll_ms - 30u), 0);
    check_equal(jitter_buffer_put(video, &v, poll_ms), 0);
    check_equal(jitter_buffer_synchronize(buffers, 2u, poll_ms), 2u);
    check_equal(audio->sync_delay_ms, 30u - i);
    check_equal(video->sync_delay_ms, i);
    check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
    check_equal(phase, 0);
    check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
    check_equal(phase, 0);
    const uint64_t deadline = poll_ms + 50u;
    check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, deadline - 1u), 0);
    check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, deadline - 1u), 0);
    check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, deadline), 1);
    check_equal(ts, a.header.timestamp);
    check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, deadline), 1);
    check_equal(ts, v.header.timestamp);
  }

  /* A skipped report leaves a two-ms residual. Correct it over
   * successive polls without waiting for a second SR. The video budget
   * is already exhausted; keep its residual visible. */
  const uint64_t report_ntp = ntp + (UINT64_C(40) << 32u);
  check_equal(jitter_buffer_record_sender_report(audio, 1u, report_ntp, a_ts + 4u * 480048u), 0);
  check_equal(jitter_buffer_record_sender_report(video, 2u, report_ntp, v_ts + 4u * 899910u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 41030u), 2u);
  check_equal(audio->sync_delay_ms, 27u);
  check_equal(video->sync_delay_ms, 2u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 1);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
  check_equal(phase, -2);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 41030u), 2u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 41129u), 2u);
  check_equal(audio->sync_delay_ms, 27u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 41130u), 2u);
  check_equal(audio->sync_delay_ms, 26u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 42030u), 2u);
  check_equal(audio->sync_delay_ms, 26u);
  check_equal(video->sync_delay_ms, 2u);

  check_equal(jitter_buffer_record_sender_report(audio, 1u,
      ntp + (UINT64_C(50) << 32u), a_ts + 5u * 480048u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 51030u), 2u);
  check_equal(audio->sync_delay_ms, 25u);
  /* A newly observed target immediately after a correction cannot
   * bypass cadence; the next eligible poll uses the latest target. */
  check_equal(jitter_buffer_record_sender_report(audio, 1u,
      ntp + (UINT64_C(60) << 32u), a_ts + 6u * 480048u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 51031u), 2u);
  check_equal(audio->sync_delay_ms, 25u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 51130u), 2u);
  check_equal(audio->sync_delay_ms, 24u);

  /* A long idle period cannot bank a burst of correction steps. A
   * duplicate report must not refresh its target's observation age. */
  const uint64_t expired_ntp = ntp + (UINT64_C(100) << 32u);
  const uint32_t expired_ts = a_ts + 10u * 480048u;
  check_equal(jitter_buffer_record_sender_report(audio, 1u, expired_ntp, expired_ts), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 101030u), 2u);
  check_equal(audio->sync_delay_ms, 23u);
  check_equal(jitter_buffer_record_sender_report(audio, 1u, expired_ntp, expired_ts), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131030u), 2u);
  check_equal(audio->sync_delay_ms, 23u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131130u), 2u);
  check_equal(audio->sync_delay_ms, 23u);

  /* A newer plausible report resumes correction. An in-range but
   * inconsistent raw sample must not drive the smoothed controller. */
  const uint32_t fresh_ts = a_ts + 11u * 480048u;
  check_equal(jitter_buffer_record_sender_report(audio, 1u,
      ntp + (UINT64_C(110) << 32u), fresh_ts), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131230u), 2u);
  check_equal(audio->sync_delay_ms, 22u);
  check_equal(jitter_buffer_record_sender_report(audio, 1u,
      ntp + (UINT64_C(111) << 32u), fresh_ts + 48048u), 0);
  double ppm;
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), 0);
  check_true(ppm > 181.80 && ppm < 181.84);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131330u), 2u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131430u), 2u);
  check_equal(audio->sync_delay_ms, 22u);
  /* A hard outlier invalidates rather than contaminating the filter. */
  check_equal(jitter_buffer_record_sender_report(audio, 1u,
      ntp + (UINT64_C(112) << 32u), fresh_ts + 48048u + 52800u), 0);
  check_equal(jitter_buffer_sender_rate_error_ppm(audio, &ppm), -1);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131530u), 2u);
  check_equal(audio->sync_delay_ms, 22u);
  check_equal(jitter_buffer_record_sender_report(video, 2u, 0u, v_ts), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 131531u), 0u);
  check_equal(audio->sync_delay_ms, 0u);
  check_equal(video->sync_delay_ms, 0u);
done:
  jitter_buffer_destroy(video);
  jitter_buffer_destroy(audio);
}

void test_jitter_buffer_adaptive_group_delay(void) {
  const uint64_t ntp = UINT64_C(0x1234567800000000);
  const uint8_t payload[] = {0x44};
  jitter_buffer_t *audio = jitter_buffer_create(48000u, 50u, 1500u);
  jitter_buffer_t *video = jitter_buffer_create(90000u, 50u, 1500u);
  check_not_null(audio);
  check_not_null(video);
  if (!audio || !video) goto done;
  jitter_buffer_t *buffers[] = {audio, video};
  jitter_buffer_set_delay_bounds(audio, 10u, 90u);
  rtp_packet_t a = make_packet(10u, 48000u, payload, sizeof(payload));
  rtp_packet_t v = make_packet(20u, 90000u, payload, sizeof(payload));
  a.header.ssrc = 1u;
  v.header.ssrc = 2u;
  check_equal(jitter_buffer_put(audio, &a, 1000u), 0);
  check_equal(jitter_buffer_put(video, &v, 1030u), 0);
  check_equal(jitter_buffer_record_cname(audio, 1u, "av", 2u), 0);
  check_equal(jitter_buffer_record_cname(video, 2u, "av", 2u), 0);
  check_equal(jitter_buffer_record_sender_report(audio, 1u, ntp, 48000u), 0);
  check_equal(jitter_buffer_record_sender_report(video, 2u, ntp, 90000u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1030u), 2u);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  int64_t phase;
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1080u), 1);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1080u), 1);

  /* Audio burst raises its RFC jitter; the common margin must fit
   * audio's 50 + 30 + 10 ms budget and delay video equally. */
  for (uint32_t i = 0; i < 16u; ++i) {
    a.header.sequence = (uint16_t)(11u + i);
    a.header.timestamp = 72000u + i * 4800u;
    check_equal(jitter_buffer_put(audio, &a, 1100u), 0);
  }
  check_true(jitter_buffer_get_jitter(audio) > 20u);
  check_equal(jitter_buffer_get_jitter(video), 0u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1130u), 2u);
  check_equal(audio->adaptive_delay_ms, 5u);
  check_equal(video->adaptive_delay_ms, 5u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1229u), 2u);
  check_equal(audio->adaptive_delay_ms, 5u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1230u), 2u);
  check_equal(audio->adaptive_delay_ms, 10u);
  check_equal(video->adaptive_delay_ms, 10u);
  check_equal(jitter_buffer_get_delay(audio), 90u);
  check_equal(jitter_buffer_get_delay(video), 60u);
  v.header.sequence = 21u;
  v.header.timestamp = 135000u;
  check_equal(jitter_buffer_put(video, &v, 1530u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 1530u), 2u);
  check_equal(jitter_buffer_playout_phase_error_ms(audio, &phase), 0);
  check_equal(phase, 0);
  check_equal(jitter_buffer_playout_phase_error_ms(video, &phase), 0);
  check_equal(phase, 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1589u), 0);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1589u), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 1590u), 1);
  check_equal(ts, 72000u);
  check_equal(jitter_buffer_get(video, out, sizeof(out), &len, &ts, 1590u), 1);
  check_equal(ts, 135000u);

  /* Stable interarrival spacing reduces the jitter estimate. Keep both
   * members fresh before releasing the margin at the slower cadence. */
  for (uint32_t i = 0; i < 80u; ++i) {
    a.header.sequence = (uint16_t)(27u + i);
    a.header.timestamp = 148800u + i * 4800u;
    check_equal(jitter_buffer_put(audio, &a, 1690u + (uint64_t)i * 100u), 0);
  }
  v.header.sequence = 22u;
  v.header.timestamp = 135000u + 8060u * 90u;
  check_equal(jitter_buffer_put(video, &v, 9590u), 0);
  check_true(jitter_buffer_get_jitter(audio) < 5u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 9590u), 2u);
  check_equal(audio->adaptive_delay_ms, 9u);
  check_equal(video->adaptive_delay_ms, 9u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 10589u), 2u);
  check_equal(audio->adaptive_delay_ms, 9u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 10590u), 2u);
  check_equal(audio->adaptive_delay_ms, 8u);
  check_equal(video->adaptive_delay_ms, 8u);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 12590u), 2u);
  check_equal(audio->adaptive_delay_ms, 8u);
  check_equal(video->adaptive_delay_ms, 8u);

  /* No SR is needed for a local track. Reset removes both group and
   * network history; a new burst grows only the local buffer. */
  jitter_buffer_reset(audio);
  a.header.sequence = 1u;
  a.header.timestamp = 48000u;
  check_equal(jitter_buffer_put(audio, &a, 14000u), 0);
  a.header.sequence = 2u;
  a.header.timestamp += 48000u;
  check_equal(jitter_buffer_put(audio, &a, 14000u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 14100u), 0u);
  check_equal(audio->adaptive_delay_ms, 5u);
  check_equal(video->adaptive_delay_ms, 8u);
  check_equal(jitter_buffer_get_delay(audio), 55u);

  /* The actual adaptive margin changes both the repair and playout
   * boundary. With a 500 ms successor timestamp offset and 50 ms
   * floor, equality rejects a 450 ms repair at 100 ms. Fresh observed
   * burst variation adds 5 ms and makes the same gap repairable. */
  jitter_buffer_reset(audio);
  jitter_buffer_set_delay_bounds(audio, 10u, 90u);
  a.header.sequence = 10u;
  a.header.timestamp = 48000u;
  check_equal(jitter_buffer_put(audio, &a, 16000u), 0);
  a.header.sequence = 12u;
  a.header.timestamp = 72000u;
  check_equal(jitter_buffer_put(audio, &a, 16000u), 0);
  uint16_t missing[2];
  check_equal(jitter_buffer_get_missing(audio, missing, 2, 16100u, 450u), 0);
  check_equal(jitter_buffer_synchronize(buffers, 2u, 16100u), 0u);
  check_equal(jitter_buffer_get_delay(audio), 55u);
  check_equal(jitter_buffer_get_missing(audio, missing, 2, 16100u, 450u), 1);
  check_equal(missing[0], 11u);
  check_equal(jitter_buffer_get_missing(audio, missing, 2, 16100u, 455u), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 16554u), 1);
  check_equal(ts, 48000u);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 16554u), 0);
  check_equal(jitter_buffer_get(audio, out, sizeof(out), &len, &ts, 16555u), 1);
  check_equal(ts, 72000u);
  check_equal(audio->packets_lost, 1u);
done:
  jitter_buffer_destroy(video);
  jitter_buffer_destroy(audio);
}

void test_jitter_buffer_set_delay_bounds(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 50, 1500);
  check_not_null(jb);

  jitter_buffer_set_delay_bounds(jb, 20, 200);
  check_equal((uint32_t)(jitter_buffer_get_delay(jb)), (uint32_t)(50)); /* Within bounds */

  /* Create new buffer with delay outside bounds */
  jitter_buffer_t *jb2 = jitter_buffer_create(48000, 10, 1500);
  jitter_buffer_set_delay_bounds(jb2, 20, 200);
  check_equal((uint32_t)(jitter_buffer_get_delay(jb2)), (uint32_t)(20)); /* Clamped to min */

  jitter_buffer_destroy(jb);
  jitter_buffer_destroy(jb2);
}

/* =============================================================================
 * Missing Packet Detection Tests
 * ============================================================================= */

void test_jitter_buffer_get_missing(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 50, 1500);
  check_not_null(jb);
  if (!jb) return;
  uint8_t payload[] = {0x01};
  rtp_packet_t first = make_packet(65534u, 960u, payload, 1);
  rtp_packet_t middle = make_packet(0u, 2880u, payload, 1);
  rtp_packet_t last = make_packet(20u, 4800u, payload, 1);
  check_equal(jitter_buffer_put(jb, &first, 0u), 0);
  check_equal(jitter_buffer_put(jb, &middle, 20u), 0);
  check_equal(jitter_buffer_put(jb, &last, 40u), 0);

  /* The first gap expires at 90 ms, the second at 130 ms. The
   * following packet's deadline, not the newest packet's, bounds each. */
  uint16_t missing[32];
  int count = jitter_buffer_get_missing(jb, missing, 32, 40u, 49u);
  check_equal(count, 20);
  check_equal(missing[0], 65535u);
  check_equal(missing[1], 1u);
  check_equal(missing[19], 19u);
  uint8_t wire[256];
  size_t wire_len = sizeof(wire);
  uint16_t decoded[32];
  int decoded_count = 0;
  uint32_t sender = 0, media = 0;
  check_equal(nack_build_rtcp(1u, 2u, missing, count, wire, &wire_len), 0);
  check_equal(nack_parse_rtcp(wire, wire_len, &sender, &media,
      decoded, &decoded_count, 32), 0);
  check_equal(sender, 1u);
  check_equal(media, 2u);
  check_equal(decoded_count, count);
  for (int i = 0; i < count; ++i) check_equal(decoded[i], missing[i]);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 40u, 50u), 19);
  check_equal(missing[0], 1u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 40u, 90u), 0);

  /* The applied adaptive margin moves the very same expiry used by
   * packet retirement. Unknown RTT never makes an expired gap eligible. */
  jb->adaptive_delay_ms = 10u;
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 40u, 50u), 20);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 140u, 0u), 0);
  uint8_t out[16];
  size_t len;
  uint32_t ts;
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 140u), 1);
  check_equal(ts, 960u);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 140u), 1);
  check_equal(ts, 2880u);
  check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 140u), 1);
  check_equal(ts, 4800u);
  check_equal(jb->packets_lost, 20u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 140u, 0u), 0);
  jitter_buffer_destroy(jb);

  /* A pending retry belongs only to its missing sequence. Exercise
   * sequence wrap, a shorter replacement estimate, new independent
   * gaps, unknown timing, bounded attempts and a still-future deadline. */
  jb = jitter_buffer_create(48000, 300, 1500);
  check_not_null(jb);
  if (!jb) return;
  first = make_packet(65534u, 0u, payload, 1);
  middle = make_packet(0u, 1920u, payload, 1);
  last = make_packet(2u, 3840u, payload, 1);
  check_equal(jitter_buffer_put(jb, &first, 1000u), 0);
  check_equal(jitter_buffer_put(jb, &middle, 1000u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1000u, 40u), 1);
  check_equal(missing[0], 65535u);
  /* Merely selecting a gap must not spend an attempt. */
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1000u, 40u), 1);
  jitter_buffer_record_nack(jb, missing, 1, 1000u, 40u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1010u, 5u), 0);

  check_equal(jitter_buffer_put(jb, &last, 1010u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1010u, 0u), 1);
  check_equal(missing[0], 1u);
  jitter_buffer_record_nack(jb, missing, 1, 1010u, 0u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1039u, 5u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1040u, 5u), 1);
  check_equal(missing[0], 65535u);
  jitter_buffer_record_nack(jb, missing, 1, 1040u, 5u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1059u, 5u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1060u, 5u), 1);
  check_equal(missing[0], 65535u);
  jitter_buffer_record_nack(jb, missing, 1, 1060u, 5u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1109u, 5u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1110u, 5u), 1);
  check_equal(missing[0], 1u);
  jitter_buffer_record_nack(jb, missing, 1, 1110u, 80u);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1189u, 5u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1190u, 5u), 1);
  check_equal(missing[0], 1u);

  /* Its successor is still not due at 1320 ms (deadline 1380).
   * The full repair duration makes it ineligible at equality. */
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1320u, 59u), 1);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1320u, 60u), 0);
  rtp_packet_t recovered = make_packet(65535u, 960u, payload, 1);
  check_equal(jitter_buffer_put(jb, &recovered, 1320u), 0);
  recovered = make_packet(1u, 2880u, payload, 1);
  check_equal(jitter_buffer_put(jb, &recovered, 1320u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 1320u, 5u), 0);
  for (unsigned i = 0; i < 5u; ++i) {
    check_equal(jitter_buffer_get(jb, out, sizeof(out), &len, &ts, 1380u), 1);
    check_equal(ts, i * 960u);
  }
  check_equal(jb->packets_lost, 0u);
  jitter_buffer_reset(jb);
  check_equal(jitter_buffer_put(jb, &first, 2000u), 0);
  check_equal(jitter_buffer_put(jb, &middle, 2000u), 0);
  check_equal(jitter_buffer_get_missing(jb, missing, 32, 2000u, 40u), 1);
  check_equal(missing[0], 65535u);
  jitter_buffer_destroy(jb);
}

/* =============================================================================
 * Reset Test
 * ============================================================================= */

void test_jitter_buffer_reset(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 20, 1500);
  check_not_null(jb);

  uint8_t payload[] = {0x01, 0x02};
  for (int i = 0; i < 5; i++) {
    rtp_packet_t pkt = make_packet(i, i * 960, payload, sizeof(payload));
    jitter_buffer_put(jb, &pkt, i * 10);
  }

  check_equal((int)(jitter_buffer_get_count(jb)), (int)(5));

  jitter_buffer_reset(jb);

  check_equal((int)(jitter_buffer_get_count(jb)), (int)(0));
  check_true(jitter_buffer_is_empty(jb));

  jitter_buffer_destroy(jb);
}

/* =============================================================================
 * Peek Test
 * ============================================================================= */

void test_jitter_buffer_peek(void) {
  jitter_buffer_t *jb = jitter_buffer_create(48000, 0, 1500);
  check_not_null(jb);

  uint8_t payload[] = {0xAB};
  rtp_packet_t pkt = make_packet(42, 12345, payload, 1);
  jitter_buffer_put(jb, &pkt, 0);

  uint32_t ts;
  int result = jitter_buffer_peek(jb, &ts);
  check_equal((int)(result), (int)(1));
  check_equal((uint32_t)(ts), (uint32_t)(12345));

  /* Packet should still be there */
  check_equal((int)(jitter_buffer_get_count(jb)), (int)(1));

  jitter_buffer_destroy(jb);
}

/* =============================================================================
 * Main
 * ============================================================================= */

spec("test_jitter_buffer") {
  before_each() { setUp(); }
  after_each() { tearDown(); }

  /* Creation/Destruction */
  it("test_jitter_buffer_create") { test_jitter_buffer_create(); };
  it("test_jitter_buffer_create_null_on_zero") { test_jitter_buffer_create_null_on_zero(); };

  /* Put/Get */
  it("test_jitter_buffer_put_single") { test_jitter_buffer_put_single(); };
  it("test_jitter_buffer_put_get_sequence") { test_jitter_buffer_put_get_sequence(); };
  it("test_jitter_buffer_get_ex_returns_marker") { test_jitter_buffer_get_ex_returns_marker(); };
  it("test_jitter_buffer_reorder") { test_jitter_buffer_reorder(); };
  it("test_jitter_buffer_duplicate") { test_jitter_buffer_duplicate(); };
  it("test_jitter_buffer_late_packet") { test_jitter_buffer_late_packet(); };

  /* Delay */
  it("test_jitter_buffer_delay_enforcement") { test_jitter_buffer_delay_enforcement(); };
  it("aligns authenticated CNAME/SR tracks within the playout budget") { test_jitter_buffer_shared_sender_clock(); };
  it("slews fresh SR pairs within the group delay budget") { test_jitter_buffer_bounded_clock_slew(); };
  it("adapts network delay without changing group clock phase") { test_jitter_buffer_adaptive_group_delay(); };
  it("test_jitter_buffer_set_delay_bounds") { test_jitter_buffer_set_delay_bounds(); };

  /* Missing Packets */
  it("test_jitter_buffer_get_missing") { test_jitter_buffer_get_missing(); };

  /* Reset */
  it("test_jitter_buffer_reset") { test_jitter_buffer_reset(); };

  /* Peek */
  it("test_jitter_buffer_peek") { test_jitter_buffer_peek(); };
}
