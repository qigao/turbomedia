#include "whep_udp_proxy.h"
#include "turbo_media_webrtc.h"
#include "turbo_media_webrtc_backend.h"
#include "turbo_pipeline.h"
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

typedef struct {
    turbo_pipeline_t *pipeline;
    turbo_pipeline_status_t status;
    turbo_pipeline_error_t error;
} rtc_pipeline_run_t;

static void rtc_run_pipeline(void *parameter) {
    rtc_pipeline_run_t *run = (rtc_pipeline_run_t *)parameter;
    run->status = turbo_pipeline_run(run->pipeline, &run->error);
}

/* SDP is exchanged directly; actual media uses native ICE/DTLS/SRTP. */
enum { RTC_RTSP_PORT = 20619, RTC_RTSP_REVERSE_PORT = 20620,
       RTC_RTSP_BOUNDED_PORT = 20621, RTC_NATIVE_TIMEOUT_MS = 10000 };
typedef struct {
    const uint8_t *payload;
    size_t payload_len;
    uint32_t timestamp;
    uint8_t payload_type;
    uint8_t marker;
} rtc_native_packet_expectation_t;

typedef struct {
    rtc_native_packet_expectation_t expected[3];
    unsigned expected_count;
    atomic_uint packets;
    atomic_uint mismatches;
    atomic_uint rtp_ssrc;
    atomic_uint unmapped_reports;
    atomic_uint mapped_reports;
    atomic_uint report_mismatches;
    atomic_uint cname_reports;
    atomic_uint cname_mismatches;
    uint32_t expected_ssrc;
    char expected_cname[SALTS_UUID_STRING_SIZE];
    uint64_t expected_sender_ntp;
    uint32_t expected_sender_timestamp;
    uint32_t clock_rate;
    /* The final WHEP repair episode's decoded output is observed on
     * the controller's media poll, independently of arrival callbacks. */
    uint32_t repair_first_ts;
    unsigned repair_frames;
    int repair_decode_error;
    uint32_t suppressed_first_ts;
    unsigned suppressed_frames;
    int suppressed_decode_error;
    uint32_t burst_first_ts;
    unsigned burst_frames;
    int burst_decode_error;
} rtc_native_track_capture_t;

typedef struct {
    atomic_int state;
    rtc_native_track_capture_t video;
    rtc_native_track_capture_t audio;
} rtc_native_capture_t;

static void rtc_native_capture_init(rtc_native_capture_t *capture) {
    atomic_init(&capture->state, TURBO_PEER_STATE_NEW);
    atomic_init(&capture->video.packets, 0u);
    atomic_init(&capture->video.mismatches, 0u);
    atomic_init(&capture->audio.packets, 0u);
    atomic_init(&capture->audio.mismatches, 0u);
    rtc_native_track_capture_t *tracks[] = {&capture->video, &capture->audio};
    for (size_t i = 0; i < 2u; ++i) {
        atomic_init(&tracks[i]->rtp_ssrc, 0u);
        atomic_init(&tracks[i]->unmapped_reports, 0u);
        atomic_init(&tracks[i]->mapped_reports, 0u);
        atomic_init(&tracks[i]->report_mismatches, 0u);
        atomic_init(&tracks[i]->cname_reports, 0u);
        atomic_init(&tracks[i]->cname_mismatches, 0u);
    }
}

static void rtc_native_state(turbo_peer_connection_t *peer,
    turbo_peer_state_t state, void *context) {
    (void)peer;
    rtc_native_capture_t *capture = context;
    atomic_store_explicit(&capture->state, (int)state, memory_order_release);
}

static void rtc_native_record_rtp(rtc_native_track_capture_t *capture,
    const uint8_t *packet, size_t bytes) {
    const unsigned index = atomic_load_explicit(&capture->packets, memory_order_relaxed);
    rtp_packet_t parsed;
    /* Each track has one receive owner. The expectations remain immutable
     * throughout the connection, including subsequent publication rounds. */
    if (index >= capture->expected_count ||
        rtp_packet_parse(&parsed, packet, bytes) != 0 ||
        parsed.header.payload_type != capture->expected[index].payload_type ||
        parsed.header.marker != capture->expected[index].marker ||
        parsed.header.timestamp != capture->expected[index].timestamp ||
        parsed.payload_len != capture->expected[index].payload_len ||
        memcmp(parsed.payload, capture->expected[index].payload,
               capture->expected[index].payload_len) != 0) {
        atomic_fetch_add_explicit(&capture->mismatches, 1u, memory_order_relaxed);
    } else {
        const unsigned previous = atomic_load_explicit(&capture->rtp_ssrc, memory_order_relaxed);
        if ((previous && previous != parsed.header.ssrc) ||
            (capture->expected_ssrc && capture->expected_ssrc != parsed.header.ssrc))
            atomic_fetch_add_explicit(&capture->mismatches, 1u, memory_order_relaxed);
        atomic_store_explicit(&capture->rtp_ssrc, parsed.header.ssrc, memory_order_release);
    }
    atomic_fetch_add_explicit(&capture->packets, 1u, memory_order_release);
}

static void rtc_native_rtp(turbo_media_track_t *track, const uint8_t *packet,
    size_t bytes, void *context) {
    (void)track;
    rtc_native_record_rtp(context, packet, bytes);
}

/* Observe the authenticated outbound report on the real receiving peer.
 * Back-project to the known upstream RTP/NTP pair. The egress SR must
 * use the same SSRC as its rewritten RTP and preserve the clock relation. */
static void rtc_native_sender_report(turbo_media_track_t *track,
    uint32_t ssrc, uint64_t ntp, uint32_t rtp_timestamp, void *context) {
    rtc_native_track_capture_t *capture = context;
    (void)track;
    if (!capture->clock_rate) return;
    if (ssrc != atomic_load_explicit(&capture->rtp_ssrc, memory_order_acquire)) {
        atomic_fetch_add_explicit(&capture->report_mismatches, 1u, memory_order_relaxed);
        return;
    }
    if (!ntp) {
        atomic_fetch_add_explicit(&capture->unmapped_reports, 1u, memory_order_release);
        return;
    }
    const uint32_t ticks = rtp_timestamp - capture->expected_sender_timestamp;
    if (ticks >= UINT32_C(0x80000000)) {
        atomic_fetch_add_explicit(&capture->report_mismatches, 1u, memory_order_relaxed);
        return;
    }
    const uint64_t expected = capture->expected_sender_ntp +
        ((uint64_t)ticks << 32u) / capture->clock_rate;
    const uint64_t difference = ntp > expected ? ntp - expected : expected - ntp;
    if (difference > 1u)
        atomic_fetch_add_explicit(&capture->report_mismatches, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&capture->mapped_reports, 1u, memory_order_release);
}

/* Capture the signaled UUID before starting the receiver. Distinct
 * tracks must have distinct SSRCs but share the same context CNAME. */
static int rtc_native_expect_cname(rtc_native_capture_t *capture, const char *answer) {
    sdp_session_t *sdp = calloc(1, sizeof(*sdp));
    if (!sdp) return -1;
    int rc = -1;
    unsigned seen = 0;
    if (sdp_parse(answer, strlen(answer), sdp) < 0) goto done;
    for (int i = 0; i < sdp->media_count; ++i) {
        const sdp_media_t *media = &sdp->media[i];
        rtc_native_track_capture_t *track;
        unsigned bit;
        if (media->type == SDP_MEDIA_VIDEO) {
            track = &capture->video;
            bit = 1u;
        } else if (media->type == SDP_MEDIA_AUDIO) {
            track = &capture->audio;
            bit = 2u;
        } else {
            continue;
        }
        if (seen & bit) goto done;
        for (int j = 0; j < media->ssrc_count; ++j) {
            const sdp_ssrc_t *entry = &media->ssrcs[j];
            if (!entry->cname[0]) continue;
            unsigned char uuid[SALTS_UUID_SIZE];
            const size_t len = strlen(entry->cname);
            if (!entry->ssrc || len != sizeof(track->expected_cname)-1u ||
                uuid_parse_text(entry->cname, uuid) != 0 ||
                (seen & bit))
                goto done;
            memcpy(track->expected_cname, entry->cname, len+1u);
            track->expected_ssrc = entry->ssrc;
            seen |= bit;
        }
        if (!(seen & bit)) goto done;
    }
    if (seen == 3u && capture->video.expected_ssrc != capture->audio.expected_ssrc &&
        strcmp(capture->video.expected_cname, capture->audio.expected_cname) == 0)
        rc = 0;
done:
    free(sdp);
    return rc;
}

/* Called only by the native authenticated RTCP decoder, not SDP. */
static void rtc_native_cname(turbo_media_track_t *track, uint32_t ssrc,
    const char *cname, size_t cname_len, void *context) {
    rtc_native_track_capture_t *capture = context;
    (void)track;
    if (!capture->expected_cname[0]) return;
    if (ssrc != capture->expected_ssrc ||
        cname_len != strlen(capture->expected_cname) ||
        memcmp(cname, capture->expected_cname, cname_len) != 0)
        atomic_fetch_add_explicit(&capture->cname_mismatches, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&capture->cname_reports, 1u, memory_order_release);
}

static int rtc_native_wait_sender_reports(turbo_media_webrtc_session_t *session,
    turbo_peer_connection_t *remote, rtc_native_capture_t *capture, int mapped) {
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(remote);
    if (!ctx || turbo_media_get_track_count(ctx) != 2)
        return TURBO_MEDIA_ERR_STATE;
    const uint64_t start = monotonic_ms();
    do {
        turbo_peer_connection_poll(remote);
        const int rc = turbo_media_webrtc_session_pump(session);
        if (rc != TURBO_MEDIA_OK) return rc;
        if (atomic_load_explicit(&capture->video.report_mismatches, memory_order_acquire) ||
            atomic_load_explicit(&capture->audio.report_mismatches, memory_order_acquire) ||
            atomic_load_explicit(&capture->video.cname_mismatches, memory_order_acquire) ||
            atomic_load_explicit(&capture->audio.cname_mismatches, memory_order_acquire))
            return TURBO_MEDIA_ERR_STATE;
        const int track0_sync = turbo_media_track_playout_synchronized(turbo_media_get_track(ctx, 0));
        const int track1_sync = turbo_media_track_playout_synchronized(turbo_media_get_track(ctx, 1));
        int64_t phase0 = 0, phase1 = 0;
        const int phase0_status = turbo_media_track_playout_phase_error_ms(
            turbo_media_get_track(ctx, 0), &phase0);
        const int phase1_status = turbo_media_track_playout_phase_error_ms(
            turbo_media_get_track(ctx, 1), &phase1);
        double ppm0 = 0.0, ppm1 = 0.0;
        const int rate0_status = turbo_media_track_sender_rate_error_ppm(
            turbo_media_get_track(ctx, 0), &ppm0);
        const int rate1_status = turbo_media_track_sender_rate_error_ppm(
            turbo_media_get_track(ctx, 1), &ppm1);
        if (!mapped &&
            (atomic_load_explicit(&capture->video.mapped_reports, memory_order_acquire) ||
             atomic_load_explicit(&capture->audio.mapped_reports, memory_order_acquire) ||
             track0_sync || track1_sync || phase0_status == 0 || phase1_status == 0 ||
             rate0_status == 0 || rate1_status == 0))
            return TURBO_MEDIA_ERR_STATE;
        uint32_t path_rtt = 0, path_age = 0;
        uint64_t path_generation = 0;
        const int path_status = turbo_media_get_path_rtt(ctx, &path_rtt,
            &path_age, &path_generation);
        if (atomic_load_explicit(mapped ? &capture->video.mapped_reports :
                &capture->video.unmapped_reports, memory_order_acquire) &&
            atomic_load_explicit(mapped ? &capture->audio.mapped_reports :
                &capture->audio.unmapped_reports, memory_order_acquire) &&
            atomic_load_explicit(&capture->video.cname_reports, memory_order_acquire) >=
                atomic_load_explicit(&capture->video.unmapped_reports, memory_order_acquire) +
                atomic_load_explicit(&capture->video.mapped_reports, memory_order_acquire) &&
            atomic_load_explicit(&capture->audio.cname_reports, memory_order_acquire) >=
                atomic_load_explicit(&capture->audio.unmapped_reports, memory_order_acquire) +
                atomic_load_explicit(&capture->audio.mapped_reports, memory_order_acquire) &&
            (!mapped || (track0_sync && track1_sync &&
                phase0_status == 0 && phase1_status == 0 &&
                path_status == 0 && path_generation != 0 &&
                path_age < 30000u && path_rtt < 30000u)))
            return TURBO_MEDIA_OK;
        sleep_ms(1);
    } while (monotonic_ms() - start < RTC_NATIVE_TIMEOUT_MS);
    return TURBO_MEDIA_ERR_STATE;
}

/* Use the canonical SDP parser/generator. Select the same IPv4 loopback
 * candidate on every BUNDLE member; discard alternatives so the agents
 * cannot nominate an unimpeded path. Return the actual endpoint port. */
static int rtc_whep_proxy_rewrite_sdp(char *text, size_t capacity,
    uint16_t proxy_port, uint16_t *endpoint_port) {
    sdp_session_t *sdp = calloc(1, sizeof(*sdp));
    if (!sdp) return -1;
    int rc = -1;
    uint16_t port = 0;
    if (sdp_parse(text, strlen(text), sdp) != 0 || sdp->media_count < 1)
        goto done;
    for (int i = 0; i < sdp->media_count; ++i) {
        sdp_media_t *media = &sdp->media[i];
        ice_candidate_t candidate;
        int found = 0;
        for (int j = 0; j < media->candidate_count; ++j) {
            if (ice_candidate_parse(media->candidates[j], &candidate) != 0)
                goto done;
            if (candidate.component_id == 1 &&
                candidate.transport == ICE_TRANSPORT_UDP &&
                candidate.type == ICE_CANDIDATE_TYPE_HOST &&
                strcmp(candidate.ip, "127.0.0.1") == 0) {
                found = 1;
                break;
            }
        }
        if (!found || !candidate.port || (port && candidate.port != port)) goto done;
        port = candidate.port;
        candidate.port = proxy_port;
        int length = ice_candidate_to_sdp(&candidate, media->candidates[0],
                                         sizeof(media->candidates[0]));
        if (length <= 0 || (size_t)length >= sizeof(media->candidates[0])) goto done;
        media->candidate_count = 1;
    }
    if (sdp_generate(sdp, text, capacity) <= 0) goto done;
    *endpoint_port = port;
    rc = 0;
done:
    free(sdp);
    return rc;
}

/* Capture only transport-delivered encrypted media in the final
 * WHEP episode. The existing DC owner is the single producer and the
 * test controller is the sole media feed/timer owner. No production
 * transport hook or impairment mode is needed. */
enum { RTC_WHEP_WIRE_CAPACITY = 32, RTC_WHEP_DATAGRAM_CAPACITY = 2048 };
typedef struct {
    size_t len;
    uint8_t bytes[RTC_WHEP_DATAGRAM_CAPACITY];
} rtc_whep_datagram_t;
typedef struct {
    atomic_uint published;
    atomic_int overflow;
    rtc_whep_datagram_t packets[RTC_WHEP_WIRE_CAPACITY];
} rtc_whep_wire_t;

static void rtc_whep_capture_wire(void *user_data, const uint8_t *data, size_t len) {
    rtc_whep_wire_t *wire = user_data;
    const unsigned index = atomic_load_explicit(&wire->published, memory_order_relaxed);
    if (index >= RTC_WHEP_WIRE_CAPACITY || len > RTC_WHEP_DATAGRAM_CAPACITY) {
        atomic_store_explicit(&wire->overflow, 1, memory_order_release);
        return;
    }
    wire->packets[index].len = len;
    memcpy(wire->packets[index].bytes, data, len);
    atomic_store_explicit(&wire->published, index + 1u, memory_order_release);
}

static void rtc_whep_repair_pcm(turbo_media_track_t *track, const uint8_t *data,
    size_t len, uint64_t timestamp, void *context) {
    rtc_native_track_capture_t *capture = context;
    (void)track;
    (void)data;
    if (timestamp < capture->repair_first_ts) return;
    if (capture->repair_frames >= 3u ||
        timestamp != (uint64_t)capture->repair_first_ts + capture->repair_frames * 960u ||
        len != 3840u) {
        capture->repair_decode_error = 1;
        return;
    }
    ++capture->repair_frames;
}

static int rtc_whep_qualify_repair(turbo_media_webrtc_session_t *session,
    turbo_peer_connection_t *remote, turbo_rtsp_client_t *publisher,
    rtc_native_track_capture_t *capture, uint64_t initial_send_ms) {
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(remote);
    turbo_dc_peer_t *dc = turbo_peer_connection_get_dc_peer(remote);
    turbo_media_track_t *audio = turbo_media_get_track(ctx, 0);
    uint32_t rtt, age;
    uint64_t generation;
    if (!audio || turbo_media_track_get_type(audio) != TURBO_RTC_MEDIA_TRACK_AUDIO ||
        turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) != 0 ||
        !generation || age >= 30000u || rtt < RTC_WHEP_MIN_RTT_MS || rtt >= 400u) {
        fprintf(stderr, "WHEP repair: no qualifying audio/path RTT\n");
        return TURBO_MEDIA_ERR_STATE;
    }

    rtc_whep_wire_t wire;
    atomic_init(&wire.published, 0u);
    atomic_init(&wire.overflow, 0);
    unsigned consumed = 0;
    const rtc_whep_datagram_t *original = NULL;
    uint16_t first_seq = 0, lost_seq = 0, third_seq = 0;
    unsigned delivered = 0;
    int repaired = 0;
    int result = TURBO_MEDIA_ERR_STATE;
    const char *stage = "publish burst";

    /* Quiesce the previous raw observer before the final episode. The
     * original two-packet SR/CNAME assertions remain unchanged. */
    turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    turbo_media_track_on_rtp_packet(audio, NULL);
    turbo_dc_peer_set_transport_data_handler(dc, rtc_whep_capture_wire, &wire);
    /* Publish a short burst ahead of its RTP playout time. Derive the
     * RTP epoch from the first published audio packet, with explicit
     * 750 ms headroom for the deliberately delayed bidirectional path. */
    capture->repair_first_ts = 48000u +
        (uint32_t)((monotonic_ms() - initial_send_ms + 750u) * 48u);
    turbo_media_track_on_frame(audio, rtc_whep_repair_pcm);

    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t ts = capture->repair_first_ts + i * 960u;
        uint8_t packet[] = {0x80u, 0xe1u, 0u, (uint8_t)(4u + i),
            (uint8_t)(ts >> 24u), (uint8_t)(ts >> 16u), (uint8_t)(ts >> 8u), (uint8_t)ts,
            5u, 6u, 7u, 8u, 0xf8u, 0xffu, 0xfeu};
        if (turbo_rtsp_client_send_interleaved_frame(publisher, 2u, packet,
                sizeof(packet)) != 0) goto done;
    }

    const uint64_t deadline = monotonic_ms() + 3000u;
    do {
        stage = "pump sender";
        if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire))
            goto done;
        stage = "receive encrypted wire";
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 4u) goto done;
            if (pkt->bytes[1] < 192u || pkt->bytes[1] > 223u) {
                if (pkt->len < 12u || (pkt->bytes[1] & 0x7fu) != 111u)
                    goto done;
                const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                    ((uint32_t)pkt->bytes[5] << 16u) |
                    ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
                const uint32_t ssrc = ((uint32_t)pkt->bytes[8] << 24u) |
                    ((uint32_t)pkt->bytes[9] << 16u) |
                    ((uint32_t)pkt->bytes[10] << 8u) | pkt->bytes[11];
                const uint16_t seq = (uint16_t)(((uint16_t)pkt->bytes[2] << 8u) |
                                               pkt->bytes[3]);
                if (ssrc != capture->expected_ssrc) goto done;
                if (ts == capture->repair_first_ts) {
                    if (delivered & 1u) goto done;
                    first_seq = seq;
                    delivered |= 1u;
                } else if (ts == capture->repair_first_ts + 960u) {
                    if (!original) {
                        original = pkt;
                        lost_seq = seq;
                        continue; /* Lose original before SRTP authentication. */
                    }
                    /* Source published exactly once. The replacement must
                     * be the sender's original protected history datagram. */
                    if (pkt->len != original->len ||
                        memcmp(pkt->bytes, original->bytes, pkt->len) != 0)
                        goto done;
                    if (repaired) continue; /* Already observed the repair. */
                    if ((delivered & 5u) != 5u) goto done;
                    repaired = 1;
                    delivered |= 2u;
                } else if (ts == capture->repair_first_ts + 1920u) {
                    if (delivered & 4u) goto done;
                    third_seq = seq;
                    delivered |= 4u;
                } else goto done;
            }
            if (turbo_media_feed_data(ctx, pkt->bytes, pkt->len) != 0) {
                stage = "authenticate/admit media";
                goto done;
            }
        }
        stage = "fresh path RTT";
        uint64_t current_generation;
        if (turbo_media_get_path_rtt(ctx, &rtt, &age, &current_generation) != 0 ||
            generation != current_generation || age >= 30000u ||
            rtt < RTC_WHEP_MIN_RTT_MS || rtt >= 400u)
            goto done;
        stage = "playout";
        turbo_peer_connection_poll(remote);
        if (capture->repair_decode_error) goto done;
        if (repaired && delivered == 7u && capture->repair_frames == 3u &&
            lost_seq == (uint16_t)(first_seq + 1u) &&
            third_seq == (uint16_t)(lost_seq + 1u)) {
            result = TURBO_MEDIA_OK;
            break;
        }
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
done:
    /* The remaining WHEP fixture only tears down its source/session.
     * Drain the callback before releasing its stack-backed capture. */
    turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    turbo_media_track_on_frame(audio, NULL);
    if (result != TURBO_MEDIA_OK)
        fprintf(stderr, "WHEP repair failed: %s, wire=%u consumed=%u delivered=%u "
            "original=%d repaired=%d decoded=%u decode_error=%d RTT=%u age=%u\n",
            stage, atomic_load_explicit(&wire.published, memory_order_acquire),
            consumed, delivered, original != NULL, repaired, capture->repair_frames,
            capture->repair_decode_error, rtt, age);
    return result;
}

