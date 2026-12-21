#pragma once
#include "whep_udp_proxy.h"
#include "turbo_media_webrtc.h"
#include "turbo_media_webrtc_backend.h"
#include "turbo_peer_connection.h"
#include "turbo_srtp.h"
#include <turbo_rtp_packet.h>
#include <turbo_rtsp_rtp.h>
#include <turbo_rtcp_cname.h>
#include <turbo_sdp.h>
#include <ice/salts_ice.h>
#include <core/clock.h>
#include <core/platform.h>
#include <core/uuid.h>
#include <tinytest.h>
#include <threads/threads.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TURBO_MEDIA_HAS_WEBRTC

#define CHECK_KEY(key, expected_vhost, expected_app, expected_stream) \
    do {                                                             \
        check_equal((key).vhost, (expected_vhost));                 \
        check_equal((key).app, (expected_app));                     \
        check_equal((key).stream, (expected_stream));               \
    } while (0)

#define RTC_TEST_ANSWER "v=0\r\n"
#define RTC_TEST_OFFER "v=0\r\n"

typedef struct {
    int mode;
    int emit_connected;
    int fail_send;
    int create_count;
    int destroy_count;
    int add_send_track_count;
    int start_track_count;
    atomic_int send_count;
    int pump_count;
    int ice_count;
    int last_sent_track_id;
    size_t last_sent_size;
    uint8_t last_sent_byte;
} rtc_fake_state_t;

struct turbo_media_webrtc_backend_track_s {
    turbo_media_webrtc_backend_track_info_t info;
};

struct turbo_media_webrtc_backend_peer_s {
    turbo_media_webrtc_backend_config_t config;
    turbo_media_webrtc_backend_track_t tracks[8];
    size_t track_count;
};

static rtc_fake_state_t rtc_fake;
static turbo_media_webrtc_backend_peer_t *rtc_fake_peer;

static turbo_media_webrtc_backend_peer_t *rtc_fake_create(
    const turbo_media_webrtc_backend_config_t *config) {
    turbo_media_webrtc_backend_peer_t *peer;

    if (!config) return NULL;
    peer = (turbo_media_webrtc_backend_peer_t *)calloc(1, sizeof(*peer));
    if (!peer) return NULL;
    peer->config = *config;
    rtc_fake.create_count++;
    rtc_fake_peer = peer;
    return peer;
}

static void rtc_fake_destroy(turbo_media_webrtc_backend_peer_t *peer) {
    if (!peer) return;
    rtc_fake.destroy_count++;
    if (rtc_fake_peer == peer) rtc_fake_peer = NULL;
    free(peer);
}

typedef struct {
    turbo_media_server_runtime_t *runtime;
    turbo_media_source_key_t key;
    int source_alive_during_destroy;
    int rtp_during_destroy_rc;
} rtc_destroy_order_probe_t;

static rtc_destroy_order_probe_t *rtc_destroy_probe;

static void rtc_fake_destroy_active_peer(turbo_media_webrtc_backend_peer_t *peer) {
    if (peer && rtc_destroy_probe) {
        turbo_media_track_metadata_t tracks[8];
        turbo_media_source_description_t desc;
        static const uint8_t rtp_pkt[] = {
            0x80, 0xE6, 0x00, 0x01,
            0x00, 0x01, 0x5F, 0x90,
            0x01, 0x02, 0x03, 0x04,
            0x65, 0x88
        };
        rtc_destroy_probe->source_alive_during_destroy =
            turbo_media_server_runtime_describe_source(
                rtc_destroy_probe->runtime, &rtc_destroy_probe->key,
                tracks, 8, &desc) == TURBO_MEDIA_OK;
        /* Simulate in-flight backend callbacks during teardown: both must be
         * safely ignored because session->closing is already set. */
        peer->config.on_state(
            peer->config.user_data, TURBO_MEDIA_WEBRTC_PEER_FAILED);
        rtc_destroy_probe->rtp_during_destroy_rc = peer->config.on_rtp(
            peer->config.user_data, &peer->tracks[0], rtp_pkt, sizeof(rtp_pkt));
    }
    rtc_fake_destroy(peer);
}

