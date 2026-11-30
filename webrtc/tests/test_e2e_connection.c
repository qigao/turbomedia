/**
 * test_e2e_connection.c - End-to-end P2P connection test
 *
 * Tests complete WebRTC connection flow:
 * 1. ICE gathering
 * 2. Candidate exchange
 * 3. DTLS handshake
 * 4. SCTP association
 * 5. DataChannel messaging
 */

#include "tinytest.h"
#include "turbo_datachannel.h"
#include "turbo_media_engine.h"
#include "ice_integration.h"
#include <core/clock.h>
#include <threads/threads.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>

#define TEST_TIMEOUT_MS 30000
#define MESSAGE_COUNT 10
#define TEST_CANDIDATE_CAPACITY 512

typedef struct {
    /* Peer A (offerer) */
    turbo_dc_context_t *ctx_a;
    turbo_dc_peer_t *peer_a;
    ice_integration_ctx_t *ice_a;
    turbo_media_context_t *media_a;
    
    /* Peer B (answerer) */
    turbo_dc_context_t *ctx_b;
    turbo_dc_peer_t *peer_b;
    ice_integration_ctx_t *ice_b;
    
    /* Credentials exchange */
    char ufrag_a[32], pwd_a[64];
    char ufrag_b[32], pwd_b[64];
    char candidates_a[ICE_MAX_CANDIDATES][TEST_CANDIDATE_CAPACITY];
    char candidates_b[ICE_MAX_CANDIDATES][TEST_CANDIDATE_CAPACITY];
    /* Each ICE owner publishes its candidate bytes before the count.
     * The controller exchanges candidates only after gathering completes. */
    atomic_int candidate_count_a;
    atomic_int candidate_count_b;

    /* DataChannel and ICE callbacks run on different native owners. */
    atomic_int ice_connected_a;
    atomic_int ice_connected_b;
    atomic_int dtls_connected_a;
    atomic_int dtls_connected_b;
    atomic_int channel_open_a;
    atomic_int channel_open_b;
    atomic_int messages_sent_a;
    atomic_int messages_received_b;
    atomic_int messages_sent_b;
    atomic_int messages_received_a;

    /* First failure is sticky; callbacks never write shared string storage. */
    _Atomic(const char *) error_reason;
} e2e_test_ctx_t;

static e2e_test_ctx_t g_ctx;

/* ============================================================================
 * Helper Functions
 * ============================================================================ */

static void fail_test(const char *reason) {
    const char *expected = NULL;
    atomic_compare_exchange_strong(&g_ctx.error_reason, &expected, reason);
}

static int messages_complete(void) {
    return atomic_load(&g_ctx.messages_sent_a) >= MESSAGE_COUNT &&
           atomic_load(&g_ctx.messages_sent_b) >= MESSAGE_COUNT &&
           atomic_load(&g_ctx.messages_received_a) >= MESSAGE_COUNT &&
           atomic_load(&g_ctx.messages_received_b) >= MESSAGE_COUNT;
}

static void publish_candidate(char candidates[][TEST_CANDIDATE_CAPACITY],
                              atomic_int *count, const char *sdp) {
    const int i = atomic_load(count);
    if (i >= ICE_MAX_CANDIDATES) {
        fail_test("ICE candidate capacity exceeded");
        return;
    }
    const int n = snprintf(candidates[i], TEST_CANDIDATE_CAPACITY, "%s", sdp);
    if (n < 0 || n >= TEST_CANDIDATE_CAPACITY) {
        fail_test("ICE candidate exceeds fixture capacity");
        return;
    }
    atomic_store(count, i + 1);
}

/* ============================================================================
 * Forward Declarations
 * ============================================================================ */
static void on_channel_open_a(turbo_dc_channel_t *channel, void *user_data);
static void on_message_a(turbo_dc_channel_t *channel, const void *data, size_t len, int is_binary, void *user_data);
static void on_message_b(turbo_dc_channel_t *channel, const void *data, size_t len, int is_binary, void *user_data);