/* Fresh receive epoch, 50 ms configured floor and 40 ms successor
 * timestamp spacing. Suppress repair while the successor is still in
 * the future: the real path RTT alone exceeds the entire 90 ms budget.
 * The preceding positive episode proved actual SRTCP NACK and repair
 * on this same transport. */
static void rtc_whep_suppressed_pcm(turbo_media_track_t *track,
    const uint8_t *data, size_t len, uint64_t timestamp, void *context) {
    rtc_native_track_capture_t *capture = context;
    (void)track;
    (void)data;
    const uint64_t expected = (uint64_t)capture->suppressed_first_ts +
        (capture->suppressed_frames == 0u ? 0u : 1920u);
    if (capture->suppressed_frames >= 2u || timestamp != expected || len != 3840u)
        capture->suppressed_decode_error = 1;
    else
        ++capture->suppressed_frames;
}

static int rtc_whep_qualify_suppression(turbo_media_webrtc_session_t *session,
    turbo_peer_connection_t *remote, turbo_rtsp_client_t *publisher,
    rtc_native_track_capture_t *capture, rtc_whep_proxy_t *proxy) {
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(remote);
    turbo_dc_peer_t *dc = turbo_peer_connection_get_dc_peer(remote);
    turbo_media_track_t *audio = turbo_media_get_track(ctx, 0);
    uint32_t rtt = 0, age = 0;
    uint64_t generation = 0, current_generation = 0;
    if (turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) != 0 ||
        rtt < RTC_WHEP_MIN_RTT_MS || !generation) return TURBO_MEDIA_ERR_STATE;
    const unsigned feedback = rtc_whep_proxy_nacks(proxy);
    if (!feedback) return TURBO_MEDIA_ERR_STATE;

    rtc_whep_wire_t wire;
    atomic_init(&wire.published, 0u);
    atomic_init(&wire.overflow, 0);
    const rtc_whep_datagram_t *packets[3] = {0};
    unsigned consumed = 0, observed = 0;
    int result = TURBO_MEDIA_ERR_STATE;

    /* Prior ingress is already detached/drained. Reset only playout,
     * keep the existing DTLS/SRTP session and the measured ICE path. */
    turbo_media_track_stop(audio);
    if (turbo_media_track_start(audio) != 0) return TURBO_MEDIA_ERR_STATE;
    capture->suppressed_first_ts = capture->repair_first_ts + 2880u;
    turbo_media_track_on_frame(audio, rtc_whep_suppressed_pcm);
    turbo_dc_peer_set_transport_data_handler(dc, rtc_whep_capture_wire, &wire);
    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t ts = capture->suppressed_first_ts + i * 960u;
        uint8_t packet[] = {0x80u, 0xe1u, 0u, (uint8_t)(7u + i),
            (uint8_t)(ts >> 24u), (uint8_t)(ts >> 16u), (uint8_t)(ts >> 8u), (uint8_t)ts,
            5u, 6u, 7u, 8u, 0xf8u, 0xffu, 0xfeu};
        if (turbo_rtsp_client_send_interleaved_frame(publisher, 2u, packet,
                sizeof(packet)) != 0) goto done;
    }

    uint64_t deadline = monotonic_ms() + 3000u;
    do {
        if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire) ||
            rtc_whep_proxy_failed(proxy)) goto done;
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue; /* No SR/CNAME anchor in this fresh playout epoch. */
            if ((pkt->bytes[1] & 0x7fu) != 111u) goto done;
            const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                ((uint32_t)pkt->bytes[5] << 16u) |
                ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
            if (ts < capture->suppressed_first_ts) continue; /* Old repair already retired. */
            const uint32_t offset = ts - capture->suppressed_first_ts;
            if (offset % 960u || offset / 960u >= 3u || packets[offset / 960u])
                goto done;
            packets[offset / 960u] = pkt;
            ++observed;
        }
        if (observed == 3u) break;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (observed != 3u) goto done;
    const uint16_t first_seq = (uint16_t)(((uint16_t)packets[0]->bytes[2] << 8u) |
                                          packets[0]->bytes[3]);
    for (unsigned i = 1; i < 3u; ++i) {
        const uint16_t seq = (uint16_t)(((uint16_t)packets[i]->bytes[2] << 8u) |
                                        packets[i]->bytes[3]);
        if (seq != (uint16_t)(first_seq + i)) goto done;
    }

    /* Drop the middle original, admit both neighbors into a fresh
     * clock. No receive callbacks or timer calls can retire this gap
     * before the first explicit poll. */
    if (turbo_media_feed_data(ctx, packets[0]->bytes, packets[0]->len) != 0 ||
        turbo_media_feed_data(ctx, packets[2]->bytes, packets[2]->len) != 0 ||
        turbo_media_get_path_rtt(ctx, &rtt, &age, &current_generation) != 0 ||
        current_generation != generation || rtt < RTC_WHEP_MIN_RTT_MS) goto done;
    turbo_peer_connection_poll(remote);
    if (capture->suppressed_frames || capture->suppressed_decode_error)
        goto done; /* First frame is not due, so neither is its successor. */

    /* Observe the actual return wire for longer than an entire round
     * trip. No NACK and no recovered middle frame may appear. */
    deadline = monotonic_ms() + 800u;
    do {
        if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire) ||
            rtc_whep_proxy_failed(proxy) ||
            rtc_whep_proxy_nacks(proxy) != feedback ||
            capture->suppressed_decode_error) goto done;
        turbo_peer_connection_poll(remote);
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue;
            const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                ((uint32_t)pkt->bytes[5] << 16u) |
                ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
            if (ts >= capture->suppressed_first_ts) goto done;
        }
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (capture->suppressed_frames == 2u && !capture->suppressed_decode_error &&
        turbo_media_get_path_rtt(ctx, &rtt, &age, &current_generation) == 0 &&
        current_generation == generation && rtt >= RTC_WHEP_MIN_RTT_MS &&
        rtc_whep_proxy_nacks(proxy) == feedback)
        result = TURBO_MEDIA_OK;
done:
    turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    turbo_media_track_on_frame(audio, NULL);
    if (result != TURBO_MEDIA_OK)
        fprintf(stderr, "WHEP RTT suppression: observed=%u frames=%u error=%d RTT=%u "
            "feedback=%u/%u proxy_failed=%d\n", observed, capture->suppressed_frames,
            capture->suppressed_decode_error, rtt, feedback,
            rtc_whep_proxy_nacks(proxy),
            rtc_whep_proxy_failed(proxy));
    return result;
}

/* Seven actual Opus frames: an epoch anchor, then a contiguous six
 * frame burst 400 ms ahead of the anchor. Only two adjacent original
 * datagrams are lost; the other originals are admitted out of order.
 * The explicit timestamp gap is fixture headroom, not a production
 * latency target. */
enum { RTC_WHEP_BURST_COUNT = 7, RTC_WHEP_BURST_LOST = (1u << 2) | (1u << 3),
       RTC_WHEP_BURST_ALL = (1u << RTC_WHEP_BURST_COUNT) - 1u };

static uint32_t rtc_whep_burst_timestamp(uint32_t first_ts, unsigned index) {
    return index ? first_ts + 19200u + (index - 1u) * 960u : first_ts;
}

static void rtc_whep_burst_pcm(turbo_media_track_t *track, const uint8_t *data,
    size_t len, uint64_t timestamp, void *context) {
    rtc_native_track_capture_t *capture = context;
    (void)track;
    (void)data;
    if (capture->burst_frames >= RTC_WHEP_BURST_COUNT || len != 3840u ||
        timestamp != rtc_whep_burst_timestamp(capture->burst_first_ts, capture->burst_frames))
        capture->burst_decode_error = 1;
    else
        ++capture->burst_frames;
}

static int rtc_whep_qualify_dynamic_burst(turbo_media_webrtc_session_t *session,
    turbo_peer_connection_t *remote, turbo_rtsp_client_t *publisher,
    rtc_native_track_capture_t *capture, rtc_whep_proxy_t *proxy) {
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(remote);
    turbo_dc_peer_t *dc = turbo_peer_connection_get_dc_peer(remote);
    turbo_media_track_t *audio = turbo_media_get_track(ctx, 0);
    uint32_t rtt = 0, age = 0;
    uint64_t generation = 0, current_generation = 0;
    if (turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) != 0 ||
        rtt < RTC_WHEP_MIN_RTT_MS || !generation) return TURBO_MEDIA_ERR_STATE;
    const uint32_t old_rtt = rtt;

    /* Same ICE pair and same authenticated session. Reduce each direction
     * from 75 to 10 ms and wait for a real new consent sample (the default
     * consent period is 5 s, randomized 80-120%). No probes or restart. */
    const uint64_t changed_at = monotonic_ms();
    rtc_whep_proxy_set_delay(proxy, 10u);
    int updated = 0;
    do {
        if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            rtc_whep_proxy_failed(proxy)) return TURBO_MEDIA_ERR_STATE;
        turbo_peer_connection_poll(remote);
        const uint64_t now = monotonic_ms();
        if (turbo_media_get_path_rtt(ctx, &rtt, &age, &current_generation) == 0) {
            if (current_generation != generation) return TURBO_MEDIA_ERR_STATE;
            if ((uint64_t)age <= now - changed_at &&
                rtt < 120u && rtt < old_rtt) {
                updated = 1;
                break;
            }
        }
        sleep_ms(1);
    } while (monotonic_ms() - changed_at < 14000u);
    if (!updated) {
        fprintf(stderr, "WHEP dynamic RTT: no lower sample, old=%u current=%u age=%u\n",
            old_rtt, rtt, age);
        return TURBO_MEDIA_ERR_STATE;
    }

    const unsigned feedback = rtc_whep_proxy_nacks(proxy);
    rtc_whep_wire_t wire;
    atomic_init(&wire.published, 0u);
    atomic_init(&wire.overflow, 0);
    const rtc_whep_datagram_t *original[RTC_WHEP_BURST_COUNT] = {0};
    unsigned consumed = 0, observed = 0, repaired = 0;
    const char *stage = "publish burst";
    int result = TURBO_MEDIA_ERR_STATE;

    /* Previous fixture detached ingress before returning. Reset only
     * the playout epoch, not the SRTP replay state or ICE measurement. */
    turbo_media_track_stop(audio);
    if (turbo_media_track_start(audio) != 0) return TURBO_MEDIA_ERR_STATE;
    capture->burst_first_ts = capture->suppressed_first_ts + 2880u;
    turbo_media_track_on_frame(audio, rtc_whep_burst_pcm);
    turbo_dc_peer_set_transport_data_handler(dc, rtc_whep_capture_wire, &wire);
    for (unsigned i = 0; i < RTC_WHEP_BURST_COUNT; ++i) {
        const uint32_t ts = rtc_whep_burst_timestamp(capture->burst_first_ts, i);
        uint8_t packet[] = {0x80u, 0xe1u, 0u, (uint8_t)(10u + i),
            (uint8_t)(ts >> 24u), (uint8_t)(ts >> 16u), (uint8_t)(ts >> 8u), (uint8_t)ts,
            5u, 6u, 7u, 8u, 0xf8u, 0xffu, 0xfeu};
        if (turbo_rtsp_client_send_interleaved_frame(publisher, 2u, packet,
                sizeof(packet)) != 0) goto done;
    }

    const uint64_t deadline = monotonic_ms() + 4000u;
    stage = "collect original encrypted burst";
    do {
        if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            rtc_whep_proxy_failed(proxy) ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire)) goto done;
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue;
            if ((pkt->bytes[1] & 0x7fu) != 111u) goto done;
            const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                ((uint32_t)pkt->bytes[5] << 16u) |
                ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
            if (ts < capture->burst_first_ts) continue;
            unsigned i = 0;
            while (i < RTC_WHEP_BURST_COUNT &&
                rtc_whep_burst_timestamp(capture->burst_first_ts, i) != ts) ++i;
            if (i == RTC_WHEP_BURST_COUNT || original[i]) goto done;
            original[i] = pkt;
            observed |= 1u << i;
        }
        if (observed == RTC_WHEP_BURST_ALL) break;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (observed != RTC_WHEP_BURST_ALL) goto done;
    const uint16_t first_seq = (uint16_t)(((uint16_t)original[0]->bytes[2] << 8u) |
        original[0]->bytes[3]);
    for (unsigned i = 1; i < RTC_WHEP_BURST_COUNT; ++i) {
        const uint16_t seq = (uint16_t)(((uint16_t)original[i]->bytes[2] << 8u) |
            original[i]->bytes[3]);
        if (seq != (uint16_t)(first_seq + i)) goto done;
    }

    /* Admit 5 before 4, lose consecutive 2 and 3 before SRTP
     * authentication. Only the truly missing originals are eligible. */
    stage = "admit reordered originals";
    const unsigned order[] = {0u, 1u, 5u, 4u, 6u};
    for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        const rtc_whep_datagram_t *pkt = original[order[i]];
        if (turbo_media_feed_data(ctx, pkt->bytes, pkt->len) != 0) goto done;
    }
    stage = "repair adjacent gap and playout";
    do {
        if (turbo_media_get_path_rtt(ctx, &rtt, &age, &current_generation) != 0 ||
            current_generation != generation || rtt >= 120u ||
            turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK ||
            rtc_whep_proxy_failed(proxy) ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire)) goto done;
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue;
            if ((pkt->bytes[1] & 0x7fu) != 111u) goto done;
            const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                ((uint32_t)pkt->bytes[5] << 16u) |
                ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
            if (ts < capture->burst_first_ts) continue;
            const uint16_t seq = (uint16_t)(((uint16_t)pkt->bytes[2] << 8u) | pkt->bytes[3]);
            const unsigned index = (uint16_t)(seq - first_seq);
            if (index >= RTC_WHEP_BURST_COUNT || !(RTC_WHEP_BURST_LOST & (1u << index)) ||
                pkt->len != original[index]->len ||
                memcmp(pkt->bytes, original[index]->bytes, pkt->len) != 0) goto done;
            if (repaired & (1u << index)) continue;
            if (turbo_media_feed_data(ctx, pkt->bytes, pkt->len) != 0) goto done;
            repaired |= 1u << index;
        }
        turbo_peer_connection_poll(remote);
        if (capture->burst_decode_error) goto done;
        if (repaired == RTC_WHEP_BURST_LOST &&
            capture->burst_frames == RTC_WHEP_BURST_COUNT &&
            rtc_whep_proxy_nacks(proxy) > feedback) {
            result = TURBO_MEDIA_OK;
            break;
        }
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
done:
    turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    turbo_media_track_on_frame(audio, NULL);
    if (result != TURBO_MEDIA_OK)
        fprintf(stderr, "WHEP dynamic burst: %s, old RTT=%u new RTT=%u "
            "observed=%u repaired=%u frames=%u error=%d feedback=%u/%u\n",
            stage, old_rtt, rtt, observed, repaired, capture->burst_frames,
            capture->burst_decode_error, feedback, rtc_whep_proxy_nacks(proxy));
    else
        fprintf(stderr, "WHEP dynamic burst: RTT %u -> %u ms, two adjacent repairs, "
            "%u ordered decoded frames\n", old_rtt, rtt, capture->burst_frames);
    return result;
}

/* Actual native PeerConnection restart, not a WHIP/WHEP signaling
 * adapter restart (the latter has no restart operation yet). Use the
 * existing UDP fixture to switch to a distinct proxy endpoint while
 * retaining the established media tracks and SRTP session. */
typedef struct {
    uint32_t timestamps[3];
    unsigned frames;
    unsigned received;
    int error;
    turbo_media_context_t *receive_ctx;
    turbo_peer_connection_t *receive_peer;
    const uint8_t *nested_rtcp;
    size_t nested_rtcp_len;
    int nested_result;
    unsigned cname_calls;
} rtc_restart_pcm_t;

/* Mark the actual DataChannel owner once. Both authenticated direct-feed
 * callbacks and timer-decoded frames must execute on this same thread. */
static SALTS_THREAD_LOCAL rtc_restart_pcm_t *rtc_restart_receive_owner;

static int rtc_restart_mark_receive_owner(void *context) {
    rtc_restart_receive_owner = context;
    return 0;
}

static void rtc_restart_received(turbo_media_track_t *track, const uint8_t *data,
    size_t len, void *context) {
    rtc_restart_pcm_t *capture = context;
    (void)track;
    (void)data;
    if (rtc_restart_receive_owner != capture || len < 12u)
        capture->error = 1;
    else
        ++capture->received;
}

static void rtc_restart_pcm(turbo_media_track_t *track, const uint8_t *data,
    size_t len, uint64_t timestamp, void *context) {
    rtc_restart_pcm_t *capture = context;
    (void)track;
    (void)data;
    if (rtc_restart_receive_owner != capture || capture->frames >= 3u ||
        len != 3840u || timestamp != capture->timestamps[capture->frames])
        capture->error = 1;
    else
        ++capture->frames;
}

static int rtc_restart_exchange(turbo_peer_connection_t *receiver,
    turbo_peer_connection_t *sender, rtc_whep_proxy_t *proxy,
    char *offer, char *answer, size_t capacity) {
    uint16_t receiver_port = 0, sender_port = 0;
    if (turbo_peer_connection_create_offer(receiver, offer, capacity) <= 0 ||
        rtc_whep_proxy_rewrite_sdp(offer, capacity, rtc_whep_proxy_port(proxy),
            &receiver_port) != 0 ||
        turbo_peer_connection_set_remote_description(sender, "offer", offer) != 0 ||
        turbo_peer_connection_create_answer(sender, answer, capacity) <= 0 ||
        rtc_whep_proxy_rewrite_sdp(answer, capacity, rtc_whep_proxy_port(proxy),
            &sender_port) != 0 ||
        rtc_whep_proxy_start(proxy, receiver_port, sender_port) != 0 ||
        turbo_peer_connection_set_remote_description(receiver, "answer", answer) != 0)
        return -1;
    return 0;
}

