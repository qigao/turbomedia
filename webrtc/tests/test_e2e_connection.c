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
#include "turbo_rtp.h"
#include "ice_integration.h"
#include <core/clock.h>
#include <threads/threads.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>

#define TEST_TIMEOUT_MS 30000
#define MESSAGE_COUNT 10
#define TEST_CANDIDATE_CAPACITY 512
#define TEST_MEDIA_WIRE_CAPACITY 32u
#define TEST_MEDIA_DATAGRAM_BYTES 2048u

/* Test-only ingress handoff. Encrypted datagrams traverse the actual ICE
 * path; the controller can lose/reorder them before production SRTP input
 * and owns all media feeds and timer calls. The DC owner is the producer. */
typedef struct {
    size_t len;
    uint8_t bytes[TEST_MEDIA_DATAGRAM_BYTES];
} e2e_media_datagram_t;

typedef struct {
    atomic_uint published;
    unsigned consumed;
    e2e_media_datagram_t packets[TEST_MEDIA_WIRE_CAPACITY];
} e2e_media_wire_t;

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
    turbo_media_context_t *media_b;
    e2e_media_wire_t wire_a, wire_b;
    unsigned media_nacks;
    unsigned media_frames;
    uint64_t media_timestamps[8];
    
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

static void capture_media_wire(void *user_data, const uint8_t *data, size_t len) {
    e2e_media_wire_t *wire = user_data;
    const unsigned index = atomic_load_explicit(&wire->published, memory_order_relaxed);
    if (index >= TEST_MEDIA_WIRE_CAPACITY || len > TEST_MEDIA_DATAGRAM_BYTES) {
        fail_test("Media wire fixture capacity exceeded");
        return;
    }
    wire->packets[index].len = len;
    memcpy(wire->packets[index].bytes, data, len);
    atomic_store_explicit(&wire->published, index + 1u, memory_order_release);
}

static int media_wire_is_rtp(const e2e_media_datagram_t *packet) {
    return packet->len >= 12u && (packet->bytes[0] >> 6u) == 2u &&
        !(packet->bytes[1] >= 192u && packet->bytes[1] <= 223u);
}

static uint16_t media_wire_seq(const e2e_media_datagram_t *packet) {
    return (uint16_t)(((uint16_t)packet->bytes[2] << 8u) | packet->bytes[3]);
}

static void media_wire_pump(void) {
    turbo_dc_peer_poll(g_ctx.peer_a);
    turbo_dc_peer_poll(g_ctx.peer_b);
    ice_integration_poll(g_ctx.ice_a);
    ice_integration_poll(g_ctx.ice_b);
    turbo_dc_handle_timers();
}

static const e2e_media_datagram_t *wait_media_wire(e2e_media_wire_t *wire, int rtp,
    turbo_media_context_t *media, uint64_t deadline) {
    while (!atomic_load(&g_ctx.error_reason) && monotonic_ms() < deadline) {
        media_wire_pump();
        while (wire->consumed < atomic_load_explicit(&wire->published, memory_order_acquire)) {
            const e2e_media_datagram_t *packet = &wire->packets[wire->consumed++];
            if (media_wire_is_rtp(packet) == rtp) return packet;
            if (turbo_media_feed_data(media, packet->bytes, packet->len) != 0) {
                fail_test("Unexpected media wire datagram rejected");
                return NULL;
            }
        }
        sleep_ms(1);
    }
    return NULL;
}

static void on_media_pcm(turbo_media_track_t *track, const uint8_t *data,
    size_t len, uint64_t timestamp, void *user_data) {
    (void)track;
    (void)user_data;
    if (g_ctx.media_frames >= 8u || len != 320u) {
        fail_test("Unexpected PCMU decoded frame");
        return;
    }
    /* All sent payload samples encode digital silence. */
    for (size_t i = 0; i < len; ++i) {
        if (data[i] != 0u) {
            fail_test("Recovered PCMU payload decoded incorrectly");
            return;
        }
    }
    g_ctx.media_timestamps[g_ctx.media_frames++] = timestamp;
}