/* ============================================================================
 * ICE Callbacks
 * ============================================================================ */

static void on_candidate_a(const char *candidate_sdp, void *user_data) {
    (void)user_data;
    publish_candidate(g_ctx.candidates_a, &g_ctx.candidate_count_a, candidate_sdp);
}

static void on_candidate_b(const char *candidate_sdp, void *user_data) {
    (void)user_data;
    publish_candidate(g_ctx.candidates_b, &g_ctx.candidate_count_b, candidate_sdp);
}

static void on_ice_state_a(ice_state_t state, void *user_data) {
    (void)user_data;
    
    printf("Peer A ICE state: %d\n", state);
    
    if (state == ICE_STATE_CONNECTED || state == ICE_STATE_COMPLETED) {
        g_ctx.ice_connected_a = 1;
        printf("Peer A ICE CONNECTED\n");
    } else if (state == ICE_STATE_FAILED) {
        printf("Peer A ICE FAILED\n");
        fail_test("ICE failed on peer A");
    }
}

static void on_ice_state_b(ice_state_t state, void *user_data) {
    (void)user_data;
    
    printf("Peer B ICE state: %d\n", state);
    
    if (state == ICE_STATE_CONNECTED || state == ICE_STATE_COMPLETED) {
        g_ctx.ice_connected_b = 1;
        printf("Peer B ICE CONNECTED\n");
    } else if (state == ICE_STATE_FAILED) {
        printf("Peer B ICE FAILED\n");
        fail_test("ICE failed on peer B");
    }
}

/* Candidate exchange is performed by the controller after both owner
 * gathering operations complete, never synchronously from an ICE callback. */

/* ============================================================================
 * DataChannel Callbacks
 * ============================================================================ */

static void on_peer_state_a(turbo_dc_peer_t *peer, turbo_dc_state_t old_state,
                             turbo_dc_state_t new_state, void *user_data) {
    (void)peer;
    (void)old_state;
    (void)user_data;
    
    if (new_state == TURBO_DC_STATE_CONNECTED) {
        g_ctx.dtls_connected_a = 1;
        
        /* Create and open channel */
        turbo_dc_channel_t *channel = turbo_dc_channel_create(peer, "test-channel", NULL);
        if (!channel) {
            fail_test("DataChannel creation failed on peer A");
            return;
        }
        turbo_dc_channel_on_open(channel, on_channel_open_a);
        turbo_dc_channel_on_message(channel, on_message_a);
        if (turbo_dc_channel_open(channel) != 0)
            fail_test("DataChannel open failed on peer A");
    } else if (new_state == TURBO_DC_STATE_FAILED) {
        fail_test("DTLS failed on peer A");
    }
}

static void on_peer_state_b(turbo_dc_peer_t *peer, turbo_dc_state_t old_state,
                             turbo_dc_state_t new_state, void *user_data) {
    (void)peer;
    (void)old_state;
    (void)user_data;
    
    if (new_state == TURBO_DC_STATE_CONNECTED) {
        g_ctx.dtls_connected_b = 1;
    } else if (new_state == TURBO_DC_STATE_FAILED) {
        fail_test("DTLS failed on peer B");
    }
}

static void on_channel_open_a(turbo_dc_channel_t *channel, void *user_data) {
    (void)user_data;
    
    g_ctx.channel_open_a = 1;
    
    /* Start sending messages */
    for (int i = 0; i < MESSAGE_COUNT; i++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Hello from A #%d", i);
        if (turbo_dc_channel_send(channel, msg, strlen(msg), 0) != 0) {
            fail_test("DataChannel send failed on peer A");
            return;
        }
        atomic_fetch_add(&g_ctx.messages_sent_a, 1);
    }
}