static int rtc_restart_wait_connected(turbo_peer_connection_t *receiver,
    turbo_peer_connection_t *sender, rtc_native_capture_t *rcv,
    rtc_native_capture_t *snd, rtc_whep_proxy_t *proxy, uint64_t deadline) {
    do {
        turbo_peer_connection_poll(receiver);
        turbo_peer_connection_poll(sender);
        const int a = atomic_load_explicit(&rcv->state, memory_order_acquire);
        const int b = atomic_load_explicit(&snd->state, memory_order_acquire);
        if (rtc_whep_proxy_failed(proxy) || a == TURBO_PEER_STATE_FAILED ||
            b == TURBO_PEER_STATE_FAILED) return -1;
        if (a == TURBO_PEER_STATE_CONNECTED && b == TURBO_PEER_STATE_CONNECTED)
            return 0;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    return -1;
}

/* Reuse the real connected restart peer and its negotiated SRTP sender.
 * The transport callback blocks an admitted RTP handoff, not a fake codec. */
typedef struct {
    turbo_media_track_t *track;
    atomic_int entered;
    atomic_int release_send;
    atomic_int stop_entered;
    atomic_int stop_done;
    int send_result;
    int nested_result;
    unsigned packets;
    uint16_t first_sequence;
    int sequence_error;
    int blocking;
} rtc_retire_send_t;

static void rtc_retire_block_send(void *arg, const void *data, size_t len) {
    rtc_retire_send_t *test = arg;
    const uint8_t *bytes = data;
    if (len < 12u || bytes[0] < 128u || bytes[0] >= 192u ||
        (bytes[1] >= 192u && bytes[1] <= 223u)) return;
    const uint16_t sequence = (uint16_t)(((uint16_t)bytes[2] << 8u) | bytes[3]);
    if (!test->packets) test->first_sequence = sequence;
    else if (sequence != (uint16_t)(test->first_sequence + test->packets))
        test->sequence_error = 1;
    ++test->packets;
    if (!test->blocking || test->packets != 3u) return;

    /* Callback runs on the send owner. It cannot reenter an in-flight
     * frame/RTP operation and mutate its sequence/history state. */
    static const uint8_t nested[] = {
        0x80, 0xef, 0, 5, 0, 3, 0xb1, 0x80, 1, 2, 3, 4, 0xf8, 0xff, 0xfe
    };
    test->nested_result = turbo_media_track_send_rtp_packet(
        test->track, nested, sizeof(nested), NULL);
    atomic_store_explicit(&test->entered, 1, memory_order_release);
    while (!atomic_load_explicit(&test->release_send, memory_order_acquire))
        sleep_ms(1);
}

static void rtc_retire_send_thread(void *arg) {
    rtc_retire_send_t *test = arg;
    static const uint8_t rtp[] = {
        0x80, 0xef, 0, 4, 0, 3, 0xad, 0xc0, 1, 2, 3, 4, 0xf8, 0xff, 0xfe
    };
    test->send_result = turbo_media_track_send_rtp_packet(
        test->track, rtp, sizeof(rtp), NULL);
}

static void rtc_retire_stop_thread(void *arg) {
    rtc_retire_send_t *test = arg;
    atomic_store_explicit(&test->stop_entered, 1, memory_order_release);
    turbo_media_track_stop(test->track);
    atomic_store_explicit(&test->stop_done, 1, memory_order_release);
}

static int rtc_qualify_send_retirement(turbo_peer_connection_t *peer,
                                      turbo_media_track_t *track) {
    rtc_retire_send_t test = {.track = track, .send_result = -1, .nested_result = 1};
    atomic_init(&test.entered, 0);
    atomic_init(&test.release_send, 0);
    atomic_init(&test.stop_entered, 0);
    atomic_init(&test.stop_done, 0);
    turbo_dc_peer_t *dc = turbo_peer_connection_get_dc_peer(peer);
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(peer);
    sync_thread_t send_thread, stop_thread;
    int send_started = 0, stop_started = 0, drained = 0;
    int result = -1;

    if (turbo_dc_peer_set_external_transport(dc, &test, rtc_retire_block_send) != 0)
        return -1;

    turbo_media_stats_t before = {0}, after = {0};
    int16_t pcm[1920] = {0};
    turbo_speech_audio_frame_t speech = {
        .data = (const uint8_t *)pcm, .len = sizeof(pcm),
        .format = {.sample_rate = 48000, .channels = 2, .bits_per_sample = 16}
    };
    turbo_media_track_get_stats(track, &before);
    if (turbo_media_track_send_frame(track, (const uint8_t *)pcm, sizeof(pcm), 0) != 0 ||
        turbo_media_track_send_speech_frame(track, &speech) != 0)
        goto done;
    turbo_media_track_get_stats(track, &after);
    if (after.frames_sent != before.frames_sent + 2u ||
        after.packets_sent != before.packets_sent + 2u ||
        test.packets != 2u || test.sequence_error)
        goto done;

    test.blocking = 1;
    if (sync_thread_create(&send_thread, rtc_retire_send_thread, &test) != 0)
        goto done;
    send_started = 1;
    uint64_t deadline = monotonic_ms() + 3000u;
    while (!atomic_load_explicit(&test.entered, memory_order_acquire) &&
           monotonic_ms() < deadline) sleep_ms(1);
    if (!atomic_load_explicit(&test.entered, memory_order_acquire)) goto done;

    if (sync_thread_create(&stop_thread, rtc_retire_stop_thread, &test) != 0)
        goto done;
    stop_started = 1;
    deadline = monotonic_ms() + 3000u;
    while (!atomic_load_explicit(&test.stop_done, memory_order_acquire) &&
           turbo_media_track_get_state(track) != TURBO_MEDIA_STATE_STOPPING &&
           monotonic_ms() < deadline) sleep_ms(1);
    drained = atomic_load_explicit(&test.stop_entered, memory_order_acquire) &&
        turbo_media_track_get_state(track) == TURBO_MEDIA_STATE_STOPPING &&
        !atomic_load_explicit(&test.stop_done, memory_order_acquire);
    /* The admitted sender is still blocked; new work cannot enter. */
    if (drained && turbo_media_handle_timers(ctx) != 0) drained = 0;

done:
    atomic_store_explicit(&test.release_send, 1, memory_order_release);
    if (send_started) {
        sync_thread_join(&send_thread);
        sync_thread_destroy(&send_thread);
    }
    if (stop_started) {
        sync_thread_join(&stop_thread);
        sync_thread_destroy(&stop_thread);
    }
    if (drained && test.send_result == 0 && test.nested_result == -1 &&
        test.packets == 3u && !test.sequence_error &&
        atomic_load_explicit(&test.stop_done, memory_order_acquire) &&
        turbo_media_track_get_state(track) == TURBO_MEDIA_STATE_STOPPED &&
        turbo_media_get_track_count(ctx) == 1) {
        turbo_media_remove_track(track);
        if (turbo_media_get_track_count(ctx) == 0) result = 0;
    }
    turbo_dc_peer_set_external_transport(dc, NULL, NULL);
    return result;
}

/* The borrowed nested datagram is held by the synchronous test caller.
 * The outer CNAME callback must remain on the established receive owner. */
static void rtc_restart_reentrant_cname(turbo_media_track_t *track, uint32_t ssrc,
    const char *cname, size_t cname_len, void *context) {
    rtc_restart_pcm_t *capture = context;
    static const char probe_name[] = "reentrant-probe";
    if (cname_len != sizeof(probe_name) - 1u ||
        memcmp(cname, probe_name, cname_len) != 0)
        return;
    ++capture->cname_calls;
    if (rtc_restart_receive_owner != capture ||
        turbo_media_get_track(capture->receive_ctx, 0) != track ||
        turbo_media_track_get_remote_ssrc(track) != ssrc) {
        capture->error = 1;
        return;
    }
    if (turbo_media_track_stop(track) != -1 ||
        turbo_media_remove_track(track) != -1 ||
        turbo_media_destroy(capture->receive_ctx) != -1 ||
        turbo_peer_connection_destroy(capture->receive_peer) != -1 ||
        turbo_peer_connection_poll(capture->receive_peer) != -1 ||
        turbo_media_handle_timers(capture->receive_ctx) != 0 ||
        turbo_media_track_get_state(track) != TURBO_MEDIA_STATE_ACTIVE) {
        capture->error = 1;
        return;
    }
    capture->nested_result = turbo_media_feed_data(capture->receive_ctx,
        capture->nested_rtcp, capture->nested_rtcp_len);
}

/* Exercise the real media ingress with authenticated, structurally invalid
 * SRTCP from the already negotiated peer. A separate verifier proves that
 * parser rejection is not simply a bad authentication tag. Use an SSRC
 * outside the sender's live RTP/SRTCP stream to avoid its replay index. */
static int rtc_qualify_authenticated_rtcp(turbo_peer_connection_t *sender,
    turbo_media_context_t *receiver, turbo_media_track_t *recv,
    rtc_restart_pcm_t *capture, uint32_t live_ssrc,
    const rtc_whep_datagram_t *fresh_rtp) {
    turbo_dc_peer_t *dc = turbo_peer_connection_get_dc_peer(sender);
    srtp_keying_material_t keys;
    const uint16_t profile = turbo_dc_peer_get_srtp_keys(dc, &keys);
    if (!profile) return -1;
    srtp_session_config_t config = {
        .is_sender = 1, .is_dtls_client = !turbo_dc_peer_is_dtls_server(dc),
        .profile = profile, .keys = &keys
    };
    srtp_session_t *out = srtp_session_create(&config);
    config.is_sender = 0;
    config.is_dtls_client = !config.is_dtls_client;
    srtp_session_t *verify = srtp_session_create(&config);
    int result = -1;
    if (!out || !verify) goto done;

    const uint32_t probe = (live_ssrc ^ UINT32_C(0x80000000))
        ? (live_ssrc ^ UINT32_C(0x80000000)) : UINT32_C(1);
    uint8_t packet[128] = {0x81u, 206u, 0u, 1u,
        (uint8_t)(probe >> 24u), (uint8_t)(probe >> 16u),
        (uint8_t)(probe >> 8u), (uint8_t)probe};
    uint8_t plain[8], copy[128];
    memcpy(plain, packet, sizeof(plain));
    size_t len = sizeof(plain);
    /* Truncated PLI: authenticated header and sender SSRC, no media SSRC. */
    if (turbo_srtcp_protect(out, packet, &len, sizeof(packet)) != 0) goto done;
    memcpy(copy, packet, len);
    size_t verified_len = len;
    if (turbo_srtcp_unprotect(verify, copy, &verified_len) != 0 ||
        verified_len != sizeof(plain) || memcmp(copy, plain, sizeof(plain)) != 0 ||
        turbo_media_feed_data(receiver, packet, len) != -1)
        goto done;

    /* A structurally framed compound with a malformed SDES item must also
     * fail at the real authenticated ingress, rather than being ignored. */
    uint8_t malformed_sdes[20] = {0x80u, 201u, 0u, 1u,
        (uint8_t)(probe >> 24u), (uint8_t)(probe >> 16u),
        (uint8_t)(probe >> 8u), (uint8_t)probe,
        0x81u, 202u, 0u, 2u,
        (uint8_t)(probe >> 24u), (uint8_t)(probe >> 16u),
        (uint8_t)(probe >> 8u), (uint8_t)probe,
        1u, 3u, 'a', 'b'};
    memcpy(packet, malformed_sdes, sizeof(malformed_sdes));
    len = sizeof(malformed_sdes);
    if (turbo_srtcp_protect(out, packet, &len, sizeof(packet)) != 0) goto done;
    memcpy(copy, packet, len);
    verified_len = len;
    if (turbo_srtcp_unprotect(verify, copy, &verified_len) != 0 ||
        verified_len != sizeof(malformed_sdes) ||
        memcmp(copy, malformed_sdes, sizeof(malformed_sdes)) != 0 ||
        turbo_media_feed_data(receiver, packet, len) != -1)
        goto done;

    /* A valid RR after rejection must still be admitted exactly once. */
    memcpy(packet, plain, sizeof(plain));
    packet[0] = 0x80u;
    packet[1] = 201u;
    len = sizeof(plain);
    if (turbo_media_feed_data(receiver, packet, len) != -1 ||
        turbo_srtcp_protect(out, packet, &len, sizeof(packet)) != 0 ||
        turbo_media_feed_data(receiver, packet, len) != 0 ||
        turbo_media_feed_data(receiver, packet, len) != -1)
        goto done;

    /* An authenticated RR + SDES invokes the existing CNAME callback.
     * A second authenticated RR is submitted from that callback. Reject
     * it before SRTCP unprotect, then prove it is still admissible after
     * the outer compound has returned. */
    memcpy(packet, plain, sizeof(plain));
    packet[0] = 0x80u;
    packet[1] = 201u;
    static const char probe_name[] = "reentrant-probe";
    const int sdes_len = rtcp_sdes_write_cname(packet + sizeof(plain),
        sizeof(packet) - sizeof(plain), live_ssrc,
        probe_name, sizeof(probe_name) - 1u);
    if (sdes_len < 0) goto done;
    len = sizeof(plain) + (size_t)sdes_len;
    if (turbo_srtcp_protect(out, packet, &len, sizeof(packet)) != 0) goto done;
    uint8_t nested[128];
    memcpy(nested, plain, sizeof(plain));
    nested[0] = 0x80u;
    nested[1] = 201u;
    size_t nested_len = sizeof(plain);
    if (turbo_srtcp_protect(out, nested, &nested_len, sizeof(nested)) != 0)
        goto done;
    capture->receive_ctx = receiver;
    capture->nested_rtcp = nested;
    capture->nested_rtcp_len = nested_len;
    capture->nested_result = 0;
    capture->cname_calls = 0;
    turbo_media_track_on_cname(recv, rtc_restart_reentrant_cname);
    const int outer_result = turbo_media_feed_data(receiver, packet, len);
    turbo_media_track_on_cname(recv, NULL);
    capture->nested_rtcp = NULL;
    capture->nested_rtcp_len = 0;
    if (outer_result != 0 || capture->cname_calls != 1u ||
        capture->nested_result != -1 || capture->error ||
        turbo_media_feed_data(receiver, nested, nested_len) != 0 ||
        turbo_media_feed_data(receiver, nested, nested_len) != -1)
        goto done;

    /* A stopped track keeps its binding and SRTP session, not media
     * admission. The same previously unseen protected RTP must work
     * after explicit restart, proving Stop did not consume replay state. */
    turbo_media_track_on_frame(recv, NULL);
    turbo_media_track_stop(recv);
    turbo_media_stats_t before = {0}, after = {0};
    turbo_media_track_get_stats(recv, &before);
    if (turbo_media_track_get_state(recv) != TURBO_MEDIA_STATE_STOPPED ||
        turbo_media_get_track(receiver, 0) != recv ||
        turbo_media_feed_data(receiver, fresh_rtp->bytes, fresh_rtp->len) != -1 ||
        capture->received != 3u)
        goto done;
    turbo_media_track_get_stats(recv, &after);
    if (before.packets_recv != after.packets_recv ||
        before.bytes_recv != after.bytes_recv ||
        before.packets_lost != after.packets_lost)
        goto done;

    /* Reuse the real CNAME callback: stopped SDES must have no callback,
     * while a fresh report after restart must be delivered exactly once. */
    capture->nested_rtcp = nested;
    capture->nested_rtcp_len = nested_len;
    capture->cname_calls = 0;
    turbo_media_track_on_cname(recv, rtc_restart_reentrant_cname);
    int lifecycle_ok = 1;
    for (unsigned phase = 0; phase < 2u; ++phase) {
        memcpy(packet, plain, sizeof(plain));
        packet[0] = 0x80u;
        packet[1] = 201u;
        if (rtcp_sdes_write_cname(packet + sizeof(plain),
            sizeof(packet) - sizeof(plain), live_ssrc,
            probe_name, sizeof(probe_name) - 1u) != sdes_len) {
            lifecycle_ok = 0;
            break;
        }
        len = sizeof(plain) + (size_t)sdes_len;
        if ((phase && turbo_media_track_start(recv) != 0) ||
            turbo_srtcp_protect(out, packet, &len, sizeof(packet)) != 0 ||
            turbo_media_feed_data(receiver, packet, len) != 0 ||
            capture->cname_calls != phase || capture->error) {
            lifecycle_ok = 0;
            break;
        }
    }
    turbo_media_track_on_cname(recv, NULL);
    capture->nested_rtcp = NULL;
    capture->nested_rtcp_len = 0;
    if (!lifecycle_ok ||
        turbo_media_track_get_state(recv) != TURBO_MEDIA_STATE_ACTIVE ||
        turbo_media_feed_data(receiver, fresh_rtp->bytes, fresh_rtp->len) != 0 ||
        capture->received != 4u || capture->error ||
        turbo_media_feed_data(receiver, fresh_rtp->bytes, fresh_rtp->len) != -1)
        goto done;
    result = 0;
done:
    srtp_session_destroy(verify);
    srtp_session_destroy(out);
    return result;
}

static int rtc_native_qualify_restart(void) {
    rtc_native_capture_t rcv = {0}, snd = {0};
    rtc_native_capture_init(&rcv);
    rtc_native_capture_init(&snd);
    const turbo_peer_callbacks_t callbacks = {.on_state_change = rtc_native_state};
    turbo_peer_config_t config = {.allow_loopback = 1, .disable_datachannel = 1,
                                  .user_data = &rcv};
    turbo_peer_connection_t *receiver = turbo_peer_connection_create(&config, &callbacks);
    config.user_data = &snd;
    turbo_peer_connection_t *sender = turbo_peer_connection_create(&config, &callbacks);
    rtc_whep_proxy_t *old_proxy = rtc_whep_proxy_create();
    rtc_whep_proxy_t *new_proxy = NULL;
    turbo_dc_peer_t *dc = NULL;
    turbo_media_track_t *recv = NULL;
    int result = -1;
    const char *stage = "initial setup";
    rtc_whep_wire_t wire;
    atomic_init(&wire.published, 0u);
    atomic_init(&wire.overflow, 0);
    unsigned consumed = 0, original_count = 0;
    const rtc_whep_datagram_t *original[3] = {0};
    int repaired = 0;
    uint32_t old_rtt = 0, rtt = 0, age = 0;
    uint64_t old_generation = 0, generation = 0;
    /* 4 s media timestamp gap creates room for the explicit outage and
     * real connectivity checks; it is not a playout policy change. */
    rtc_restart_pcm_t pcm = {.timestamps = {48000u, 240000u, 240960u},
        .receive_peer = receiver};
    char offer[32768], answer[32768];

    if (!receiver || !sender || !old_proxy) goto done;
    const turbo_media_track_config_t receive_config = {
        .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
        .codec = TURBO_CODEC_OPUS, .jitter_buffer_ms = 450u,
        .audio = {.sample_rate = 48000, .channels = 2, .bitrate = 64000, .frame_size_ms = 20}
    };
    turbo_media_track_config_t send_config = receive_config;
    send_config.direction = TURBO_MEDIA_DIRECTION_SENDONLY;
    recv = turbo_peer_connection_add_track_ex(receiver, &receive_config);
    turbo_media_track_t *send = turbo_peer_connection_add_track_ex(sender, &send_config);
    if (!recv || !send) goto done;
    turbo_media_context_t *ctx = turbo_peer_connection_get_media_context(receiver);
    dc = turbo_peer_connection_get_dc_peer(receiver);
    const uint32_t ssrc = turbo_media_track_get_ssrc(send);

    stage = "old path negotiation";
    if (rtc_restart_exchange(receiver, sender, old_proxy, offer, answer, sizeof(offer)) != 0 ||
        rtc_restart_wait_connected(receiver, sender, &rcv, &snd, old_proxy,
            monotonic_ms() + RTC_NATIVE_TIMEOUT_MS) != 0 ||
        turbo_media_track_start(send) != 0) goto done;

    stage = "old path authenticated RTT";
    uint64_t deadline = monotonic_ms() + 14000u;
    do {
        turbo_peer_connection_poll(receiver);
        turbo_peer_connection_poll(sender);
        if (rtc_whep_proxy_failed(old_proxy)) goto done;
        if (turbo_media_get_path_rtt(ctx, &old_rtt, &age, &old_generation) == 0)
            break;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (!old_generation || old_rtt < RTC_WHEP_MIN_RTT_MS || old_rtt >= 400u)
        goto done;

    /* Capture the actual protected originals before any media timer
     * sees their gap. The middle original will never enter SRTP replay
     * state. Only the two neighbors are admitted. */
    stage = "old path encrypted originals";
    turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    if (turbo_dc_peer_run_on_owner(dc, rtc_restart_mark_receive_owner, &pcm) != 0)
        goto done;
    turbo_media_track_set_user_data(recv, &pcm);
    turbo_media_track_on_rtp_packet(recv, rtc_restart_received);
    turbo_media_track_on_frame(recv, rtc_restart_pcm);
    turbo_dc_peer_set_transport_data_handler(dc, rtc_whep_capture_wire, &wire);
    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t ts = pcm.timestamps[i];
        uint8_t packet[] = {0x80u, 0xefu, 0u, (uint8_t)(1u + i),
            (uint8_t)(ts >> 24u), (uint8_t)(ts >> 16u), (uint8_t)(ts >> 8u), (uint8_t)ts,
            1u, 2u, 3u, 4u, 0xf8u, 0xffu, 0xfeu};
        if (turbo_media_track_send_rtp_packet(send, packet, sizeof(packet), NULL) != 0)
            goto done;
    }
    deadline = monotonic_ms() + 3000u;
    do {
        turbo_peer_connection_poll(sender);
        if (atomic_load_explicit(&wire.overflow, memory_order_acquire) ||
            rtc_whep_proxy_failed(old_proxy)) goto done;
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue;
            if ((pkt->bytes[1] & 0x7fu) != 111u || original_count >= 3u)
                goto done;
            const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                ((uint32_t)pkt->bytes[5] << 16u) |
                ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
            if (ts != pcm.timestamps[original_count]) goto done;
            original[original_count++] = pkt;
        }
        if (original_count == 3u) break;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (original_count != 3u ||
        turbo_media_feed_data(ctx, original[0]->bytes, original[0]->len) != 0 ||
        turbo_media_feed_data(ctx, original[2]->bytes, original[2]->len) != 0)
        goto done;
    const unsigned old_feedback = rtc_whep_proxy_nacks(old_proxy);

    stage = "restart invalidates old path";
    if (turbo_peer_connection_restart_ice(receiver) != 0) goto done;
    rtt = 123u;
    age = 456u;
    generation = old_generation;
    if (turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) != -1 ||
        rtt != 123u || age != 456u || generation != old_generation ||
        turbo_dc_peer_get_state(dc) != TURBO_DC_STATE_CONNECTED)
        goto done;

    /* No selected path for more than three unknown-RTT retry intervals.
     * The still-future gap must remain eligible after reconnection;
     * consuming three requests during this window would exhaust it. */
    stage = "disconnected repair budget";
    deadline = monotonic_ms() + 360u;
    do {
        turbo_peer_connection_poll(receiver);
        if (turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) != -1 ||
            rtc_whep_proxy_nacks(old_proxy) != old_feedback ||
            pcm.error) goto done;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (pcm.frames > 1u) goto done;

    stage = "new path negotiation";
    new_proxy = rtc_whep_proxy_create();
    if (!new_proxy || rtc_whep_proxy_port(new_proxy) == rtc_whep_proxy_port(old_proxy))
        goto done;
    rtc_whep_proxy_set_delay(new_proxy, 10u);
    if (rtc_restart_exchange(receiver, sender, new_proxy, offer, answer, sizeof(offer)) != 0 ||
        rtc_restart_wait_connected(receiver, sender, &rcv, &snd, new_proxy,
            monotonic_ms() + 3000u) != 0 ||
        turbo_peer_connection_get_media_context(receiver) != ctx ||
        turbo_media_get_track(ctx, 0) != recv ||
        turbo_media_get_track(turbo_peer_connection_get_media_context(sender), 0) != send ||
        turbo_media_track_get_ssrc(send) != ssrc ||
        turbo_dc_peer_get_state(dc) != TURBO_DC_STATE_CONNECTED)
        goto done;

    stage = "new path repair and fresh consent";
    generation = 0;
    deadline = monotonic_ms() + 14000u;
    do {
        turbo_peer_connection_poll(sender);
        while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
            const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
            if (pkt->len < 12u || (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u))
                continue;
            if (pkt->len != original[1]->len ||
                memcmp(pkt->bytes, original[1]->bytes, pkt->len) != 0) goto done;
            if (repaired) continue;
            if (turbo_media_feed_data(ctx, pkt->bytes, pkt->len) != 0) goto done;
            repaired = 1;
        }
        turbo_peer_connection_poll(receiver);
        if (rtc_whep_proxy_failed(new_proxy) || pcm.error ||
            atomic_load_explicit(&wire.overflow, memory_order_acquire)) goto done;
        const int measured = turbo_media_get_path_rtt(ctx, &rtt, &age, &generation) == 0;
        if (measured && (generation == old_generation || rtt >= 120u)) goto done;
        if (repaired && pcm.frames == 3u && pcm.received == 3u && measured &&
            rtc_whep_proxy_nacks(new_proxy) > 0u &&
            rtc_whep_proxy_nacks(old_proxy) == old_feedback) {
            result = 0;
            break;
        }
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (result == 0) {
        /* A live track addition must not rebuild the original receive
         * SRTP context or clear its authenticated packet replay window. */
        stage = "late track preserves established SRTP replay window";
        turbo_media_track_t *late = turbo_media_add_track(ctx, &receive_config);
        result = -1;
        if (!late) goto done;
        if (turbo_media_get_track_count(ctx) != 2 ||
            turbo_media_get_track(ctx, 0) != recv ||
            turbo_media_get_track(ctx, 1) != late)
            goto done;
        if (turbo_media_feed_data(ctx, original[0]->bytes, original[0]->len) != -1 ||
            pcm.received != 3u || pcm.frames != 3u || pcm.error)
            goto done;
        turbo_media_remove_track(late);
        if (turbo_media_get_track_count(ctx) != 1 ||
            turbo_media_get_track(ctx, 0) != recv ||
            turbo_media_feed_data(ctx, original[1]->bytes, original[1]->len) != -1 ||
            pcm.received != 3u || pcm.error)
            goto done;
        stage = "capture fresh protected RTP for stop/restart";
        const uint32_t fresh_ts = pcm.timestamps[2] + 960u;
        const uint8_t fresh_packet[] = {0x80u, 0xefu, 0u, 4u,
            (uint8_t)(fresh_ts >> 24u), (uint8_t)(fresh_ts >> 16u),
            (uint8_t)(fresh_ts >> 8u), (uint8_t)fresh_ts,
            1u, 2u, 3u, 4u, 0xf8u, 0xffu, 0xfeu};
        if (turbo_media_track_send_rtp_packet(send, fresh_packet, sizeof(fresh_packet), NULL) != 0)
            goto done;
        const rtc_whep_datagram_t *fresh = NULL;
        deadline = monotonic_ms() + 3000u;
        do {
            turbo_peer_connection_poll(sender);
            if (atomic_load_explicit(&wire.overflow, memory_order_acquire)) goto done;
            while (consumed < atomic_load_explicit(&wire.published, memory_order_acquire)) {
                const rtc_whep_datagram_t *pkt = &wire.packets[consumed++];
                if (pkt->len < 12u || (pkt->bytes[1] & 0x7fu) != 111u ||
                    (pkt->bytes[1] >= 192u && pkt->bytes[1] <= 223u)) continue;
                const uint32_t ts = ((uint32_t)pkt->bytes[4] << 24u) |
                    ((uint32_t)pkt->bytes[5] << 16u) |
                    ((uint32_t)pkt->bytes[6] << 8u) | pkt->bytes[7];
                if (ts == fresh_ts) { fresh = pkt; break; }
            }
            if (fresh) break;
            sleep_ms(1);
        } while (monotonic_ms() < deadline);
        stage = "authenticated RTCP and stopped receive/restart";
        if (!fresh || rtc_qualify_authenticated_rtcp(sender, ctx, recv, &pcm, ssrc, fresh) != 0)
            goto done;
        stage = "admitted SRTP send drains before track retirement";
        result = rtc_qualify_send_retirement(sender, send);
    }
done:
    if (dc) turbo_dc_peer_set_transport_data_handler(dc, NULL, NULL);
    if (recv) {
        turbo_media_track_on_rtp_packet(recv, NULL);
        turbo_media_track_on_frame(recv, NULL);
    }
    if (receiver) turbo_peer_connection_destroy(receiver);
    if (sender) turbo_peer_connection_destroy(sender);
    rtc_whep_proxy_destroy(new_proxy);
    rtc_whep_proxy_destroy(old_proxy);
    if (result != 0)
        fprintf(stderr, "ICE restart: %s, originals=%u repaired=%d frames=%u "
            "old RTT=%u new RTT=%u old generation=%llu new generation=%llu\n",
            stage, original_count, repaired, pcm.frames, old_rtt, rtt,
            (unsigned long long)old_generation, (unsigned long long)generation);
    return result;
}