static int send_pcmu_rtp(turbo_media_track_t *track, uint32_t timestamp) {
    uint8_t packet[172] = {0x80u, 0u, 0u, 1u,
        (uint8_t)(timestamp >> 24u), (uint8_t)(timestamp >> 16u),
        (uint8_t)(timestamp >> 8u), (uint8_t)timestamp,
        0x12u, 0x34u, 0x56u, 0x78u};
    memset(packet + 12u, 0xff, 160u);
    return turbo_media_track_send_rtp_packet(track, packet, sizeof(packet), NULL);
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
    atomic_init(&g_ctx.wire_a.published, 0u);
    atomic_init(&g_ctx.wire_b.published, 0u);
}

void tearDown(void) {
    /* No borrowed channel pointer crosses the owner boundary. Peer close
     * and destroy drain the actual channel/DTLS/SCTP resources. */
    if (g_ctx.media_a) {
        turbo_media_destroy(g_ctx.media_a);
        g_ctx.media_a = NULL;
    }

    if (g_ctx.media_b) {
        turbo_media_destroy(g_ctx.media_b);
        g_ctx.media_b = NULL;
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
    rc = ice_integration_end_of_candidates(g_ctx.ice_a);
    check_equal(rc, 0);
    if (rc != 0) return;
    rc = ice_integration_end_of_candidates(g_ctx.ice_b);
    check_equal(rc, 0);
    if (rc != 0) return;
    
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
            .jitter_buffer_ms = 450u,
            .audio = {
                .sample_rate = 8000,
                .channels = 1,
                .bitrate = 64000,
                .frame_size_ms = 20,
            },
        };
        g_ctx.media_a = turbo_media_create(g_ctx.peer_a, NULL);
        g_ctx.media_b = turbo_media_create(g_ctx.peer_b, NULL);
        check_not_null(g_ctx.media_a);
        check_not_null(g_ctx.media_b);
        if (!g_ctx.media_a || !g_ctx.media_b) return;

        /* Replace the receive callback only at the test boundary. Neither
         * SRTP protection nor the production NACK sender/handler is mocked. */
        turbo_dc_peer_set_transport_data_handler(g_ctx.peer_a, NULL, NULL);
        turbo_dc_peer_set_transport_data_handler(g_ctx.peer_b, NULL, NULL);
        turbo_dc_peer_set_transport_data_handler(g_ctx.peer_a, capture_media_wire, &g_ctx.wire_a);
        turbo_dc_peer_set_transport_data_handler(g_ctx.peer_b, capture_media_wire, &g_ctx.wire_b);
        check_equal(turbo_media_setup_srtp(g_ctx.media_a), 0);
        check_equal(turbo_media_setup_srtp(g_ctx.media_b), 0);
        turbo_media_track_t *send = turbo_media_add_track(g_ctx.media_a, &track_config);
        track_config.direction = TURBO_MEDIA_DIRECTION_RECVONLY;
        turbo_media_track_t *recv = turbo_media_add_track(g_ctx.media_b, &track_config);
        check_not_null(send);
        check_not_null(recv);
        if (!send || !recv) return;
        turbo_media_track_set_remote_ssrc(recv, turbo_media_track_get_ssrc(send));
        turbo_media_track_on_frame(recv, on_media_pcm);
        check_equal(turbo_media_track_start(send), 0);
        check_equal(turbo_media_track_start(recv), 0);

        /* Send three encrypted datagrams through the real ICE transport.
         * Lose the middle datagram at ingress, before authentication. */
        const uint32_t first_ts = 8000u;
        check_equal(send_pcmu_rtp(send, first_ts), 0);
        check_equal(send_pcmu_rtp(send, first_ts + 160u), 0);
        check_equal(send_pcmu_rtp(send, first_ts + 320u), 0);
        uint64_t media_deadline = monotonic_ms() + 3000u;
        const e2e_media_datagram_t *first = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        const e2e_media_datagram_t *lost = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        const e2e_media_datagram_t *third = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        check_not_null(first);
        check_not_null(lost);
        check_not_null(third);
        if (!first || !lost || !third) return;
        check_equal(media_wire_seq(lost), (uint16_t)(media_wire_seq(first) + 1u));
        check_equal(media_wire_seq(third), (uint16_t)(media_wire_seq(lost) + 1u));
        check_equal(turbo_media_feed_data(g_ctx.media_b, first->bytes, first->len), 0);
        check_equal(turbo_media_feed_data(g_ctx.media_b, third->bytes, third->len), 0);
        turbo_media_handle_timers(g_ctx.media_b);
        check_equal(g_ctx.media_frames, 0u);

        /* The receiver emits real encrypted RTCP Generic NACK; feed it to
         * the sender's authenticated RTCP handler. The sender history must
         * produce the exact missing encrypted RTP datagram on the wire. */
        int nack_received = 0;
        media_deadline = monotonic_ms() + 3000u;
        while (!nack_received && monotonic_ms() < media_deadline) {
            const e2e_media_datagram_t *control = wait_media_wire(&g_ctx.wire_a, 0,
                g_ctx.media_a, media_deadline);
            if (!control) break;
            nack_received = control->len >= 12u && control->bytes[1] == RTCP_RTPFB &&
                (control->bytes[0] & 0x1fu) == RTCP_NACK;
            check_equal(turbo_media_feed_data(g_ctx.media_a, control->bytes, control->len), 0);
        }
        check_true(nack_received);
        if (!nack_received) return;
        ++g_ctx.media_nacks;
        const e2e_media_datagram_t *repair = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        check_not_null(repair);
        if (!repair) return;
        check_equal(repair->len, lost->len);
        check_true(repair->len == lost->len &&
            memcmp(repair->bytes, lost->bytes, lost->len) == 0);
        check_equal(turbo_media_feed_data(g_ctx.media_b, repair->bytes, repair->len), 0);

        while (g_ctx.media_frames < 3u && !atomic_load(&g_ctx.error_reason) &&
               monotonic_ms() < media_deadline) {
            media_wire_pump();
            turbo_media_handle_timers(g_ctx.media_b);
            sleep_ms(1);
        }
        check_equal(g_ctx.media_frames, 3u);
        check_equal(g_ctx.media_timestamps[0], (uint64_t)first_ts);
        check_equal(g_ctx.media_timestamps[1], (uint64_t)first_ts + 160u);
        check_equal(g_ctx.media_timestamps[2], (uint64_t)first_ts + 320u);
        if (g_ctx.media_frames != 3u) return;

        /* Two further packets arrive on the real wire. Withhold both
         * until after the following packet's maximum possible deadline,
         * drop the first, then admit only the successor. Retirement must
         * skip the expired gap without producing a second NACK. */
        check_equal(send_pcmu_rtp(send, first_ts + 480u), 0);
        check_equal(send_pcmu_rtp(send, first_ts + 640u), 0);
        media_deadline = monotonic_ms() + 3000u;
        const e2e_media_datagram_t *expired = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        const e2e_media_datagram_t *successor = wait_media_wire(&g_ctx.wire_b, 1,
            g_ctx.media_b, media_deadline);
        check_not_null(expired);
        check_not_null(successor);
        if (!expired || !successor) return;
        check_equal(media_wire_seq(successor), (uint16_t)(media_wire_seq(expired) + 1u));
        sleep_ms(200u);
        check_equal(turbo_media_feed_data(g_ctx.media_b, successor->bytes, successor->len), 0);
        turbo_media_handle_timers(g_ctx.media_b);
        check_equal(g_ctx.media_frames, 4u);
        check_equal(g_ctx.media_timestamps[3], (uint64_t)first_ts + 640u);

        /* Drain feedback for longer than the existing 100 ms NACK gate;
         * the previously observed positive NACK proves the wire observer. */
        media_deadline = monotonic_ms() + 250u;
        do {
            media_wire_pump();
            turbo_media_handle_timers(g_ctx.media_b);
            while (g_ctx.wire_a.consumed < atomic_load_explicit(
                       &g_ctx.wire_a.published, memory_order_acquire)) {
                const e2e_media_datagram_t *control =
                    &g_ctx.wire_a.packets[g_ctx.wire_a.consumed++];
                if (control->len >= 12u && control->bytes[1] == RTCP_RTPFB &&
                    (control->bytes[0] & 0x1fu) == RTCP_NACK)
                    ++g_ctx.media_nacks;
                check_equal(turbo_media_feed_data(g_ctx.media_a, control->bytes, control->len), 0);
            }
            sleep_ms(1);
        } while (monotonic_ms() < media_deadline);
        check_equal(g_ctx.media_nacks, 1u);
        check_equal(g_ctx.media_frames, 4u);
        turbo_media_stats_t stats = {0};
        turbo_media_track_get_stats(recv, &stats);
        check_equal(stats.frames_recv, 4u);
        check_equal(stats.packets_recv, 4u);
        check_true(atomic_load(&g_ctx.error_reason) == NULL);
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