static int rtc_fake_add_send_track(
    turbo_media_webrtc_backend_peer_t *peer,
    const turbo_media_webrtc_backend_track_info_t *info,
    turbo_media_webrtc_backend_track_t **track) {
    if (!peer || !info || !track || peer->track_count >= 8) return -1;
    peer->tracks[peer->track_count].info = *info;
    *track = &peer->tracks[peer->track_count++];
    rtc_fake.add_send_track_count++;
    return 0;
}

static int rtc_fake_set_remote_offer(turbo_media_webrtc_backend_peer_t *peer,
                                     const char *offer_sdp) {
    turbo_media_webrtc_backend_track_t *track;

    if (!peer || !offer_sdp || strcmp(offer_sdp, RTC_TEST_OFFER) != 0) return -1;
    if (rtc_fake.mode != TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER) return 0;
    if (peer->track_count >= 8) return -1;

    track = &peer->tracks[peer->track_count++];
    memset(track, 0, sizeof(*track));
    track->info.track_id = 0;
    track->info.type = TURBO_MEDIA_WEBRTC_BACKEND_TRACK_VIDEO;
    strcpy(track->info.codec_name, "h264");
    track->info.payload_type = 102;
    track->info.clock_rate = 90000;
    return peer->config.on_remote_track(
        peer->config.user_data, track, &track->info);
}

static int rtc_fake_create_answer(turbo_media_webrtc_backend_peer_t *peer,
                                  char *answer_sdp,
                                  size_t answer_sdp_capacity,
                                  size_t *answer_sdp_length) {
    size_t length = strlen(RTC_TEST_ANSWER);

    if (!peer || !answer_sdp || answer_sdp_capacity <= length) return -1;
    memcpy(answer_sdp, RTC_TEST_ANSWER, length + 1);
    if (answer_sdp_length) *answer_sdp_length = length;
    if (peer->config.on_ice_candidate) {
        peer->config.on_ice_candidate(
            peer->config.user_data, "candidate:test");
    }
    return 0;
}

static int rtc_fake_add_ice_candidate(turbo_media_webrtc_backend_peer_t *peer,
                                      const char *candidate) {
    if (!peer || !candidate || strcmp(candidate, "candidate:remote") != 0) return -1;
    rtc_fake.ice_count++;
    return 0;
}

static int rtc_fake_start_track(turbo_media_webrtc_backend_track_t *track) {
    if (!track) return -1;
    rtc_fake.start_track_count++;
    return 0;
}

static int rtc_fake_send_rtp(turbo_media_webrtc_backend_track_t *track,
                             uint8_t *packet, size_t packet_len,
                             uint64_t sender_ntp, int has_sender_ntp) {
    (void)sender_ntp;
    (void)has_sender_ntp;
    if (!track || !packet || packet_len == 0 || rtc_fake.fail_send) return -1;
    rtc_fake.last_sent_track_id = track->info.track_id;
    rtc_fake.last_sent_size = packet_len;
    rtc_fake.last_sent_byte = packet[packet_len - 1];
    atomic_fetch_add_explicit(&rtc_fake.send_count, 1, memory_order_release);
    return 0;
}

static int rtc_fake_pump(turbo_media_webrtc_backend_peer_t *peer) {
    if (!peer) return -1;
    rtc_fake.pump_count++;
    if (rtc_fake.emit_connected) {
        rtc_fake.emit_connected = 0;
        peer->config.on_state(
            peer->config.user_data, TURBO_MEDIA_WEBRTC_PEER_CONNECTED);
    }
    return 0;
}

static int rtc_fake_reject_pump(turbo_media_webrtc_backend_peer_t *peer) {
    (void)peer;
    return -1;
}

static int rtc_fake_apply_ice_sdpfrag(turbo_media_webrtc_backend_peer_t *peer,
    const char *fragment, size_t fragment_len, char *answer, size_t answer_capacity) {
    (void)peer;
    (void)fragment;
    (void)fragment_len;
    (void)answer;
    (void)answer_capacity;
    /* The native fixture exercises actual fragment negotiation. */
    return -1;
}

static const turbo_media_webrtc_backend_ops_t rtc_fake_ops = {
    rtc_fake_create,
    rtc_fake_destroy,
    rtc_fake_add_send_track,
    rtc_fake_set_remote_offer,
    rtc_fake_create_answer,
    rtc_fake_add_ice_candidate,
    rtc_fake_apply_ice_sdpfrag,
    rtc_fake_start_track,
    rtc_fake_send_rtp,
    rtc_fake_pump
};