static void on_channel_open_b(turbo_dc_channel_t *channel, void *user_data) {
    (void)user_data;
    
    g_ctx.channel_open_b = 1;
    
    /* Start sending messages */
    for (int i = 0; i < MESSAGE_COUNT; i++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Hello from B #%d", i);
        if (turbo_dc_channel_send(channel, msg, strlen(msg), 0) != 0) {
            fail_test("DataChannel send failed on peer B");
            return;
        }
        atomic_fetch_add(&g_ctx.messages_sent_b, 1);
    }
}

static void on_message_a(turbo_dc_channel_t *channel, const void *data,
                         size_t len, int is_binary, void *user_data) {
    (void)channel;
    (void)is_binary;
    (void)user_data;
    
    const int index = atomic_load(&g_ctx.messages_received_a);
    char expected[64];
    snprintf(expected, sizeof(expected), "Hello from B #%d", index);
    if (is_binary || index >= MESSAGE_COUNT ||
        len != strlen(expected) || memcmp(data, expected, len) != 0) {
        fail_test("Message content mismatch on peer A");
        return;
    }
    atomic_fetch_add(&g_ctx.messages_received_a, 1);
}

static void on_message_b(turbo_dc_channel_t *channel, const void *data,
                         size_t len, int is_binary, void *user_data) {
    (void)channel;
    (void)is_binary;
    (void)user_data;
    
    const int index = atomic_load(&g_ctx.messages_received_b);
    char expected[64];
    snprintf(expected, sizeof(expected), "Hello from A #%d", index);
    if (is_binary || index >= MESSAGE_COUNT ||
        len != strlen(expected) || memcmp(data, expected, len) != 0) {
        fail_test("Message content mismatch on peer B");
        return;
    }
    atomic_fetch_add(&g_ctx.messages_received_b, 1);
}

static void on_incoming_channel_b(turbo_dc_peer_t *peer, turbo_dc_channel_t *channel,
                                   void *user_data) {
    (void)peer;
    (void)user_data;
    
    /* The peer owns the channel; this callback borrows it only on owner. */
    turbo_dc_channel_on_open(channel, on_channel_open_b);
    turbo_dc_channel_on_message(channel, on_message_b);
}

/* ============================================================================
 * Test Setup
 * ============================================================================ */

void setUp(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    atomic_init(&g_ctx.candidate_count_a, 0);
    atomic_init(&g_ctx.candidate_count_b, 0);
    atomic_init(&g_ctx.ice_connected_a, 0);
    atomic_init(&g_ctx.ice_connected_b, 0);
    atomic_init(&g_ctx.dtls_connected_a, 0);
    atomic_init(&g_ctx.dtls_connected_b, 0);
    atomic_init(&g_ctx.channel_open_a, 0);
    atomic_init(&g_ctx.channel_open_b, 0);
    atomic_init(&g_ctx.messages_sent_a, 0);
    atomic_init(&g_ctx.messages_sent_b, 0);
    atomic_init(&g_ctx.messages_received_a, 0);
    atomic_init(&g_ctx.messages_received_b, 0);
    atomic_init(&g_ctx.error_reason, NULL);
}