/* Offer audio before video, opposite to the RTSP source order. */
static turbo_peer_connection_t *rtc_native_offer_receiver(
    const turbo_media_track_config_t *audio_config,
    const turbo_media_track_config_t *video_config,
    rtc_native_capture_t *capture, char *offer, size_t capacity) {
    const turbo_peer_config_t config = {
        .allow_loopback = 1, .disable_datachannel = 1, .user_data = capture
    };
    const turbo_peer_callbacks_t callbacks = {.on_state_change = rtc_native_state};
    turbo_peer_connection_t *peer = turbo_peer_connection_create(&config, &callbacks);
    if (!peer) return NULL;
    turbo_media_track_t *audio = turbo_peer_connection_add_track_ex(peer, audio_config);
    turbo_media_track_t *video = turbo_peer_connection_add_track_ex(peer, video_config);
    if (!audio || !video) {
        turbo_peer_connection_destroy(peer);
        return NULL;
    }
    turbo_media_track_set_user_data(audio, &capture->audio);
    turbo_media_track_on_rtp_packet(audio, rtc_native_rtp);
    turbo_media_track_on_sender_report(audio, rtc_native_sender_report);
    turbo_media_track_on_cname(audio, rtc_native_cname);
    turbo_media_track_set_user_data(video, &capture->video);
    turbo_media_track_on_rtp_packet(video, rtc_native_rtp);
    turbo_media_track_on_sender_report(video, rtc_native_sender_report);
    turbo_media_track_on_cname(video, rtc_native_cname);
    if (turbo_peer_connection_create_offer(peer, offer, capacity) <= 0) {
        turbo_peer_connection_destroy(peer);
        return NULL;
    }
    return peer;
}

static int rtc_native_wait(turbo_media_webrtc_session_t *session,
    turbo_peer_connection_t *remote, rtc_native_capture_t *capture, unsigned packets_per_track) {
    const uint64_t start = monotonic_ms();
    do {
        turbo_peer_connection_poll(remote);
        const int rc = turbo_media_webrtc_session_pump(session);
        if (rc != TURBO_MEDIA_OK) return rc;
        const int state = atomic_load_explicit(&capture->state, memory_order_acquire);
        const turbo_media_webrtc_peer_state_t server_state =
            turbo_media_webrtc_session_state(session);
        if (state == TURBO_PEER_STATE_FAILED || server_state == TURBO_MEDIA_WEBRTC_PEER_FAILED)
            return TURBO_MEDIA_ERR_STATE;
        if (state == TURBO_PEER_STATE_CONNECTED &&
            server_state == TURBO_MEDIA_WEBRTC_PEER_CONNECTED &&
            atomic_load_explicit(&capture->video.packets, memory_order_acquire) >= packets_per_track &&
            atomic_load_explicit(&capture->audio.packets, memory_order_acquire) >= packets_per_track)
            return TURBO_MEDIA_OK;
        sleep_ms(1);
    } while (monotonic_ms() - start < RTC_NATIVE_TIMEOUT_MS);
    return TURBO_MEDIA_ERR_STATE;
}

/* A real WHIP publisher and WHEP subscriber of one Runtime generation.
 * Restart each leg using the session's public ICE fragment operation;
 * never reconstruct the session, backend, source or subscription. */
static int rtc_session_restart_wait(turbo_media_webrtc_session_t *whip,
    turbo_media_webrtc_session_t *whep, turbo_peer_connection_t *publisher,
    turbo_peer_connection_t *player, rtc_native_capture_t *capture,
    unsigned packets) {
    const uint64_t deadline = monotonic_ms() + RTC_NATIVE_TIMEOUT_MS;
    do {
        turbo_peer_connection_poll(publisher);
        turbo_peer_connection_poll(player);
        if (turbo_media_webrtc_session_pump(whip) != TURBO_MEDIA_OK ||
            turbo_media_webrtc_session_pump(whep) != TURBO_MEDIA_OK)
            return -1;
        if (turbo_media_webrtc_session_state(whip) == TURBO_MEDIA_WEBRTC_PEER_CONNECTED &&
            turbo_media_webrtc_session_state(whep) == TURBO_MEDIA_WEBRTC_PEER_CONNECTED &&
            atomic_load_explicit(&capture->state, memory_order_acquire) == TURBO_PEER_STATE_CONNECTED &&
            atomic_load_explicit(&capture->audio.packets, memory_order_acquire) >= packets)
            return atomic_load_explicit(&capture->audio.mismatches, memory_order_relaxed) ? -1 : 0;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    return -1;
}

static int rtc_session_restart_offer(turbo_peer_connection_t *client,
    turbo_media_webrtc_session_t *session, char *offer, char *answer, size_t capacity) {
    if (turbo_peer_connection_restart_ice(client) != 0) return -1;
    const int size = turbo_peer_connection_create_local_ice_sdpfrag(client, offer, capacity);
    if (size <= 0) return -1;
    char too_small[1] = {0};
    if (turbo_media_webrtc_session_apply_ice_sdpfrag(session, offer,
            (size_t)size, too_small, sizeof(too_small)) != TURBO_MEDIA_ERR_INVALID ||
        turbo_media_webrtc_session_state(session) != TURBO_MEDIA_WEBRTC_PEER_CONNECTED ||
        turbo_media_webrtc_session_last_error(session) != TURBO_MEDIA_OK)
        return -1;
    static const char rejected_batch[] =
        "a=ice-ufrag:bad-restart\r\n"
        "a=ice-pwd:bad-restart-password-123\r\n"
        "a=candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host ufrag bad-restart\r\n"
        "a=candidate:2 1 UDP 2130706431 127.0.0.1 65536 typ host\r\n";
    if (turbo_media_webrtc_session_apply_ice_sdpfrag(session, rejected_batch,
            sizeof(rejected_batch) - 1u, answer, capacity) != TURBO_MEDIA_ERR_INVALID ||
        answer[0] || turbo_media_webrtc_session_state(session) != TURBO_MEDIA_WEBRTC_PEER_CONNECTED ||
        turbo_media_webrtc_session_last_error(session) != TURBO_MEDIA_OK)
        return -1;
    return turbo_media_webrtc_session_apply_ice_sdpfrag(session, offer,
        (size_t)size, answer, capacity);
}

static int rtc_session_restart_send(turbo_media_track_t *track, unsigned index) {
    const uint32_t ts = 48000u + index * 960u;
    const uint8_t packet[] = {0x80u, 0xefu, 0u, (uint8_t)(index + 1u),
        (uint8_t)(ts >> 24u), (uint8_t)(ts >> 16u), (uint8_t)(ts >> 8u), (uint8_t)ts,
        1u, 2u, 3u, 4u, 0xf8u, 0xffu, 0xfeu};
    return turbo_media_track_send_rtp_packet(track, packet, sizeof(packet), NULL);
}

static int rtc_native_qualify_session_restart(void) {
    static const uint8_t payload[] = {0xf8u, 0xffu, 0xfeu};
    turbo_media_server_runtime_t *runtime = rtc_test_runtime_create(2u, 2u);
    turbo_media_webrtc_session_t *whip = NULL, *whep = NULL;
    rtc_native_capture_t pub_capture = {0}, play_capture = {0};
    rtc_native_capture_init(&pub_capture);
    rtc_native_capture_init(&play_capture);
    play_capture.audio.expected_count = 3u;
    for (unsigned i = 0; i < 3u; ++i)
        play_capture.audio.expected[i] = (rtc_native_packet_expectation_t){
            .payload = payload, .payload_len = sizeof(payload), .timestamp = 48000u + i * 960u,
            .payload_type = 111u, .marker = 1u};
    const turbo_peer_callbacks_t callbacks = {.on_state_change = rtc_native_state};
    turbo_peer_config_t config = {.allow_loopback = 1, .disable_datachannel = 1,
                                  .user_data = &pub_capture};
    turbo_peer_connection_t *publisher = turbo_peer_connection_create(&config, &callbacks);
    config.user_data = &play_capture;
    turbo_peer_connection_t *player = turbo_peer_connection_create(&config, &callbacks);
    int result = -1;
    const char *stage = "initial sessions";
    char offer[32768], answer[32768];
    turbo_media_source_key_t key;
    turbo_media_source_description_t original = {0}, current = {0};
    turbo_media_track_metadata_t metadata[8];
    turbo_media_server_stats_t stats = {0};
    if (!runtime || !publisher || !player) goto done;
    turbo_media_track_config_t audio = {
        .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
        .codec = TURBO_CODEC_OPUS,
        .audio = {.sample_rate = 48000, .channels = 2, .bitrate = 64000, .frame_size_ms = 20}
    };
    turbo_media_track_t *send = turbo_peer_connection_add_track_ex(publisher, &audio);
    audio.direction = TURBO_MEDIA_DIRECTION_RECVONLY;
    turbo_media_track_t *recv = turbo_peer_connection_add_track_ex(player, &audio);
    if (!send || !recv) goto done;
    turbo_media_track_set_user_data(recv, &play_capture.audio);
    turbo_media_track_on_rtp_packet(recv, rtc_native_rtp);
    if (turbo_peer_connection_create_offer(publisher, offer, sizeof(offer)) <= 0)
        goto done;
    turbo_media_webrtc_session_config_t session_config = {
        .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER,
        .resource_path = "/live/restart-session", .remote_offer_sdp = offer, .allow_loopback = 1
    };
    if (turbo_media_webrtc_session_create(&session_config, answer, sizeof(answer), NULL, &whip) != TURBO_MEDIA_OK ||
        turbo_peer_connection_set_remote_description(publisher, "answer", answer) != 0 ||
        rtc_native_wait(whip, publisher, &pub_capture, 0u) != TURBO_MEDIA_OK ||
        turbo_media_track_start(send) != 0 ||
        turbo_peer_connection_create_offer(player, offer, sizeof(offer)) <= 0)
        goto done;
    session_config.role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER;
    session_config.send_queue_capacity = 8u;
    if (turbo_media_webrtc_session_create(&session_config, answer, sizeof(answer), NULL, &whep) != TURBO_MEDIA_OK ||
        turbo_peer_connection_set_remote_description(player, "answer", answer) != 0 ||
        rtc_session_restart_wait(whip, whep, publisher, player, &play_capture, 0u) != 0 ||
        turbo_media_source_key_init(&key, "default", "live", "restart-session") != TURBO_MEDIA_OK ||
        turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &original) != TURBO_MEDIA_OK ||
        rtc_session_restart_send(send, 0u) != 0 ||
        rtc_session_restart_wait(whip, whep, publisher, player, &play_capture, 1u) != 0)
        goto done;

    /* Leave the client's restart answer unapplied while a new source
     * packet is admitted. The same WHEP subscription queues it rather
     * than trying to send it over an unavailable path. */
    stage = "WHEP fragment restart and pending delivery";
    int answer_len = rtc_session_restart_offer(player, whep, offer, answer, sizeof(offer));
    if (answer_len <= 0 ||
        turbo_media_webrtc_session_state(whep) != TURBO_MEDIA_WEBRTC_PEER_CONNECTING ||
        rtc_session_restart_send(send, 1u) != 0) goto done;
    uint64_t deadline = monotonic_ms() + 2000u;
    do {
        turbo_peer_connection_poll(publisher);
        if (turbo_media_webrtc_session_pump(whip) != TURBO_MEDIA_OK ||
            turbo_media_webrtc_session_pump(whep) != TURBO_MEDIA_OK ||
            turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK)
            goto done;
        if (stats.frames_published == 2u) break;
        sleep_ms(1);
    } while (monotonic_ms() < deadline);
    if (stats.frames_published != 2u || stats.subscriptions_created != 1u ||
        stats.subscriptions_removed != 0u ||
        atomic_load_explicit(&play_capture.audio.packets, memory_order_acquire) != 1u ||
        turbo_peer_connection_apply_remote_ice_sdpfrag(player, answer, (size_t)answer_len) != 1 ||
        rtc_session_restart_wait(whip, whep, publisher, player, &play_capture, 2u) != 0)
        goto done;

    stage = "WHIP fragment restart and source continuity";
    answer_len = rtc_session_restart_offer(publisher, whip, offer, answer, sizeof(offer));
    if (answer_len <= 0 ||
        turbo_media_webrtc_session_state(whip) != TURBO_MEDIA_WEBRTC_PEER_CONNECTING ||
        turbo_peer_connection_apply_remote_ice_sdpfrag(publisher, answer, (size_t)answer_len) != 1 ||
        rtc_native_wait(whip, publisher, &pub_capture, 0u) != TURBO_MEDIA_OK ||
        rtc_session_restart_send(send, 2u) != 0 ||
        rtc_session_restart_wait(whip, whep, publisher, player, &play_capture, 3u) != 0 ||
        turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &current) != TURBO_MEDIA_OK ||
        current.generation != original.generation ||
        turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
        stats.frames_published != 3u || stats.source_count != 1u ||
        stats.sources_removed != 0u || stats.subscriptions_created != 1u ||
        stats.subscriptions_removed != 0u || stats.subscriptions_failed != 0u ||
        atomic_load_explicit(&play_capture.audio.packets, memory_order_acquire) != 3u ||
        atomic_load_explicit(&play_capture.audio.mismatches, memory_order_relaxed) != 0u)
        goto done;
    result = 0;