static int rtc_fake_emit_rtp(const uint8_t *packet, size_t packet_len) {
    if (!rtc_fake_peer || rtc_fake_peer->track_count == 0) return -1;
    return rtc_fake_peer->config.on_rtp(
        rtc_fake_peer->config.user_data,
        &rtc_fake_peer->tracks[0],
        packet,
        packet_len);
}

typedef struct {
    int count;
    int error;
    int track_id;
    int64_t pts;
    uint64_t sender_ntp;
    int has_sender_ntp;
    int is_keyframe;
} rtc_capture_t;

static int rtc_capture_frame(const turbo_media_frame_t *frame,
                             void *user_data) {
    rtc_capture_t *capture = (rtc_capture_t *)user_data;

    capture->count++;
    capture->track_id = frame->track_id;
    capture->pts = frame->pts;
    capture->sender_ntp = frame->sender_ntp;
    capture->has_sender_ntp = frame->has_sender_ntp;
    capture->is_keyframe = frame->is_keyframe;
    return TURBO_MEDIA_OK;
}

static void rtc_capture_terminal(int status, void *context) {
    rtc_capture_t *capture = context;
    capture->error = status;
}

/* Record both admitted media rounds. The first SR may arrive before
 * the first RTP on a negotiated SSRC, so test the actual owner metadata
 * rather than assuming that every first packet is unanchored. */
typedef struct {
    rtc_capture_t rounds[2][2]; /* round, source track id */
    atomic_uint counts[2];
    int error;
} rtc_native_clock_capture_t;

static int rtc_native_clock_frame(const turbo_media_frame_t *frame, void *context) {
    rtc_native_clock_capture_t *capture = context;
    if (frame->track_id < 0 || frame->track_id >= 2)
        return TURBO_MEDIA_ERR_INVALID;
    const unsigned id = (unsigned)frame->track_id;
    const unsigned round = atomic_load_explicit(&capture->counts[id], memory_order_relaxed);
    if (round >= 2u) return TURBO_MEDIA_ERR_FULL;
    const int rc = rtc_capture_frame(frame, &capture->rounds[round][id]);
    if (rc == TURBO_MEDIA_OK)
        atomic_store_explicit(&capture->counts[id], round + 1u, memory_order_release);
    return rc;
}

static void rtc_native_clock_terminal(int status, void *context) {
    rtc_native_clock_capture_t *capture = context;
    capture->error = status;
}

typedef struct {
    int ice_count;
    int state_count;
    turbo_media_webrtc_peer_state_t last_state;
} rtc_event_capture_t;

static void rtc_capture_ice(turbo_media_webrtc_session_t *session,
                            const char *candidate,
                            void *user_data) {
    rtc_event_capture_t *capture = (rtc_event_capture_t *)user_data;

    check_not_null(session);
    check_equal(candidate, "candidate:test");
    capture->ice_count++;
}

static void rtc_capture_state(turbo_media_webrtc_session_t *session,
                              turbo_media_webrtc_peer_state_t state,
                              void *user_data) {
    rtc_event_capture_t *capture = (rtc_event_capture_t *)user_data;

    check_not_null(session);
    capture->state_count++;
    capture->last_state = state;
}

static turbo_media_track_info_t rtc_h264_track(void) {
    turbo_media_track_info_t track;

    memset(&track, 0, sizeof(track));
    track.track_id = 0;
    track.type = TURBO_MEDIA_TRACK_VIDEO;
    strcpy(track.codec_name, "h264");
    track.payload_type = 102;
    track.clock_rate = 90000;
    return track;
}

static turbo_media_server_runtime_t *rtc_test_runtime_create(size_t max_sources, size_t max_subscribers) {
    const turbo_media_server_config_t config = {
        .max_sources = max_sources, .command_capacity = 32, .max_frame_bytes = 1024u * 1024u,
        .source_config = {.max_tracks = 8, .max_subscribers = max_subscribers, .gop_capacity = 16}
    };
    return turbo_media_server_runtime_create(&config);
}

static void rtc_reset_fake(turbo_media_webrtc_role_t mode) {
    memset(&rtc_fake, 0, sizeof(rtc_fake));
    atomic_init(&rtc_fake.send_count, 0);
    rtc_fake.mode = mode;
    rtc_fake.last_sent_track_id = -1;
    rtc_fake_peer = NULL;
}

#endif