void tearDown(void) {
    /* No borrowed channel pointer crosses the owner boundary. Peer close
     * and destroy drain the actual channel/DTLS/SCTP resources. */
    if (g_ctx.media_a) {
        turbo_media_destroy(g_ctx.media_a);
        g_ctx.media_a = NULL;
    }

    /* Quiesce DTLS/SCTP before tearing down ICE underneath it. */
    if (g_ctx.peer_a) {
        turbo_dc_peer_close(g_ctx.peer_a);
    }
    if (g_ctx.peer_b) {
        turbo_dc_peer_close(g_ctx.peer_b);
    }
    for (int i = 0; i < 10; i++) {
        if (g_ctx.peer_a) turbo_dc_peer_poll(g_ctx.peer_a);
        if (g_ctx.peer_b) turbo_dc_peer_poll(g_ctx.peer_b);
        if (g_ctx.ice_a) {
            ice_integration_poll(g_ctx.ice_a);
        }
        if (g_ctx.ice_b) {
            ice_integration_poll(g_ctx.ice_b);
        }
        sleep_ms(1);
    }
    
    /* Clear ICE agent references from peers BEFORE destroying ICE
     * This prevents use-after-free when peer tries to send via destroyed agent */
    if (g_ctx.peer_a) {
        turbo_dc_peer_set_external_transport(g_ctx.peer_a, NULL, NULL);
    }
    if (g_ctx.peer_b) {
        turbo_dc_peer_set_external_transport(g_ctx.peer_b, NULL, NULL);
    }
    
    /* Cleanup ICE */
    if (g_ctx.ice_a) {
        ice_integration_destroy(g_ctx.ice_a);
        g_ctx.ice_a = NULL;
    }
    if (g_ctx.ice_b) {
        ice_integration_destroy(g_ctx.ice_b);
        g_ctx.ice_b = NULL;
    }
    
    /* Cleanup peers */
    if (g_ctx.peer_a) {
        turbo_dc_peer_destroy(g_ctx.peer_a);
        g_ctx.peer_a = NULL;
    }
    if (g_ctx.peer_b) {
        turbo_dc_peer_destroy(g_ctx.peer_b);
        g_ctx.peer_b = NULL;
    }
    
    /* Cleanup contexts */
    if (g_ctx.ctx_a) {
        turbo_dc_context_destroy(g_ctx.ctx_a);
        g_ctx.ctx_a = NULL;
    }
    if (g_ctx.ctx_b) {
        turbo_dc_context_destroy(g_ctx.ctx_b);
        g_ctx.ctx_b = NULL;
    }
    
}

/* ============================================================================
 * Tests
 * ============================================================================ */