done:
    turbo_media_webrtc_session_destroy(whep);
    turbo_media_webrtc_session_destroy(whip);
    if (player) turbo_peer_connection_destroy(player);
    if (publisher) turbo_peer_connection_destroy(publisher);
    turbo_media_server_runtime_destroy(runtime);
    if (result != 0)
        fprintf(stderr, "WHIP/WHEP restart: %s, received=%u mismatches=%u "
            "published=%llu generation=%u/%u\n", stage,
            atomic_load_explicit(&play_capture.audio.packets, memory_order_acquire),
            atomic_load_explicit(&play_capture.audio.mismatches, memory_order_relaxed),
            (unsigned long long)stats.frames_published, original.generation, current.generation);
    return result;
}

/* Prepare the actual publisher transport without claiming a source slot. */
static turbo_rtsp_client_t *rtc_native_prepare_rtsp_recorder(
    const turbo_rtsp_client_config_t *config,
    const turbo_rtsp_push_announce_t *announce,
    const turbo_rtsp_push_track_t *track) {
    turbo_rtsp_client_t *client = turbo_rtsp_client_create(config);
    if (!client || turbo_rtsp_client_connect(client) != 0 ||
        turbo_rtsp_client_announce(client, announce) != 0 ||
        turbo_rtsp_client_setup_interleaved(client, track) != 0) {
        turbo_rtsp_client_destroy(client);
        return NULL;
    }
    return client;
}

/* Prepare RTSP playback without admitting the subscription yet. */
static turbo_rtsp_client_t *rtc_native_prepare_rtsp_player(
    const turbo_rtsp_client_config_t *config, const char *uri, size_t track_count) {
    turbo_rtsp_client_t *client = turbo_rtsp_client_create(config);
    if (!client || turbo_rtsp_client_connect(client) != 0 ||
        turbo_rtsp_client_describe(client, uri) != 0 ||
        turbo_rtsp_client_get_media_track_count(client) != track_count ||
        (track_count == 2u &&
         turbo_rtsp_client_setup_play_interleaved_track_index(client, 1u, 2u, 3u) != 0) ||
        turbo_rtsp_client_setup_play_interleaved_track_index(client, 0u, 6u, 7u) != 0) {
        turbo_rtsp_client_destroy(client);
        return NULL;
    }
    return client;
}

static int rtc_native_read_rtsp_exact(turbo_rtsp_client_t *player,
    const uint8_t *expected, size_t expected_size) {
    uint8_t channel = 0, received[256];
    size_t size = 0;
    if (turbo_rtsp_client_recv_interleaved_frame(player, &channel, received,
            sizeof(received), &size) != 0) return -1;
    return channel == 6u && size == expected_size &&
        memcmp(received, expected, expected_size) == 0 ? 0 : -1;
}

/* SR follows the exact RTP record that triggered it on the corresponding
 * RTCP channel. Validate the wire clock pair, SSRC, cumulative counters
 * and one common subscriber CNAME across both tracks. */
static int rtc_native_read_rtsp_report(turbo_rtsp_client_t *player,
    uint8_t expected_channel, const uint8_t *rtp, size_t rtp_size,
    uint64_t expected_ntp, uint32_t packets, uint32_t octets, char cname[256]) {
    rtp_packet_t parsed;
    uint8_t channel, data[128];
    size_t size, consumed, count, blocks, name_len;
    uint32_t name_ssrc;
    const char *name;
    turbo_rtsp_rtcp_header_t header;
    turbo_rtsp_rtcp_sender_info_t sr;
    if (rtp_packet_parse(&parsed, rtp, rtp_size) != 0 ||
        turbo_rtsp_client_recv_interleaved_frame(player, &channel, data, sizeof(data), &size) != 0 ||
        channel != expected_channel ||
        turbo_rtsp_rtcp_validate_compound(data, size, &count) != 0 || count != 2u ||
        turbo_rtsp_rtcp_next_packet(data, size, &header, &consumed) != 0 ||
        turbo_rtsp_rtcp_parse_sender_report(data, consumed, &sr, NULL, 0, &blocks) != 0 ||
        blocks != 0u || sr.ssrc != parsed.header.ssrc ||
        sr.rtp_timestamp != parsed.header.timestamp || sr.ntp_timestamp != expected_ntp ||
        sr.packet_count != packets || sr.octet_count != octets ||
        rtcp_sdes_find_cname(data + consumed, size - consumed,
            NULL, &name_ssrc, &name, &name_len) != 0 ||
        name_ssrc != sr.ssrc || name_len == 0u || name_len >= 256u)
        return -1;
    if (cname[0]) return strlen(cname) == name_len && memcmp(cname, name, name_len) == 0 ? 0 : -1;
    memcpy(cname, name, name_len);
    cname[name_len] = '\0';
    return 0;
}

static int rtc_native_read_rtsp_av(turbo_rtsp_client_t *player,
    rtc_native_capture_t *capture, const rtc_native_clock_capture_t *clock,
    unsigned round, unsigned packets_per_track) {
    unsigned seen = 0;
    char cname[256] = {0};
    if (atomic_load_explicit(&clock->counts[0], memory_order_acquire) <= round ||
        atomic_load_explicit(&clock->counts[1], memory_order_acquire) <= round)
        return -1;
    for (size_t i = 0; i < 2u; ++i) {
        uint8_t channel = 0, received[256];
        size_t size = 0;
        unsigned track_id;
        rtc_native_track_capture_t *track;
        if (turbo_rtsp_client_recv_interleaved_frame(player, &channel, received,
                sizeof(received), &size) != 0) return -1;
        if (channel == 6u && !(seen & 1u)) {
            track = &capture->video;
            track_id = 0u;
            seen |= 1u;
        } else if (channel == 2u && !(seen & 2u)) {
            track = &capture->audio;
            track_id = 1u;
            seen |= 2u;
        } else {
            return -1;
        }
        rtc_native_record_rtp(track, received, size);
        const rtc_capture_t *metadata = &clock->rounds[round][track_id];
        if (metadata->has_sender_ntp) {
            uint32_t octets = 0;
            for (unsigned j = 0; j < packets_per_track; ++j)
                octets += (uint32_t)track->expected[j].payload_len;
            if (rtc_native_read_rtsp_report(player, (uint8_t)(channel + 1u), received, size,
                    metadata->sender_ntp, packets_per_track, octets, cname) != 0)
                return -1;
        }
    }
    return seen == 3u ? 0 : -1;
}

/* RTSP must retain the original wire bytes, including PT, SSRC and sequence. */
static int rtc_native_read_rtsp_pair_exact(turbo_rtsp_client_t *player,
    const uint8_t *video, size_t video_size, const uint8_t *audio, size_t audio_size,
    uint64_t sender_ntp) {
    unsigned seen = 0;
    char cname[256] = {0};
    for (size_t i = 0; i < 2u; ++i) {
        uint8_t channel = 0, received[256];
        size_t size = 0;
        if (turbo_rtsp_client_recv_interleaved_frame(player, &channel, received,
                sizeof(received), &size) != 0) return -1;
        if (channel == 6u && !(seen & 1u) && size == video_size &&
            memcmp(received, video, size) == 0) seen |= 1u;
        else if (channel == 2u && !(seen & 2u) && size == audio_size &&
                 memcmp(received, audio, size) == 0) seen |= 2u;
        else return -1;
        if (sender_ntp &&
            rtc_native_read_rtsp_report(player, (uint8_t)(channel + 1u), received, size,
                sender_ntp, 1u, (uint32_t)(size - RTP_HEADER_SIZE), cname) != 0)
            return -1;
    }
    return seen == 3u ? 0 : -1;
}

static int rtc_native_wait_publications(turbo_media_server_runtime_t *runtime,
    turbo_media_webrtc_session_t *session, turbo_peer_connection_t *remote,
    uint64_t expected, turbo_media_server_stats_t *stats) {
    const uint64_t start = monotonic_ms();
    do {
        turbo_peer_connection_poll(remote);
        int rc = turbo_media_webrtc_session_pump(session);
        if (rc != TURBO_MEDIA_OK) return rc;
        rc = turbo_media_server_runtime_get_stats(runtime, stats);
        if (rc != TURBO_MEDIA_OK) return rc;
        if (stats->frames_published >= expected)
            return stats->frames_published == expected ? TURBO_MEDIA_OK : TURBO_MEDIA_ERR_STATE;
        sleep_ms(1);
    } while (monotonic_ms() - start < RTC_NATIVE_TIMEOUT_MS);
    return TURBO_MEDIA_ERR_STATE;
}