void test_e2e_p2p_connection(void) {
    uint64_t deadline = monotonic_ms() + TEST_TIMEOUT_MS;
    /* Create peer A (offerer) */
    turbo_dc_config_t config_a = {
        .is_server = 0,
        .transport = TURBO_DC_TRANSPORT_ICE
    };
    g_ctx.ctx_a = turbo_dc_context_create(&config_a);
    check_not_null(g_ctx.ctx_a);
    if (!g_ctx.ctx_a) return;
    
    g_ctx.peer_a = turbo_dc_peer_create(g_ctx.ctx_a, NULL, 0, NULL);
    check_not_null(g_ctx.peer_a);
    if (!g_ctx.peer_a) return;
    
    turbo_dc_peer_on_state(g_ctx.peer_a, on_peer_state_a);
    
    /* Create peer B (answerer) */
    turbo_dc_config_t config_b = {
        .is_server = 1,
        .transport = TURBO_DC_TRANSPORT_ICE
    };
    g_ctx.ctx_b = turbo_dc_context_create(&config_b);
    check_not_null(g_ctx.ctx_b);
    if (!g_ctx.ctx_b) return;
    
    g_ctx.peer_b = turbo_dc_peer_create(g_ctx.ctx_b, NULL, 0, NULL);
    check_not_null(g_ctx.peer_b);
    if (!g_ctx.peer_b) return;
    
    turbo_dc_peer_on_state(g_ctx.peer_b, on_peer_state_b);
    turbo_dc_peer_on_channel(g_ctx.peer_b, on_incoming_channel_b);
    
    /* Create ICE integration (no STUN servers for local testing) */
    g_ctx.ice_a = ice_integration_create(
        g_ctx.peer_a, NULL,
        NULL, 0,  /* No STUN servers */
        NULL, NULL, NULL, 0
    );
    check_not_null(g_ctx.ice_a);
    if (!g_ctx.ice_a) return;
    
    g_ctx.ice_b = ice_integration_create(
        g_ctx.peer_b, NULL,
        NULL, 0,  /* No STUN servers */
        NULL, NULL, NULL, 0
    );
    check_not_null(g_ctx.ice_b);
    if (!g_ctx.ice_b) return;
    
    /* Enable loopback candidates for local testing */
    ice_integration_set_allow_loopback(g_ctx.ice_a, 1);
    ice_integration_set_allow_loopback(g_ctx.ice_b, 1);
    
    /* Set ICE callbacks */
    ice_integration_on_candidate(g_ctx.ice_a, on_candidate_a, NULL);
    ice_integration_on_candidate(g_ctx.ice_b, on_candidate_b, NULL);
    ice_integration_on_state_change(g_ctx.ice_a, on_ice_state_a, NULL);
    ice_integration_on_state_change(g_ctx.ice_b, on_ice_state_b, NULL);
    
    /* Exchange credentials and certificate fingerprints before admission. */
    int rc = ice_integration_get_local_credentials(g_ctx.ice_a, g_ctx.ufrag_a,
                                          sizeof(g_ctx.ufrag_a), g_ctx.pwd_a, sizeof(g_ctx.pwd_a));
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = ice_integration_get_local_credentials(g_ctx.ice_b, g_ctx.ufrag_b,
                                          sizeof(g_ctx.ufrag_b), g_ctx.pwd_b, sizeof(g_ctx.pwd_b));
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = ice_integration_set_remote_credentials(g_ctx.ice_a, g_ctx.ufrag_b, g_ctx.pwd_b);
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = ice_integration_set_remote_credentials(g_ctx.ice_b, g_ctx.ufrag_a, g_ctx.pwd_a);
    check_equal(rc, 0);
    if (rc != 0) return;

    char fp_hash_a[32], fp_a[128];
    char fp_hash_b[32], fp_b[128];
    rc = turbo_dc_context_get_local_fingerprint(g_ctx.ctx_a, fp_hash_a, sizeof(fp_hash_a),
                                           fp_a, sizeof(fp_a));
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = turbo_dc_context_get_local_fingerprint(g_ctx.ctx_b, fp_hash_b, sizeof(fp_hash_b),
                                           fp_b, sizeof(fp_b));
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = turbo_dc_peer_set_remote_fingerprint(g_ctx.peer_a, fp_hash_b, fp_b);
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = turbo_dc_peer_set_remote_fingerprint(g_ctx.peer_b, fp_hash_a, fp_a);
    check_equal(rc, 0);
    if (rc != 0) return;

    /* Gather sequentially so synchronous candidate callbacks never create a
     * cross-owner AB/BA wait in this single-process test harness. */
    fprintf(stderr, "WebRTC E2E: gather peer A\n");
    rc = ice_integration_start_gathering(g_ctx.ice_a);
    check_equal(rc, 0);
    if (rc != 0) return;
    while (!ice_integration_is_gathering_complete(g_ctx.ice_a) &&
           !atomic_load(&g_ctx.error_reason) && monotonic_ms() < deadline) {
        sleep_ms(1);
    }
    check_true(ice_integration_is_gathering_complete(g_ctx.ice_a));
    if (!ice_integration_is_gathering_complete(g_ctx.ice_a)) return;

    fprintf(stderr, "WebRTC E2E: gather peer B\n");
    rc = ice_integration_start_gathering(g_ctx.ice_b);
    check_equal(rc, 0);
    if (rc != 0) return;
    while (!ice_integration_is_gathering_complete(g_ctx.ice_b) &&
           !atomic_load(&g_ctx.error_reason) && monotonic_ms() < deadline) {
        sleep_ms(1);
    }
    check_true(ice_integration_is_gathering_complete(g_ctx.ice_b));
    if (!ice_integration_is_gathering_complete(g_ctx.ice_b)) return;

    const int count_a = atomic_load(&g_ctx.candidate_count_a);
    const int count_b = atomic_load(&g_ctx.candidate_count_b);
    check_true(count_a > 0 && count_b > 0);
    if (count_a <= 0 || count_b <= 0) return;
    fprintf(stderr, "WebRTC E2E: exchange candidates (%d, %d)\n", count_a, count_b);
    for (int i = 0; i < count_a; ++i) {
        rc = ice_integration_add_remote_candidate(g_ctx.ice_b, g_ctx.candidates_a[i]);
        check_equal(rc, 0);
        if (rc != 0) return;
    }
    for (int i = 0; i < count_b; ++i) {
        rc = ice_integration_add_remote_candidate(g_ctx.ice_a, g_ctx.candidates_b[i]);
        check_equal(rc, 0);
        if (rc != 0) return;
    }
    ice_integration_end_of_candidates(g_ctx.ice_a);
    ice_integration_end_of_candidates(g_ctx.ice_b);
    
    fprintf(stderr, "WebRTC E2E: ICE checks / DTLS / SCTP / messages\n");
    /* Completion is observed by the controller only after both directions'
     * successful sends and verified receives have been published. */
    while (!atomic_load(&g_ctx.error_reason) && !messages_complete()) {
        turbo_dc_peer_poll(g_ctx.peer_a);
        turbo_dc_peer_poll(g_ctx.peer_b);
        ice_integration_poll(g_ctx.ice_a);
        ice_integration_poll(g_ctx.ice_b);
        turbo_dc_handle_timers();
        if (monotonic_ms() >= deadline) {
            fail_test("Test timeout");
            break;
        }
        sleep_ms(10);
    }
    
    const char *reason = atomic_load(&g_ctx.error_reason);
    if (reason) {
        check(0, "%s", reason);
        return;
    }
    check_true(messages_complete());
    if (!messages_complete()) return;
    
    check_true(atomic_load(&g_ctx.ice_connected_a));
    check_true(atomic_load(&g_ctx.ice_connected_b));
    check_true(atomic_load(&g_ctx.dtls_connected_a));
    check_true(atomic_load(&g_ctx.dtls_connected_b));
    check_true(atomic_load(&g_ctx.channel_open_a));
    check_true(atomic_load(&g_ctx.channel_open_b));
    check_equal(atomic_load(&g_ctx.messages_sent_a), MESSAGE_COUNT);
    check_equal(atomic_load(&g_ctx.messages_sent_b), MESSAGE_COUNT);
    check_equal(atomic_load(&g_ctx.messages_received_a), MESSAGE_COUNT);
    check_equal(atomic_load(&g_ctx.messages_received_b), MESSAGE_COUNT);

    {
        turbo_media_track_config_t track_config = {
            .type = TURBO_RTC_MEDIA_TRACK_AUDIO,
            .direction = TURBO_MEDIA_DIRECTION_SENDONLY,
            .codec = TURBO_CODEC_PCMU,
            .audio = {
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
        turbo_media_track_t *track;

        g_ctx.media_a = turbo_media_create(g_ctx.peer_a, NULL);
        check_not_null(g_ctx.media_a);
        if (!g_ctx.media_a) return;
        rc = turbo_media_setup_srtp(g_ctx.media_a);
        check_equal(rc, 0);
        if (rc != 0) return;
        track = turbo_media_add_track(g_ctx.media_a, &track_config);
        check_not_null(track);
        if (!track) return;
        rc = turbo_media_track_start(track);
        check_equal(rc, 0);
        if (rc != 0) return;
        check_equal((int)(turbo_media_track_send_rtp_packet(track, rtp_packet, sizeof(rtp_packet), NULL)), (int)(0));
    }
}

/* ============================================================================
 * Main
 * ============================================================================ */

spec("test_e2e_connection") {
  before_each() { setUp(); }
  after_each() { tearDown(); }
  it("test_e2e_p2p_connection") { test_e2e_p2p_connection(); };
}