suite("turbo_media_webrtc") {
    before_each() {
        rtc_reset_fake(TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER);
    }

    group("source keys") {
        it("maps WHIP resource path to the shared source key") {
            turbo_media_source_key_t key;

            memset(&key, 0, sizeof(key));
            check_equal(
                turbo_media_webrtc_source_key("default", "/live/cam", NULL, &key),
                TURBO_MEDIA_OK);
            CHECK_KEY(key, "default", "live", "cam");
        }

        it("uses query app and stream before path segments") {
            turbo_media_source_key_t key;

            memset(&key, 0, sizeof(key));
            check_equal(
                turbo_media_webrtc_source_key(
                    "default",
                    "/ignored/path",
                    "vhost=edge&app=live&stream=cam",
                    &key),
                TURBO_MEDIA_OK);
            CHECK_KEY(key, "edge", "live", "cam");
        }

        it("rejects partial query identity") {
            turbo_media_source_key_t key;

            memset(&key, 0, sizeof(key));
            check_equal(
                turbo_media_webrtc_source_key("default", "/live/cam", "app=live", &key),
                TURBO_MEDIA_ERR_INVALID);
        }

        it("rejects paths without app and stream") {
            turbo_media_source_key_t key;

            memset(&key, 0, sizeof(key));
            check_equal(
                turbo_media_webrtc_source_key("default", "/live", NULL, &key),
                TURBO_MEDIA_ERR_INVALID);
        }
    }

    group("session bridge") {
        it("retains a copy of the backend operations") {
            turbo_media_server_runtime_t *runtime = rtc_test_runtime_create(2u, 2u);
            turbo_media_webrtc_session_config_t config = {0};
            turbo_media_webrtc_backend_ops_t ops = rtc_fake_ops;
            turbo_media_webrtc_session_t *session = NULL;
            char answer[64];
            check_not_null(runtime);

            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER;
            config.resource_path = "/live/cam";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            const int create_status = turbo_media_webrtc_session_create_with_backend(
                &config, &ops, answer, sizeof(answer), NULL, &session);
            ops.pump = rtc_fake_reject_pump;
            const int pump_status = turbo_media_webrtc_session_pump(session);
            turbo_media_webrtc_session_destroy(session);
            turbo_media_server_runtime_destroy(runtime);

            check_equal(create_status, TURBO_MEDIA_OK);
            check_equal(pump_status, TURBO_MEDIA_OK);
            check_equal(rtc_fake.pump_count, 1);
            check_equal(rtc_fake.destroy_count, 1);
        }

        it("publishes remote WebRTC RTP and sender-clock metadata through ServerRuntime") {
            turbo_media_server_runtime_t *runtime;
            turbo_media_webrtc_session_config_t config;
            turbo_media_webrtc_session_t *session = NULL;
            turbo_media_protocol_session_t *player = NULL;
            turbo_media_protocol_session_config_t player_config;
            turbo_media_source_key_t key;
            turbo_media_track_metadata_t track[8];
            turbo_media_source_description_t description;
            rtc_capture_t capture;
            rtc_event_capture_t events;
            char answer[64];
            size_t answer_length = 0;
            uint8_t idr_packet[] = {
                0x80, 0xE6, 0x00, 0x01,
                0x00, 0x01, 0x5F, 0x90,
                0x01, 0x02, 0x03, 0x04,
                0x65, 0x88
            };

            memset(&capture, 0, sizeof(capture));
            memset(&events, 0, sizeof(events));
            runtime = rtc_test_runtime_create(8u, 8u);
            check_not_null(runtime);

            memset(&config, 0, sizeof(config));
            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER;
            config.resource_path = "/live/cam";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            config.on_ice_candidate = rtc_capture_ice;
            config.on_state = rtc_capture_state;
            config.user_data = &events;
            check_equal(turbo_media_webrtc_session_create_with_backend(
                             &config, &rtc_fake_ops, answer, sizeof(answer),
                             &answer_length, &session),
                         TURBO_MEDIA_OK);
            check_not_null(session);
            check_equal(answer, RTC_TEST_ANSWER);
            check_equal(answer_length, strlen(RTC_TEST_ANSWER));
            check_equal(events.ice_count, 1);

            key = *turbo_media_webrtc_session_key(session);
            check_equal(turbo_media_server_runtime_describe_source(
                             runtime, &key, track, 8, &description), TURBO_MEDIA_OK);
            check_equal(description.track_count, 1u);
            check_equal(track[0].codec_name, "h264");
            check_equal(track[0].payload_type, 102);

            memset(&player_config, 0, sizeof(player_config));
            player_config.protocol = TURBO_MEDIA_PROTOCOL_RTSP;
            player_config.role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER;
            player_config.key = key;
            player_config.source_generation = description.generation;
            player_config.delivery = (turbo_media_delivery_endpoint_t){
                rtc_capture_frame, rtc_capture_terminal, &capture
            };
            check_equal(turbo_media_server_protocol_session_open(
                             runtime, &player_config, &player),
                         TURBO_MEDIA_OK);

            check_equal(rtc_fake_peer->config.on_sender_report(
                rtc_fake_peer->config.user_data, &rtc_fake_peer->tracks[0],
                UINT32_C(0x01020304), UINT64_C(0x1234567800000000), 88200u),
                TURBO_MEDIA_OK);
            check_equal(capture.count, 0);
            check_equal(rtc_fake_emit_rtp(idr_packet, sizeof(idr_packet)),
                         TURBO_MEDIA_OK);
            check_equal(capture.count, 1);
            check_equal(capture.error, TURBO_MEDIA_OK);
            check_equal(capture.track_id, 0);
            check_equal(capture.pts, 90000);
            check_equal(capture.has_sender_ntp, 1);
            check_equal(capture.sender_ntp, UINT64_C(0x12345678051eb851));
            check_true(capture.is_keyframe);

            check_equal(turbo_media_webrtc_session_add_ice_candidate(
                             session, "candidate:remote"),
                         TURBO_MEDIA_OK);
            check_equal(rtc_fake.ice_count, 1);
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_OK);
            check_equal(rtc_fake.pump_count, 1);

            turbo_media_server_protocol_session_close(player);
            turbo_media_webrtc_session_destroy(session);
            check_equal(rtc_fake.destroy_count, 1);
            check_equal(turbo_media_server_runtime_describe_source(
                             runtime, &key, track, 8, &description), TURBO_MEDIA_ERR_NOT_FOUND);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("subscribes a WHEP player after the peer is connected") {
            turbo_media_server_runtime_t *runtime;
            turbo_media_protocol_session_t *publisher = NULL;
            turbo_media_protocol_session_config_t publisher_config;
            turbo_media_webrtc_session_config_t config;
            turbo_media_webrtc_session_t *session = NULL;
            turbo_media_track_info_t track = rtc_h264_track();
            turbo_media_frame_t frame;
            turbo_media_source_key_t key;
            rtc_event_capture_t events;
            char answer[64];
            uint8_t packet[] = {
                0x80, 0xE6, 0x00, 0x01,
                0x00, 0x01, 0x5F, 0x90,
                0x01, 0x02, 0x03, 0x04,
                0x65, 0x99
            };

            rtc_reset_fake(TURBO_MEDIA_WEBRTC_ROLE_PLAYER);
            memset(&events, 0, sizeof(events));
            runtime = rtc_test_runtime_create(8u, 8u);
            check_not_null(runtime);
            check_equal(turbo_media_source_key_init(&key, "default", "live", "cam"),
                         TURBO_MEDIA_OK);

            memset(&publisher_config, 0, sizeof(publisher_config));
            publisher_config.protocol = TURBO_MEDIA_PROTOCOL_RTSP;
            publisher_config.role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER;
            publisher_config.key = key;
            publisher_config.tracks = &track;
            publisher_config.track_count = 1;
            check_equal(turbo_media_server_protocol_session_open(
                             runtime, &publisher_config, &publisher),
                         TURBO_MEDIA_OK);

            memset(&frame, 0, sizeof(frame));
            frame.track_id = 0;
            frame.data = packet;
            frame.size = sizeof(packet);
            frame.pts = 90000;
            frame.dts = 90000;
            frame.is_keyframe = 1;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                         TURBO_MEDIA_OK);

            memset(&config, 0, sizeof(config));
            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER;
            config.resource_path = "/live/cam";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            config.replay_cached = 1;
            config.on_state = rtc_capture_state;
            config.user_data = &events;
            check_equal(turbo_media_webrtc_session_create_with_backend(
                             &config, &rtc_fake_ops, answer, sizeof(answer),
                             NULL, &session),
                         TURBO_MEDIA_OK);
            check_equal(rtc_fake.add_send_track_count, 1);
            check_equal(rtc_fake.send_count, 0);

            rtc_fake.emit_connected = 1;
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_OK);
            check_equal(turbo_media_webrtc_session_state(session),
                         TURBO_MEDIA_WEBRTC_PEER_CONNECTED);
            check_equal(events.state_count, 1);
            check_equal(events.last_state, TURBO_MEDIA_WEBRTC_PEER_CONNECTED);
            check_equal(rtc_fake.start_track_count, 1);
            check_equal(rtc_fake.send_count, 1);
            check_equal(rtc_fake.last_sent_track_id, 0);
            check_equal(rtc_fake.last_sent_size, sizeof(packet));
            check_equal(rtc_fake.last_sent_byte, 0x99);

            packet[sizeof(packet) - 1] = 0xAA;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                         TURBO_MEDIA_OK);
            check_equal(rtc_fake.send_count, 1); /* No send on media owner. */
            packet[sizeof(packet) - 1] = 0xCC;   /* Queue owns the admitted copy. */
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_OK);
            check_equal(rtc_fake.send_count, 2);
            check_equal(rtc_fake.last_sent_byte, 0xAA);

            /* Leave an admitted packet pending on the player owner. Source
             * end cancels it, notifies CLOSED once, and releases the peer
             * without needing to destroy the player wrapper first. */
            packet[sizeof(packet) - 1] = 0xBB;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                         TURBO_MEDIA_OK);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(rtc_fake.send_count, 2);
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_ERR_SOURCE_ENDED);
            check_equal(turbo_media_webrtc_session_state(session), TURBO_MEDIA_WEBRTC_PEER_CLOSED);
            check_equal(turbo_media_webrtc_session_last_error(session), TURBO_MEDIA_ERR_SOURCE_ENDED);
            check_equal(events.state_count, 2);
            check_equal(events.last_state, TURBO_MEDIA_WEBRTC_PEER_CLOSED);
            check_equal(rtc_fake.destroy_count, 1);
            check_equal(rtc_fake.send_count, 2);
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_ERR_SOURCE_ENDED);
            check_equal(events.state_count, 2);
            turbo_media_webrtc_session_destroy(session);
            check_equal(rtc_fake.destroy_count, 1);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(stats.subscriptions_ended, 1u);
            check_equal(stats.subscriptions_failed, 0u);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("relays WHIP RTP through Pipeline and propagates source end to WHEP") {
            static const char pipeline_yaml[] =
                "api_version: turbo.media.pipeline/v1\n"
                "id: whip-to-whep\n"
                "nodes:\n"
                "  - { id: source, kind: source, factory: media.runtime_source, config: { url: default/live/whip } }\n"
                "  - { id: depay, kind: demux, factory: rtp.depacketize }\n"
                "  - { id: pay, kind: mux, factory: rtp.packetize }\n"
                "  - { id: sink, kind: sink, factory: media.runtime_sink, config: { url: default/live/whep } }\n"
                "edges:\n"
                "  - { from: source.out, to: depay.in }\n"
                "  - { from: depay.video, to: pay.video }\n"
                "  - { from: pay.out, to: sink.in }\n";
            turbo_media_server_runtime_t *runtime = NULL;
            turbo_media_webrtc_session_t *whip = NULL;
            turbo_media_webrtc_session_t *whep = NULL;
            turbo_media_webrtc_backend_peer_t *whip_peer = NULL;
            turbo_media_webrtc_session_config_t config;
            turbo_pipeline_t *pipeline = NULL;
            turbo_pipeline_error_t pipeline_error;
            rtc_pipeline_run_t run;
            sync_thread_t thread = NULL;
            char answer[64];
            int wait_count;
            uint8_t idr_packet[] = {
                0x80, 0xE6, 0x00, 0x2A,
                0x00, 0x01, 0x5F, 0x90,
                0x01, 0x02, 0x03, 0x04,
                0x65, 0x88
            };

            memset(&run, 0, sizeof(run));
            runtime = rtc_test_runtime_create(8u, 8u);
            check_not_null(runtime);
            if (!runtime) goto rtc_pipeline_cleanup;

            memset(&config, 0, sizeof(config));
            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER;
            config.resource_path = "/live/whip";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            check_equal(turbo_media_webrtc_session_create_with_backend(
                             &config, &rtc_fake_ops, answer, sizeof(answer),
                             NULL, &whip),
                         TURBO_MEDIA_OK);
            whip_peer = rtc_fake_peer;
            check_not_null(whip_peer);
            if (!whip_peer) goto rtc_pipeline_cleanup;

            pipeline = turbo_pipeline_create_from_yaml(
                pipeline_yaml, sizeof(pipeline_yaml) - 1u, &pipeline_error);
            if (!pipeline)
                fprintf(stderr, "WHIP/WHEP pipeline config error: %s\n",
                        pipeline_error.message);
            check_not_null(pipeline);
            if (!pipeline) goto rtc_pipeline_cleanup;
            check_equal(turbo_pipeline_bind_server_runtime(
                             pipeline, runtime, &pipeline_error),
                         TURBO_PIPELINE_OK);
            check_equal(turbo_pipeline_prepare(pipeline, &pipeline_error),
                         TURBO_PIPELINE_OK);
            if (turbo_pipeline_state(pipeline) != TURBO_PIPELINE_STATE_PREPARED)
                goto rtc_pipeline_cleanup;

            rtc_reset_fake(TURBO_MEDIA_WEBRTC_ROLE_PLAYER);
            memset(&config, 0, sizeof(config));
            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER;
            config.resource_path = "/live/whep";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            check_equal(turbo_media_webrtc_session_create_with_backend(
                             &config, &rtc_fake_ops, answer, sizeof(answer),
                             NULL, &whep),
                         TURBO_MEDIA_OK);
            rtc_fake.emit_connected = 1;
            check_equal(turbo_media_webrtc_session_pump(whep), TURBO_MEDIA_OK);
            check_equal(turbo_media_webrtc_session_state(whep),
                         TURBO_MEDIA_WEBRTC_PEER_CONNECTED);

            run.pipeline = pipeline;
            check_equal(sync_thread_create(&thread, rtc_run_pipeline, &run), 0);
            for (wait_count = 0; wait_count < 100 &&
                                 turbo_pipeline_state(pipeline) !=
                                     TURBO_PIPELINE_STATE_RUNNING;
                 ++wait_count)
                sleep_ms(1);
            check_equal(turbo_pipeline_state(pipeline),
                         TURBO_PIPELINE_STATE_RUNNING);
            check_equal(whip_peer->config.on_rtp(
                             whip_peer->config.user_data,
                             &whip_peer->tracks[0], idr_packet,
                             sizeof(idr_packet)),
                         TURBO_MEDIA_OK);
            for (wait_count = 0;
                 wait_count < 1000 &&
                 atomic_load_explicit(&rtc_fake.send_count,
                                      memory_order_acquire) < 1;
                 ++wait_count) {
                check_equal(turbo_media_webrtc_session_pump(whep), TURBO_MEDIA_OK);
                sleep_ms(1);
            }
            check_equal(atomic_load_explicit(&rtc_fake.send_count,
                                              memory_order_acquire),
                         1);
            check_equal(rtc_fake.last_sent_track_id, 0);
            check_equal(rtc_fake.last_sent_size, sizeof(idr_packet));
            check_equal(rtc_fake.last_sent_byte, 0x88);

            /* Terminate the upstream publisher, not the pipeline runner.
             * The input notification must wake the runner and retire the
             * output generation before it returns. WHEP settles on pump. */
            turbo_media_webrtc_session_destroy(whip);
            whip = NULL;
            check_equal(sync_thread_join(&thread), 0);
            sync_thread_destroy(&thread);
            thread = NULL;
            check_equal(run.status, TURBO_PIPELINE_ESOURCEENDED);
            check_equal(turbo_pipeline_state(pipeline), TURBO_PIPELINE_STATE_STOPPED);
            turbo_media_server_stats_t ended;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &ended), TURBO_MEDIA_OK);
            check_equal(ended.source_count, 0u);
            check_equal(ended.sources_removed, 2u);
            check_equal(ended.subscriptions_removed, 2u);
            check_equal(ended.subscriptions_ended, 2u);
            check_equal(ended.subscriptions_failed, 0u);
            check_equal(turbo_media_webrtc_session_pump(whep), TURBO_MEDIA_ERR_SOURCE_ENDED);
            check_equal(turbo_media_webrtc_session_state(whep), TURBO_MEDIA_WEBRTC_PEER_CLOSED);
            check_equal(atomic_load_explicit(&rtc_fake.send_count, memory_order_acquire), 1);

        rtc_pipeline_cleanup:
            if (thread) {
                (void)turbo_pipeline_request_stop(pipeline);
                (void)sync_thread_join(&thread);
                sync_thread_destroy(&thread);
            }
            turbo_media_webrtc_session_destroy(whep);
            turbo_pipeline_destroy(pipeline);
            turbo_media_webrtc_session_destroy(whip);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("reports terminal send failure on the player owner") {
            turbo_media_server_runtime_t *runtime;
            turbo_media_protocol_session_t *publisher = NULL;
            turbo_media_protocol_session_config_t publisher_config;
            turbo_media_webrtc_session_config_t config;
            turbo_media_webrtc_session_t *session = NULL;
            turbo_media_track_info_t track = rtc_h264_track();
            turbo_media_frame_t frame;
            turbo_media_source_key_t key;
            char answer[64];
            uint8_t packet[14] = {0x80, 0xE6};

            rtc_reset_fake(TURBO_MEDIA_WEBRTC_ROLE_PLAYER);
            runtime = rtc_test_runtime_create(8u, 8u);
            check_not_null(runtime);
            check_equal(turbo_media_source_key_init(&key, "default", "live", "cam"),
                         TURBO_MEDIA_OK);
            memset(&publisher_config, 0, sizeof(publisher_config));
            publisher_config.protocol = TURBO_MEDIA_PROTOCOL_RTSP;
            publisher_config.role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER;
            publisher_config.key = key;
            publisher_config.tracks = &track;
            publisher_config.track_count = 1;
            check_equal(turbo_media_server_protocol_session_open(
                             runtime, &publisher_config, &publisher),
                         TURBO_MEDIA_OK);

            memset(&config, 0, sizeof(config));
            config.runtime = runtime;
            config.role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER;
            config.resource_path = "/live/cam";
            config.remote_offer_sdp = RTC_TEST_OFFER;
            check_equal(turbo_media_webrtc_session_create_with_backend(
                             &config, &rtc_fake_ops, answer, sizeof(answer),
                             NULL, &session),
                         TURBO_MEDIA_OK);
            rtc_fake.emit_connected = 1;
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_OK);

            memset(&frame, 0, sizeof(frame));
            frame.track_id = 0;
            frame.data = packet;
            frame.size = sizeof(packet);
            rtc_fake.fail_send = 1;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                         TURBO_MEDIA_OK);
            check_equal(rtc_fake.send_count, 0);
            check_equal(turbo_media_webrtc_session_pump(session), TURBO_MEDIA_ERR_STATE);
            check_equal(turbo_media_webrtc_session_state(session), TURBO_MEDIA_WEBRTC_PEER_FAILED);
            check_equal(turbo_media_webrtc_session_last_error(session),
                         TURBO_MEDIA_ERR_STATE);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                         TURBO_MEDIA_OK);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(stats.frames_published, 2u);
            check_equal(rtc_fake.send_count, 0);

            turbo_media_webrtc_session_destroy(session);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("retires a full player queue and cancels pending RTP without harming the publisher") {
            turbo_media_server_runtime_t *runtime = rtc_test_runtime_create(8u, 8u);
            turbo_media_protocol_session_t *publisher = NULL;
            turbo_media_webrtc_session_t *player = NULL;
            turbo_media_track_info_t track = rtc_h264_track();
            turbo_media_source_key_t key;
            char answer[64];
            uint8_t packet[14] = {0x80, 0xE6};
            rtc_reset_fake(TURBO_MEDIA_WEBRTC_ROLE_PLAYER);
            check_equal(turbo_media_source_key_init(&key, "default", "live", "bounded"),
                         TURBO_MEDIA_OK);
            const turbo_media_protocol_session_config_t publish = {
                .protocol = TURBO_MEDIA_PROTOCOL_RTSP, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
                .key = key, .tracks = &track, .track_count = 1
            };
            check_equal(turbo_media_server_protocol_session_open(runtime, &publish, &publisher),
                         TURBO_MEDIA_OK);
            const turbo_media_webrtc_session_config_t play = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER,
                .resource_path = "/live/bounded", .remote_offer_sdp = RTC_TEST_OFFER,
                .send_queue_capacity = 1, .send_queue_max_bytes = sizeof(packet),
                .max_rtp_packet_bytes = sizeof(packet)
            };
            check_equal(turbo_media_webrtc_session_create_with_backend(
                &play, &rtc_fake_ops, answer, sizeof(answer), NULL, &player), TURBO_MEDIA_OK);
            rtc_fake.emit_connected = 1;
            check_equal(turbo_media_webrtc_session_pump(player), TURBO_MEDIA_OK);
            const turbo_media_frame_t frame = {.track_id = 0, .data = packet, .size = sizeof(packet)};
            packet[13] = 0xAA;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                        TURBO_MEDIA_OK);
            packet[13] = 0xBB;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                        TURBO_MEDIA_OK);
            check_equal(rtc_fake.send_count, 0);
            check_equal(turbo_media_webrtc_session_pump(player), TURBO_MEDIA_ERR_FULL);
            check_equal(turbo_media_webrtc_session_last_error(player), TURBO_MEDIA_ERR_FULL);
            check_equal(turbo_media_webrtc_session_state(player), TURBO_MEDIA_WEBRTC_PEER_FAILED);
            check_equal(rtc_fake.send_count, 0);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                        TURBO_MEDIA_OK);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.frames_published, 3u);
            check_equal(stats.subscriptions_failed, 1u);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(rtc_fake.send_count, 0);
            turbo_media_webrtc_session_destroy(player);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("maps native WHIP sender reports while bounding mixed publishers and reclaiming source generations") {
            static const char uri[] = "rtsp://127.0.0.1:20620/live/whip-production";
            static const uint8_t video_rtp[] = {
                0x80, 0xe6, 0, 1, 0, 1, 0x5f, 0x90, 1, 2, 3, 4, 0x65, 0x99
            };
            static const uint8_t audio_rtp[] = {
                0x80, 0x6f, 0, 2, 0, 0, 0xbb, 0x80, 5, 6, 7, 8, 0xf8, 0xff, 0xfe
            };
            static const uint8_t video_next[] = {
                0x80, 0xe6, 0, 2, 0, 1, 0x6b, 0x48, 1, 2, 3, 4, 0x65, 0x9a
            };
            static const uint8_t audio_next[] = {
                0x80, 0xef, 0, 3, 0, 0, 0xbf, 0x40, 5, 6, 7, 8, 0xf8, 0xff, 0xfe
            };
            static const char other_uri[] = "rtsp://127.0.0.1:20620/live/other";
            static const char bounded_uri[] = "rtsp://127.0.0.1:20621/live/whip-production";
            static const char bounded_other_uri[] = "rtsp://127.0.0.1:20621/live/other";
            static const char overflow_uri[] = "rtsp://127.0.0.1:20620/live/overflow";
            static const char other_sdp[] =
                "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=rtsp-source\r\nt=0 0\r\n"
                "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n";
            static const uint8_t other_first[] = {
                0x80, 0xe0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0xb1, 0x65, 0xb1
            };
            static const uint8_t other_replaced[] = {
                0x80, 0xe0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0xb2, 0x65, 0xb2
            };
            turbo_media_server_runtime_t *runtime = rtc_test_runtime_create(2u, 8u);
            turbo_media_rtsp_server_adapter_t *server = NULL, *bounded_server = NULL;
            turbo_rtsp_client_t *player = NULL;
            turbo_rtsp_client_t *replay_player = NULL, *rejected = NULL;
            turbo_rtsp_client_t *other_pub = NULL, *other_player = NULL, *overflow_pub = NULL;
            turbo_rtsp_client_t *stale = NULL, *replacement_player = NULL;
            turbo_peer_connection_t *remote = NULL, *overflow_remote = NULL;
            turbo_media_webrtc_session_t *session = NULL, *overflow_session = NULL;
            turbo_media_protocol_session_t *clock_observer = NULL;
            rtc_native_clock_capture_t clock_capture = {0};
            atomic_init(&clock_capture.counts[0], 0u);
            atomic_init(&clock_capture.counts[1], 0u);
            rtc_native_capture_t capture = {
                .video = {.expected = {
                              {.payload = video_rtp + 12u, .payload_len = sizeof(video_rtp) - 12u,
                               .timestamp = 90000u, .payload_type = 102u, .marker = 1u},
                              {.payload = video_next + 12u, .payload_len = sizeof(video_next) - 12u,
                               .timestamp = 93000u, .payload_type = 102u, .marker = 1u}},
                          .expected_count = 2u},
                .audio = {.expected = {
                              {.payload = audio_rtp + 12u, .payload_len = sizeof(audio_rtp) - 12u,
                               .timestamp = 48000u, .payload_type = 111u, .marker = 0u},
                              {.payload = audio_next + 12u, .payload_len = sizeof(audio_next) - 12u,
                               .timestamp = 48960u, .payload_type = 111u, .marker = 1u}},
                          .expected_count = 2u}
            };
            rtc_native_capture_t replay_capture = {
                .video = {.expected_count = 1u}, .audio = {.expected_count = 1u}
            };
            replay_capture.video.expected[0] = capture.video.expected[0];
            replay_capture.audio.expected[0] = capture.audio.expected[0];
            rtc_native_capture_t overflow_capture = {0};
            rtc_native_capture_init(&capture);
            rtc_native_capture_init(&replay_capture);
            rtc_native_capture_init(&overflow_capture);
            const turbo_rtsp_server_config_t rtsp_config = {
                .bind_host = "127.0.0.1", .port = RTC_RTSP_REVERSE_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                /* Two replay RTP records, two SR/SDES records and PLAY response. */
                .connection_capacity = 7u, .send_queue_capacity = 16u,
                .send_queue_bytes = 512u * 1024u, .client_timeout_ms = 60000u
            };
            const turbo_media_rtsp_server_adapter_config_t adapter_config = {
                .vhost = "default", .session_id = "native-whip", .replay_cached = 1
            };
            /* One legal record slot, with normal byte capacity. The owner
             * handling PLAY cannot drain that FIFO while Runtime replays. */
            const turbo_rtsp_server_config_t bounded_config = {
                .bind_host = "127.0.0.1", .port = RTC_RTSP_BOUNDED_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .connection_capacity = 1u, .send_queue_capacity = 8u,
                .peer_send_queue_capacity = 1u,
                .send_queue_bytes = 512u * 1024u, .client_timeout_ms = 60000u
            };
            const turbo_media_rtsp_server_adapter_config_t bounded_adapter = {
                .vhost = "default", .session_id = "native-whip-bounded", .replay_cached = 1
            };
            const turbo_rtsp_client_config_t bounded_client = {
                .host = "127.0.0.1", .port = RTC_RTSP_BOUNDED_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .timeout_ms = 3000u
            };
            const turbo_rtsp_client_config_t player_config = {
                .host = "127.0.0.1", .port = RTC_RTSP_REVERSE_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .timeout_ms = RTC_NATIVE_TIMEOUT_MS
            };
            const turbo_rtsp_client_config_t other_config = {
                .host = "127.0.0.1", .port = RTC_RTSP_REVERSE_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .timeout_ms = 3000u
            };
            const turbo_rtsp_push_announce_t other_announce = {
                .uri = other_uri, .sdp = other_sdp, .sdp_len = sizeof(other_sdp) - 1u
            };
            const turbo_rtsp_push_track_t other_track = {
                .control_uri = "rtsp://127.0.0.1:20620/live/other/trackID=0",
                .rtp_channel = 0u, .rtcp_channel = 1u
            };
            const turbo_rtsp_push_announce_t overflow_announce = {
                .uri = overflow_uri, .sdp = other_sdp, .sdp_len = sizeof(other_sdp) - 1u
            };
            const turbo_rtsp_push_track_t overflow_track = {
                .control_uri = "rtsp://127.0.0.1:20620/live/overflow/trackID=0",
                .rtp_channel = 0u, .rtcp_channel = 1u
            };
            const turbo_peer_config_t remote_config = {
                .allow_loopback = 1, .disable_datachannel = 1, .user_data = &capture
            };
            const turbo_peer_callbacks_t remote_callbacks = {.on_state_change = rtc_native_state};
            const turbo_media_track_config_t video_config = {
                .type = TURBO_RTC_MEDIA_TRACK_VIDEO, .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
                .codec = TURBO_CODEC_H264,
                .video = {.width = 16, .height = 16, .framerate = 30, .bitrate = 100000,
                          .keyframe_interval = 30}
            };
            const turbo_media_track_config_t audio_config = {
                .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
                .codec = TURBO_CODEC_OPUS,
                .audio = {.sample_rate = 48000, .channels = 2, .bitrate = 64000, .frame_size_ms = 20}
            };
            char offer[32768], answer[32768], overflow_offer[32768];
            size_t answer_length = 0;
            turbo_media_source_key_t key, other_key, overflow_key;
            turbo_media_track_metadata_t metadata[8] = {0}, other_metadata[1] = {0};
            turbo_media_source_description_t source = {0}, other_before = {0}, other_after = {0}, survivor = {0};
            turbo_media_server_stats_t stats = {0};
            uint8_t channel = 0, received[256];
            size_t received_size = 0;
            int result = TURBO_MEDIA_ERR_STATE;

            if (!runtime) goto native_whip_cleanup;
            server = turbo_media_server_rtsp_adapter_create(runtime, &rtsp_config, &adapter_config);
            if (!server || turbo_media_server_rtsp_adapter_start(server) != TURBO_MEDIA_OK)
                goto native_whip_cleanup;
            remote = turbo_peer_connection_create(&remote_config, &remote_callbacks);
            if (!remote) goto native_whip_cleanup;
            turbo_media_track_t *video_send = turbo_peer_connection_add_track_ex(remote, &video_config);
            turbo_media_track_t *audio_send = turbo_peer_connection_add_track_ex(remote, &audio_config);
            if (!video_send || !audio_send ||
                turbo_peer_connection_create_offer(remote, offer, sizeof(offer)) <= 0)
                goto native_whip_cleanup;
            const turbo_media_webrtc_session_config_t publisher = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER,
                .resource_path = "/live/whip-production", .remote_offer_sdp = offer,
                .allow_loopback = 1
            };
            if (turbo_media_webrtc_session_create(&publisher, answer, sizeof(answer), &answer_length,
                    &session) != TURBO_MEDIA_OK || !session)
                goto native_whip_cleanup;
            check_greater(answer_length, 0);
            check_contains(answer, "a=recvonly");
            check_contains(answer, "a=rtpmap:102 H264/90000");
            check_contains(answer, "a=rtpmap:111 opus/48000/2");
            if (turbo_peer_connection_set_remote_description(remote, "answer", answer) != 0 ||
                rtc_native_wait(session, remote, &capture, 0) != TURBO_MEDIA_OK ||
                turbo_media_track_start(video_send) != 0 ||
                turbo_media_track_start(audio_send) != 0)
                goto native_whip_cleanup;

            if (turbo_media_source_key_init(&key, "default", "live", "whip-production") != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &source) != TURBO_MEDIA_OK ||
                source.track_count != 2u)
                goto native_whip_cleanup;
            check_equal(metadata[0].track_id, 0);
            check_equal(metadata[0].payload_type, 102);
            check_equal(metadata[0].clock_rate, 90000);
            check_equal(metadata[1].track_id, 1);
            check_equal(metadata[1].payload_type, 111);
            check_equal(metadata[1].clock_rate, 48000);
            check_equal(metadata[1].channels, 2);
            player = turbo_rtsp_client_create(&player_config);
            if (!player || turbo_rtsp_client_connect(player) != 0 ||
                turbo_rtsp_client_describe(player, uri) != 0 ||
                turbo_rtsp_client_get_media_track_count(player) != 2u)
                goto native_whip_cleanup;
            const turbo_rtsp_client_media_track_t *video = turbo_rtsp_client_get_media_track(player, 0u);
            const turbo_rtsp_client_media_track_t *audio = turbo_rtsp_client_get_media_track(player, 1u);
            if (!video || !audio) goto native_whip_cleanup;
            check_equal(video->media, "video");
            check_equal(video->encoding_name, "H264");
            check_equal(video->payload_type, 102);
            check_equal(video->clock_rate, 90000);
            check_equal(audio->media, "audio");
            check_equal(audio->encoding_name, "opus");
            check_equal(audio->payload_type, 111);
            check_equal(audio->clock_rate, 48000);
            /* SETUP order and channel numbers are independent of source track ids. */
            if (turbo_rtsp_client_setup_play_interleaved_track_index(player, 1u, 2u, 3u) != 0 ||
                turbo_rtsp_client_setup_play_interleaved_track_index(player, 0u, 6u, 7u) != 0 ||
                turbo_rtsp_client_play(player, "npt=0-") != 0)
                goto native_whip_cleanup;
            /* Independent TCP publisher and native SRTP publisher share the owner.
             * Hold a negotiated but not subscribed player against the TCP generation. */
            other_pub = rtc_native_prepare_rtsp_recorder(&other_config, &other_announce, &other_track);
            if (!other_pub || turbo_rtsp_client_record(other_pub) != 0 ||
                turbo_media_source_key_init(&other_key, "default", "live", "other") != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_describe_source(runtime, &other_key, other_metadata, 1u,
                    &other_before) != TURBO_MEDIA_OK || other_before.track_count != 1u)
                goto native_whip_cleanup;
            other_player = rtc_native_prepare_rtsp_player(&other_config, other_uri, 1u);
            stale = rtc_native_prepare_rtsp_player(&other_config, other_uri, 1u);
            if (!other_player || !stale || turbo_rtsp_client_play(other_player, "npt=0-") != 0 ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 2u || stats.subscriptions_created != 2u)
                goto native_whip_cleanup;

            /* A third distinct source must fail after real RTSP SETUP, not
             * because transport resources or the request itself are invalid. */
            overflow_pub = rtc_native_prepare_rtsp_recorder(&other_config, &overflow_announce, &overflow_track);
            if (!overflow_pub || turbo_rtsp_client_record(overflow_pub) != -1 ||
                turbo_rtsp_client_get_last_response(overflow_pub)->status_code != 453 ||
                turbo_media_source_key_init(&overflow_key, "default", "live", "overflow") != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_describe_source(runtime, &overflow_key, metadata, 8u,
                    &survivor) != TURBO_MEDIA_ERR_NOT_FOUND)
                goto native_whip_cleanup;

            /* A distinct real WHIP offer is subject to the very same registry
             * limit. No SDP answer or session handle may escape rejection. */
            const turbo_peer_config_t overflow_remote_config = {
                .allow_loopback = 1, .disable_datachannel = 1, .user_data = &overflow_capture
            };
            overflow_remote = turbo_peer_connection_create(&overflow_remote_config, &remote_callbacks);
            if (!overflow_remote ||
                !turbo_peer_connection_add_track_ex(overflow_remote, &video_config) ||
                turbo_peer_connection_create_offer(overflow_remote, overflow_offer, sizeof(overflow_offer)) <= 0)
                goto native_whip_cleanup;
            const turbo_media_webrtc_session_config_t overflow_publisher = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PUBLISHER,
                .resource_path = "/live/overflow", .remote_offer_sdp = overflow_offer,
                .allow_loopback = 1
            };
            answer_length = 0;
            if (turbo_media_webrtc_session_create(&overflow_publisher, answer, sizeof(answer),
                    &answer_length, &overflow_session) != TURBO_MEDIA_ERR_FULL ||
                overflow_session || answer_length != 0u ||
                turbo_media_server_runtime_describe_source(runtime, &overflow_key, metadata, 8u,
                    &survivor) != TURBO_MEDIA_ERR_NOT_FOUND ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 2u || stats.tracks_registered != 3u ||
                stats.frames_published != 0u || stats.sources_removed != 0u ||
                stats.subscriptions_created != 2u || stats.subscriptions_removed != 0u ||
                stats.subscriptions_failed != 0u || stats.subscriptions_ended != 0u)
                goto native_whip_cleanup;

            const turbo_media_protocol_session_config_t observe_clock = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
                .key = key, .source_generation = source.generation,
                .delivery = {rtc_native_clock_frame, rtc_native_clock_terminal, &clock_capture}
            };
            if (turbo_media_server_protocol_session_open(runtime, &observe_clock, &clock_observer)
                    != TURBO_MEDIA_OK)
                goto native_whip_cleanup;
            /* Submit on both real transport legs before collecting either output. */
            if (turbo_rtsp_client_send_interleaved_frame(other_pub, 0u, other_first, sizeof(other_first)) != 0 ||
                turbo_media_track_send_rtp_packet(video_send, video_rtp, sizeof(video_rtp), NULL) != 0 ||
                rtc_native_wait_publications(runtime, session, remote, 2u, &stats) != TURBO_MEDIA_OK ||
                turbo_media_track_send_rtp_packet(audio_send, audio_rtp, sizeof(audio_rtp), NULL) != 0 ||
                rtc_native_wait_publications(runtime, session, remote, 3u, &stats) != TURBO_MEDIA_OK ||
                rtc_native_read_rtsp_av(player, &capture, &clock_capture, 0u, 1u) != 0 ||
                rtc_native_read_rtsp_exact(other_player, other_first, sizeof(other_first)) != 0)
                goto native_whip_cleanup;
            const uint64_t first_pair_at = monotonic_ms();

            /* The real WHIP keyframe was admitted before audio. A normal
             * replay subscriber must receive both cached records, proving
             * the exact same legal media is available to the bounded server. */
            replay_player = rtc_native_prepare_rtsp_player(&player_config, uri, 2u);
            if (!replay_player || turbo_rtsp_client_play(replay_player, "npt=0-") != 0 ||
                rtc_native_read_rtsp_av(replay_player, &replay_capture, &clock_capture, 0u, 1u) != 0 ||
                atomic_load_explicit(&replay_capture.video.packets, memory_order_acquire) != 1u ||
                atomic_load_explicit(&replay_capture.audio.packets, memory_order_acquire) != 1u ||
                atomic_load_explicit(&replay_capture.video.mismatches, memory_order_relaxed) != 0u ||
                atomic_load_explicit(&replay_capture.audio.mismatches, memory_order_relaxed) != 0u ||
                turbo_rtsp_client_teardown(replay_player) != 0)
                goto native_whip_cleanup;
            turbo_rtsp_client_destroy(replay_player);
            replay_player = NULL;
            bounded_server = turbo_media_server_rtsp_adapter_create(runtime, &bounded_config, &bounded_adapter);
            if (!bounded_server || turbo_media_server_rtsp_adapter_start(bounded_server) != TURBO_MEDIA_OK)
                goto native_whip_cleanup;
            rejected = rtc_native_prepare_rtsp_player(&bounded_client, bounded_uri, 2u);
            if (!rejected ||
                turbo_rtsp_client_play(rejected, "npt=0-") != -1 ||
                turbo_rtsp_client_recv_interleaved_frame(rejected, &channel, received,
                    sizeof(received), &received_size) == 0 ||
                turbo_rtsp_client_teardown(rejected) != -1 ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 2u || stats.frames_published != 3u ||
                stats.subscriptions_created != 4u || stats.subscriptions_removed != 1u ||
                stats.subscriptions_ended != 0u || stats.subscriptions_failed != 0u)
                goto native_whip_cleanup;
            /* A partial replay is rejected before live subscription admission.
             * Its queued prefix must never reach the wire. Keep the rejected
             * client alive through reuse of the bounded server's sole slot. */

            /* Lose the TCP publisher transport without RTSP TEARDOWN. Keep the
             * old players alive to prove retirement and stale generation rejection. */
            turbo_rtsp_client_destroy(other_pub);
            other_pub = NULL;
            const uint64_t lost_at = monotonic_ms();
            int lookup;
            do {
                turbo_peer_connection_poll(remote);
                if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK)
                    goto native_whip_cleanup;
                lookup = turbo_media_server_runtime_describe_source(runtime, &other_key,
                    other_metadata, 1u, &other_after);
                if (lookup != TURBO_MEDIA_OK) break;
                sleep_ms(1);
            } while (monotonic_ms() - lost_at < RTC_NATIVE_TIMEOUT_MS);
            if (lookup != TURBO_MEDIA_ERR_NOT_FOUND ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u,
                    &survivor) != TURBO_MEDIA_OK ||
                survivor.generation != source.generation || survivor.track_count != 2u ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.sources_removed != 1u ||
                stats.subscriptions_removed != 2u || stats.subscriptions_ended != 1u ||
                stats.subscriptions_failed != 0u)
                goto native_whip_cleanup;

            /* With a source slot now free, a fresh RECORD on the previously
             * rejected RTSP transport succeeds. Its retirement cannot affect
             * the surviving WHIP generation or the old player's generation. */
            if (turbo_rtsp_client_record(overflow_pub) != 0 ||
                turbo_media_server_runtime_describe_source(runtime, &overflow_key, other_metadata, 1u,
                    &survivor) != TURBO_MEDIA_OK || survivor.track_count != 1u ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 2u || stats.tracks_registered != 4u ||
                stats.sources_removed != 1u || stats.frames_published != 3u ||
                turbo_rtsp_client_teardown(overflow_pub) != 0 ||
                turbo_media_server_runtime_describe_source(runtime, &overflow_key, other_metadata, 1u,
                    &survivor) != TURBO_MEDIA_ERR_NOT_FOUND)
                goto native_whip_cleanup;
            /* The original key can now be created under a fresh generation. */
            other_pub = rtc_native_prepare_rtsp_recorder(&other_config, &other_announce, &other_track);
            if (!other_pub || turbo_rtsp_client_record(other_pub) != 0 ||
                turbo_media_server_runtime_describe_source(runtime, &other_key,
                    other_metadata, 1u, &other_after) != TURBO_MEDIA_OK ||
                other_after.generation == other_before.generation ||
                turbo_rtsp_client_play(stale, "npt=0-") != -1 ||
                turbo_rtsp_client_get_last_response(stale)->status_code != 404)
                goto native_whip_cleanup;
            /* The replacement source has no replay records yet. Its live
             * playback on the same bounded server proves slot retirement. */
            replacement_player = rtc_native_prepare_rtsp_player(&bounded_client, bounded_other_uri, 1u);
            if (!replacement_player || turbo_rtsp_client_play(replacement_player, "npt=0-") != 0)
                goto native_whip_cleanup;
            /* The original two packets have already bound the receive SSRCs.
             * Drive the actual 5s RTCP report timers on both peers, with
             * bounded scheduling margin. No injected report or local
             * arrival timestamp may satisfy the metadata assertions below. */
            do {
                turbo_peer_connection_poll(remote);
                if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_OK)
                    goto native_whip_cleanup;
                sleep_ms(1);
            } while (monotonic_ms() - first_pair_at < 6000u);
            if (turbo_rtsp_client_send_interleaved_frame(other_pub, 0u,
                    other_replaced, sizeof(other_replaced)) != 0 ||
                turbo_media_track_send_rtp_packet(video_send, video_next, sizeof(video_next), NULL) != 0 ||
                turbo_media_track_send_rtp_packet(audio_send, audio_next, sizeof(audio_next), NULL) != 0 ||
                rtc_native_wait_publications(runtime, session, remote, 6u, &stats) != TURBO_MEDIA_OK ||
                rtc_native_read_rtsp_av(player, &capture, &clock_capture, 1u, 2u) != 0 ||
                rtc_native_read_rtsp_exact(replacement_player, other_replaced, sizeof(other_replaced)) != 0 ||
                turbo_rtsp_client_recv_interleaved_frame(other_player, &channel, received,
                    sizeof(received), &received_size) == 0 ||
                turbo_rtsp_client_teardown(other_player) != -1)
                goto native_whip_cleanup;
            turbo_media_server_protocol_session_close(clock_observer);
            clock_observer = NULL;
            if (clock_capture.error != TURBO_MEDIA_OK ||
                atomic_load_explicit(&clock_capture.counts[0], memory_order_acquire) != 2u ||
                atomic_load_explicit(&clock_capture.counts[1], memory_order_acquire) != 2u ||
                clock_capture.rounds[1][0].pts != 93000 || clock_capture.rounds[1][1].pts != 48960 ||
                !clock_capture.rounds[1][0].has_sender_ntp || !clock_capture.rounds[1][1].has_sender_ntp ||
                !clock_capture.rounds[1][0].sender_ntp || !clock_capture.rounds[1][1].sender_ntp)
                goto native_whip_cleanup;
            if (turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u,
                    &survivor) != TURBO_MEDIA_OK || survivor.generation != source.generation ||
                turbo_rtsp_client_teardown(replacement_player) != 0 ||
                turbo_rtsp_client_teardown(other_pub) != 0)
                goto native_whip_cleanup;
            /* Explicit publisher destruction closes the WHIP source; the live
             * RTSP generation must retire without player-initiated TEARDOWN. */
            turbo_media_webrtc_session_destroy(session);
            session = NULL;
            if (turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &source)
                    != TURBO_MEDIA_ERR_NOT_FOUND ||
                turbo_rtsp_client_recv_interleaved_frame(player, &channel, received,
                    sizeof(received), &received_size) == 0 ||
                turbo_rtsp_client_teardown(player) != -1)
                goto native_whip_cleanup;
            result = turbo_media_server_runtime_get_stats(runtime, &stats);

        native_whip_cleanup:
            if (clock_observer) turbo_media_server_protocol_session_close(clock_observer);
            turbo_media_webrtc_session_destroy(overflow_session);
            turbo_media_webrtc_session_destroy(session);
            if (overflow_remote) turbo_peer_connection_destroy(overflow_remote);
            if (remote) turbo_peer_connection_destroy(remote);
            turbo_rtsp_client_destroy(replacement_player);
            turbo_rtsp_client_destroy(rejected);
            turbo_rtsp_client_destroy(replay_player);
            turbo_rtsp_client_destroy(stale);
            turbo_rtsp_client_destroy(other_player);
            turbo_rtsp_client_destroy(overflow_pub);
            turbo_rtsp_client_destroy(other_pub);
            turbo_rtsp_client_destroy(player);
            turbo_media_server_rtsp_adapter_destroy(bounded_server);
            turbo_media_server_rtsp_adapter_destroy(server);
            turbo_media_server_runtime_destroy(runtime);
            check_equal(result, TURBO_MEDIA_OK);
            check_equal(atomic_load_explicit(&capture.video.packets, memory_order_acquire), 2u);
            check_equal(atomic_load_explicit(&capture.video.mismatches, memory_order_relaxed), 0u);
            check_equal(atomic_load_explicit(&capture.audio.packets, memory_order_acquire), 2u);
            check_equal(atomic_load_explicit(&capture.audio.mismatches, memory_order_relaxed), 0u);
            check_equal(stats.frames_published, 6u);
            check_equal(stats.source_count, 0u);
            check_equal(stats.sources_removed, 4u);
            check_equal(stats.tracks_registered, 5u);
            check_equal(stats.subscriptions_created, 5u);
            check_equal(stats.subscriptions_removed, 5u);
            check_equal(stats.subscriptions_ended, 2u);
            check_equal(stats.subscriptions_failed, 0u);
        }

        it("retains the WHIP source and WHEP queue across ICE fragment restarts") {
            check_equal(rtc_native_qualify_session_restart(), 0);
        }

        it("retains a pending RTP repair across real ICE restart and path replacement") {
            check_equal(rtc_native_qualify_restart(), 0);
        }

        it("preserves sender clocks and a unique shared SDP/RTCP CNAME through native WHEP fanout") {
            static const char uri[] = "rtsp://127.0.0.1:20619/live/whep-production";
            static const char sdp[] =
                "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=rtsp-source\r\nt=0 0\r\n"
                "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n"
                "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 opus/48000/2\r\na=control:trackID=1\r\n";
            static const uint8_t video_rtp[] = {
                0x80, 0xe0, 0, 1, 0, 1, 0x5f, 0x90, 1, 2, 3, 4, 0x65, 0x99
            };
            static const uint8_t audio_rtp[] = {
                0x80, 0x61, 0, 2, 0, 0, 0xbb, 0x80, 5, 6, 7, 8, 0xf8, 0xff, 0xfe
            };
            static const uint8_t video_next[] = {
                0x80, 0xe0, 0, 2, 0, 1, 0x6b, 0x48, 1, 2, 3, 4, 0x65, 0x9a
            };
            static const uint8_t audio_next[] = {
                0x80, 0xe1, 0, 3, 0, 0, 0xbf, 0x40, 5, 6, 7, 8, 0xf8, 0xff, 0xfe
            };
            /* SRs use a shared sender instant at different RTP tick origins.
             * The second pair is 20 ms after both anchors. */
            static const uint8_t video_sr[] = {
                0x80, 200, 0, 6, 1, 2, 3, 4,
                0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0,
                0, 1, 0x64, 0x40, 0, 0, 0, 1, 0, 0, 0, 2,
                0x81, 202, 0, 2, 1, 2, 3, 4, 1, 1, 'x', 0
            };
            static const uint8_t audio_sr[] = {
                0x80, 200, 0, 6, 5, 6, 7, 8,
                0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0,
                0, 0, 0xbb, 0x80, 0, 0, 0, 1, 0, 0, 0, 3,
                0x81, 202, 0, 2, 5, 6, 7, 8, 1, 1, 'x', 0
            };
            turbo_media_server_runtime_t *runtime = rtc_test_runtime_create(8u, 3u);
            turbo_media_rtsp_server_adapter_t *server = NULL;
            turbo_rtsp_client_t *publisher = NULL;
            turbo_rtsp_client_t *rtsp_player = NULL, *rejected_rtsp = NULL, *replacement_rtsp = NULL;
            turbo_peer_connection_t *remote = NULL, *slow_remote = NULL, *rejected_remote = NULL;
            turbo_media_webrtc_session_t *session = NULL, *slow_session = NULL, *rejected_session = NULL;
            rtc_whep_proxy_t *proxy = NULL;
            uint16_t receiver_port = 0, sender_port = 0;
            rtc_native_capture_t capture = {
                .video = {.expected = {
                              {.payload = video_rtp + 12u, .payload_len = sizeof(video_rtp) - 12u,
                               .timestamp = 90000u, .payload_type = 102u, .marker = 1u},
                              {.payload = video_next + 12u, .payload_len = sizeof(video_next) - 12u,
                               .timestamp = 93000u, .payload_type = 102u, .marker = 1u}},
                          .expected_count = 2u},
                .audio = {.expected = {
                              {.payload = audio_rtp + 12u, .payload_len = sizeof(audio_rtp) - 12u,
                               .timestamp = 48000u, .payload_type = 111u, .marker = 0u},
                              {.payload = audio_next + 12u, .payload_len = sizeof(audio_next) - 12u,
                               .timestamp = 48960u, .payload_type = 111u, .marker = 1u}},
                          .expected_count = 2u}
            };
            capture.video.expected_sender_ntp = UINT64_C(0x12345678051eb851);
            capture.video.expected_sender_timestamp = 93000u;
            capture.video.clock_rate = 90000u;
            capture.audio.expected_sender_ntp = UINT64_C(0x12345678051eb851);
            capture.audio.expected_sender_timestamp = 48960u;
            capture.audio.clock_rate = 48000u;
            rtc_native_capture_t slow_capture = {0}, rejected_capture = {0};
            rtc_native_capture_init(&capture);
            rtc_native_capture_init(&slow_capture);
            rtc_native_capture_init(&rejected_capture);
            const turbo_rtsp_server_config_t rtsp_config = {
                .bind_host = "127.0.0.1", .port = RTC_RTSP_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .connection_capacity = 4u, .send_queue_capacity = 8u,
                .send_queue_bytes = 512u * 1024u,
                .client_timeout_ms = 60000u
            };
            const turbo_media_rtsp_server_adapter_config_t adapter_config = {
                .vhost = "default", .session_id = "native-whep"
            };
            const turbo_rtsp_client_config_t publisher_config = {
                .host = "127.0.0.1", .port = RTC_RTSP_PORT,
                .control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                .timeout_ms = RTC_NATIVE_TIMEOUT_MS
            };
            const turbo_rtsp_push_announce_t announce = {
                .uri = uri, .sdp = sdp, .sdp_len = sizeof(sdp) - 1u
            };
            const turbo_rtsp_push_track_t video_push = {
                .control_uri = "rtsp://127.0.0.1:20619/live/whep-production/trackID=0",
                .rtp_channel = 0u, .rtcp_channel = 1u
            };
            const turbo_rtsp_push_track_t audio_push = {
                .control_uri = "rtsp://127.0.0.1:20619/live/whep-production/trackID=1",
                .rtp_channel = 2u, .rtcp_channel = 3u
            };
            const turbo_media_track_config_t audio_config = {
                .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
                .codec = TURBO_CODEC_OPUS, .jitter_buffer_ms = 50u,
                .audio = {.sample_rate = 48000, .channels = 2, .bitrate = 64000, .frame_size_ms = 20}
            };
            const turbo_media_track_config_t video_config = {
                .type = TURBO_RTC_MEDIA_TRACK_VIDEO, .direction = TURBO_MEDIA_DIRECTION_RECVONLY,
                .codec = TURBO_CODEC_H264,
                .video = {.width = 16, .height = 16, .framerate = 30, .bitrate = 100000,
                          .keyframe_interval = 30}
            };
            char offer[32768], answer[32768];
            size_t answer_length = 0;
            turbo_media_source_key_t key;
            turbo_media_track_metadata_t metadata[8] = {0};
            turbo_media_source_description_t source = {0}, still_live = {0};
            turbo_media_server_stats_t stats = {0};
            int result = TURBO_MEDIA_ERR_STATE;

            if (!runtime) goto native_whep_cleanup;
            server = turbo_media_server_rtsp_adapter_create(runtime, &rtsp_config, &adapter_config);
            if (!server || turbo_media_server_rtsp_adapter_start(server) != TURBO_MEDIA_OK)
                goto native_whep_cleanup;
            publisher = turbo_rtsp_client_create(&publisher_config);
            if (!publisher || turbo_rtsp_client_connect(publisher) != 0 ||
                turbo_rtsp_client_announce(publisher, &announce) != 0 ||
                turbo_rtsp_client_setup_interleaved(publisher, &video_push) != 0 ||
                turbo_rtsp_client_setup_interleaved(publisher, &audio_push) != 0 ||
                turbo_rtsp_client_record(publisher) != 0) goto native_whep_cleanup;
            if (turbo_media_source_key_init(&key, "default", "live", "whep-production") != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &source) != TURBO_MEDIA_OK ||
                source.track_count != 2u)
                goto native_whep_cleanup;
            check_equal(metadata[0].track_id, 0);
            check_equal(metadata[0].payload_type, 96);
            check_equal(metadata[0].clock_rate, 90000);
            check_equal(metadata[0].codec_name, "H264");
            check_equal(metadata[1].track_id, 1);
            check_equal(metadata[1].payload_type, 97);
            check_equal(metadata[1].clock_rate, 48000);
            check_equal(metadata[1].channels, 2);
            check_equal(metadata[1].codec_name, "opus");

            remote = rtc_native_offer_receiver(&audio_config, &video_config,
                &capture, offer, sizeof(offer));
            proxy = rtc_whep_proxy_create();
            if (!remote || !proxy ||
                rtc_whep_proxy_rewrite_sdp(offer, sizeof(offer), rtc_whep_proxy_port(proxy),
                    &receiver_port) != 0) goto native_whep_cleanup;
            const turbo_media_webrtc_session_config_t player = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER,
                .resource_path = "/live/whep-production", .remote_offer_sdp = offer,
                .allow_loopback = 1
            };
            if (turbo_media_webrtc_session_create(&player, answer, sizeof(answer), &answer_length,
                    &session) != TURBO_MEDIA_OK || !session) goto native_whep_cleanup;
            check_greater(answer_length, 0);
            check_contains(answer, "a=sendonly");
            check_contains(answer, "a=mid:0");
            check_contains(answer, "a=mid:1");
            check_contains(answer, "a=rtpmap:111 opus/48000/2");
            check_contains(answer, "a=rtpmap:102 H264/90000");
            check_contains(answer, "profile-level-id=42e01f");
            check_contains(answer, "packetization-mode=1");
            if (rtc_native_expect_cname(&capture, answer) != 0 ||
                rtc_whep_proxy_rewrite_sdp(answer, sizeof(answer), rtc_whep_proxy_port(proxy),
                    &sender_port) != 0 ||
                rtc_whep_proxy_start(proxy, receiver_port, sender_port) != 0 ||
                turbo_peer_connection_set_remote_description(remote, "answer", answer) != 0)
                goto native_whep_cleanup;
            if (rtc_native_wait(session, remote, &capture, 0u) != TURBO_MEDIA_OK)
                goto native_whep_cleanup;
            /* Negotiate another real WHEP subscriber with one packet slot.
             * Withhold its owner pump only after connection completes. */
            slow_remote = rtc_native_offer_receiver(&audio_config, &video_config,
                &slow_capture, offer, sizeof(offer));
            if (!slow_remote) goto native_whep_cleanup;
            const turbo_media_webrtc_session_config_t slow_player = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER,
                .resource_path = "/live/whep-production", .remote_offer_sdp = offer,
                .allow_loopback = 1, .send_queue_capacity = 1u
            };
            if (turbo_media_webrtc_session_create(&slow_player, answer, sizeof(answer), &answer_length,
                    &slow_session) != TURBO_MEDIA_OK || !slow_session ||
                rtc_native_expect_cname(&slow_capture, answer) != 0 ||
                strcmp(capture.video.expected_cname, slow_capture.video.expected_cname) == 0 ||
                turbo_peer_connection_set_remote_description(slow_remote, "answer", answer) != 0 ||
                rtc_native_wait(slow_session, slow_remote, &slow_capture, 0u) != TURBO_MEDIA_OK)
                goto native_whep_cleanup;

            /* Subscribe RTSP after both WHEP subscribers. Publication must
             * continue to healthy endpoints despite queue admission failure. */
            rtsp_player = rtc_native_prepare_rtsp_player(&publisher_config, uri, 2u);
            if (!rtsp_player || turbo_rtsp_client_play(rtsp_player, "npt=0-") != 0 ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.subscriptions_created != 3u ||
                stats.subscriptions_removed != 0u || stats.subscriptions_failed != 0u)
                goto native_whep_cleanup;
            /* Both protocols hit the same source-level subscriber capacity.
             * RTSP SETUP succeeds but PLAY must return 453. Native WHEP
             * negotiates transport but cannot admit a fourth subscription. */
            rejected_rtsp = rtc_native_prepare_rtsp_player(&publisher_config, uri, 2u);
            if (!rejected_rtsp || turbo_rtsp_client_play(rejected_rtsp, "npt=0-") != -1 ||
                turbo_rtsp_client_get_last_response(rejected_rtsp)->status_code != 453)
                goto native_whep_cleanup;
            rejected_remote = rtc_native_offer_receiver(&audio_config, &video_config,
                &rejected_capture, offer, sizeof(offer));
            if (!rejected_remote) goto native_whep_cleanup;
            const turbo_media_webrtc_session_config_t rejected_player = {
                .runtime = runtime, .role = TURBO_MEDIA_WEBRTC_ROLE_PLAYER,
                .resource_path = "/live/whep-production", .remote_offer_sdp = offer,
                .allow_loopback = 1
            };
            if (turbo_media_webrtc_session_create(&rejected_player, answer, sizeof(answer), &answer_length,
                    &rejected_session) != TURBO_MEDIA_OK || !rejected_session ||
                rtc_native_expect_cname(&rejected_capture, answer) != 0 ||
                strcmp(capture.video.expected_cname, rejected_capture.video.expected_cname) == 0 ||
                strcmp(slow_capture.video.expected_cname, rejected_capture.video.expected_cname) == 0 ||
                turbo_peer_connection_set_remote_description(rejected_remote, "answer", answer) != 0 ||
                rtc_native_wait(rejected_session, rejected_remote, &rejected_capture, 0u) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_last_error(rejected_session) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_state(rejected_session) != TURBO_MEDIA_WEBRTC_PEER_FAILED ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.subscriptions_created != 3u ||
                stats.subscriptions_removed != 0u || stats.subscriptions_failed != 0u ||
                stats.subscriptions_ended != 0u)
                goto native_whep_cleanup;
            const uint64_t initial_send_ms = monotonic_ms();
            if (turbo_rtsp_client_send_interleaved_frame(publisher, 0u, video_rtp, sizeof(video_rtp)) != 0 ||
                turbo_rtsp_client_send_interleaved_frame(publisher, 2u, audio_rtp, sizeof(audio_rtp)) != 0 ||
                rtc_native_wait(session, remote, &capture, 1u) != TURBO_MEDIA_OK ||
                rtc_native_read_rtsp_pair_exact(rtsp_player, video_rtp, sizeof(video_rtp),
                    audio_rtp, sizeof(audio_rtp), 0u) != 0)
                goto native_whep_cleanup;
            /* The Runtime has detached the full queue, but the player owner
             * has not pumped. Resuming it must settle the original error. */
            if (turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.frames_published != 2u ||
                stats.subscriptions_created != 3u || stats.subscriptions_removed != 1u ||
                stats.subscriptions_failed != 1u || stats.subscriptions_ended != 0u ||
                turbo_media_webrtc_session_state(slow_session) != TURBO_MEDIA_WEBRTC_PEER_CONNECTED ||
                turbo_media_webrtc_session_pump(slow_session) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_last_error(slow_session) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_state(slow_session) != TURBO_MEDIA_WEBRTC_PEER_FAILED)
                goto native_whep_cleanup;
            turbo_peer_connection_poll(slow_remote);
            /* Exactly one source slot has been reclaimed. Admit a fresh RTSP
             * generation while the original RTSP and healthy WHEP remain
             * subscribed and both rejected/failed WHEP objects remain alive. */
            replacement_rtsp = rtc_native_prepare_rtsp_player(&publisher_config, uri, 2u);
            if (!replacement_rtsp || turbo_rtsp_client_play(replacement_rtsp, "npt=0-") != 0 ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.frames_published != 2u ||
                stats.subscriptions_created != 4u || stats.subscriptions_removed != 1u ||
                stats.subscriptions_failed != 1u || stats.subscriptions_ended != 0u ||
                atomic_load_explicit(&slow_capture.video.packets, memory_order_acquire) != 0u ||
                atomic_load_explicit(&slow_capture.audio.packets, memory_order_acquire) != 0u ||
                turbo_rtsp_client_teardown(rejected_rtsp) != 0 ||
                turbo_rtsp_client_teardown(rtsp_player) != 0 ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 1u || stats.frames_published != 2u ||
                stats.subscriptions_created != 4u || stats.subscriptions_removed != 2u ||
                stats.subscriptions_ended != 0u || stats.subscriptions_failed != 1u ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 8u, &still_live) != TURBO_MEDIA_OK ||
                still_live.generation != source.generation || still_live.track_count != 2u)
                goto native_whep_cleanup;
            /* Without an upstream anchor, a relay SR must not fabricate
             * local wall-clock synchronization. Receive both zero-clock
             * reports before sending the actual RTSP SRs. */
            if (rtc_native_wait_sender_reports(session, remote, &capture, 0) != TURBO_MEDIA_OK ||
                turbo_rtsp_client_send_interleaved_frame(publisher, 1u, video_sr, sizeof(video_sr)) != 0 ||
                turbo_rtsp_client_send_interleaved_frame(publisher, 3u, audio_sr, sizeof(audio_sr)) != 0)
                goto native_whep_cleanup;
            /* Both live subscribers receive fresh A/V. The WHEP leg
             * remaps SSRC and PT, but its SR preserves the source clock. */
            if (turbo_rtsp_client_send_interleaved_frame(publisher, 0u, video_next, sizeof(video_next)) != 0 ||
                turbo_rtsp_client_send_interleaved_frame(publisher, 2u, audio_next, sizeof(audio_next)) != 0 ||
                rtc_native_wait(session, remote, &capture, 2u) != TURBO_MEDIA_OK ||
                rtc_native_read_rtsp_pair_exact(replacement_rtsp, video_next, sizeof(video_next),
                    audio_next, sizeof(audio_next), UINT64_C(0x12345678051eb851)) != 0 ||
                turbo_rtsp_client_teardown(replacement_rtsp) != 0 ||
                rtc_native_wait_sender_reports(session, remote, &capture, 1) != TURBO_MEDIA_OK)
                goto native_whep_cleanup;
            if (rtc_whep_qualify_repair(session, remote, publisher, &capture.audio,
                    initial_send_ms) != TURBO_MEDIA_OK ||
                rtc_whep_qualify_suppression(session, remote, publisher, &capture.audio,
                    proxy) != TURBO_MEDIA_OK ||
                rtc_whep_qualify_dynamic_burst(session, remote, publisher, &capture.audio,
                    proxy) != TURBO_MEDIA_OK)
                goto native_whep_cleanup;
            if (turbo_rtsp_client_teardown(publisher) != 0)
                goto native_whep_cleanup;
            if (turbo_media_webrtc_session_pump(session) != TURBO_MEDIA_ERR_SOURCE_ENDED ||
                turbo_media_webrtc_session_pump(slow_session) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_state(slow_session) != TURBO_MEDIA_WEBRTC_PEER_FAILED ||
                turbo_media_webrtc_session_pump(rejected_session) != TURBO_MEDIA_ERR_FULL ||
                turbo_media_webrtc_session_state(rejected_session) != TURBO_MEDIA_WEBRTC_PEER_FAILED)
                goto native_whep_cleanup;
            check_equal(turbo_media_webrtc_session_state(session), TURBO_MEDIA_WEBRTC_PEER_CLOSED);
            result = turbo_media_server_runtime_get_stats(runtime, &stats);

        native_whep_cleanup:
            turbo_media_webrtc_session_destroy(rejected_session);
            turbo_media_webrtc_session_destroy(slow_session);
            turbo_media_webrtc_session_destroy(session);
            if (rejected_remote) turbo_peer_connection_destroy(rejected_remote);
            if (slow_remote) turbo_peer_connection_destroy(slow_remote);
            if (remote) turbo_peer_connection_destroy(remote);
            rtc_whep_proxy_destroy(proxy);
            turbo_rtsp_client_destroy(replacement_rtsp);
            turbo_rtsp_client_destroy(rejected_rtsp);
            turbo_rtsp_client_destroy(rtsp_player);
            turbo_rtsp_client_destroy(publisher);
            turbo_media_server_rtsp_adapter_destroy(server);
            turbo_media_server_runtime_destroy(runtime);
            check_equal(result, TURBO_MEDIA_OK);
            check_equal(atomic_load_explicit(&capture.video.packets, memory_order_acquire), 2u);
            check_equal(atomic_load_explicit(&capture.video.mismatches, memory_order_relaxed), 0u);
            check_equal(atomic_load_explicit(&capture.audio.packets, memory_order_acquire), 2u);
            check_equal(atomic_load_explicit(&capture.audio.mismatches, memory_order_relaxed), 0u);
            check_equal(atomic_load_explicit(&capture.video.report_mismatches, memory_order_relaxed), 0u);
            check_equal(atomic_load_explicit(&capture.audio.report_mismatches, memory_order_relaxed), 0u);
            check_true(atomic_load_explicit(&capture.video.mapped_reports, memory_order_acquire) > 0u);
            check_true(atomic_load_explicit(&capture.audio.mapped_reports, memory_order_acquire) > 0u);
            check_equal(atomic_load_explicit(&capture.video.cname_mismatches, memory_order_relaxed), 0u);
            check_equal(atomic_load_explicit(&capture.audio.cname_mismatches, memory_order_relaxed), 0u);
            check_greater_equal(atomic_load_explicit(&capture.video.cname_reports, memory_order_acquire), 2u);
            check_greater_equal(atomic_load_explicit(&capture.audio.cname_reports, memory_order_acquire), 2u);
            check_equal(capture.audio.repair_frames, 3u);
            check_equal(capture.audio.repair_decode_error, 0);
            check_equal(capture.audio.suppressed_frames, 2u);
            check_equal(capture.audio.suppressed_decode_error, 0);
            check_equal(capture.audio.burst_frames, RTC_WHEP_BURST_COUNT);
            check_equal(capture.audio.burst_decode_error, 0);
            check_equal(stats.frames_published, 17u);
            check_equal(stats.source_count, 0u);
            check_equal(stats.sources_removed, 1u);
            check_equal(atomic_load_explicit(&slow_capture.video.packets, memory_order_acquire), 0u);
            check_equal(atomic_load_explicit(&slow_capture.audio.packets, memory_order_acquire), 0u);
            check_equal(atomic_load_explicit(&rejected_capture.video.packets, memory_order_acquire), 0u);
            check_equal(atomic_load_explicit(&rejected_capture.audio.packets, memory_order_acquire), 0u);
            check_equal(stats.subscriptions_created, 4u);
            check_equal(stats.subscriptions_removed, 4u);
            check_equal(stats.subscriptions_ended, 1u);
            check_equal(stats.subscriptions_failed, 1u);
        }
    }
}

#else

suite("turbo_media_webrtc") {
    group("disabled") {
        it("is not built when RTC is disabled") {
            check_true(1);
        }
    }
}

#endif
