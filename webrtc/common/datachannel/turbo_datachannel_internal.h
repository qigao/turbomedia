/**
 * turbo_datachannel_internal.h - Internal definitions shared across modules
 *
 * NOT A PUBLIC API - for internal use only
 */

#ifndef TURBO_DATACHANNEL_INTERNAL_H
#define TURBO_DATACHANNEL_INTERNAL_H

#include "turbo_datachannel.h"
#include "turbo_datachannel_errors.h"
#include <cnet/cnet.h>
#include <core/platform.h>
#include <core/tstr.h>
#include <threads/threads.h>
#include <cstl/hash_map.h>
#include <crypto/dtls_stream.h>
#include <usrsctp.h>
#include <stdlib.h>
/* CRoaring's optimized inline containers trigger MSVC C4702 inside the
 * dependency header. Keep project translation units at /W4 /WX and scope the
 * suppression strictly to the third-party include body. */
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4702)
#endif
#include <roaring/roaring.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Constants
 * ============================================================================ */

#define MAX_LABEL_LEN 256
#define MAX_PROTOCOL_LEN 256
#define SCTP_MTU_DEFAULT 1188
#define DTLS_MTU_DEFAULT 1280
#define DTLS_RECORD_OVERHEAD (CRYPTO_DTLS_MTU - CRYPTO_DTLS_MAX_APPLICATION_BYTES)
#define MAX_CHANNELS 65536u
#define SCTP_ASSOCIATION_PORT 5000
#define SCTP_MAX_STREAMS 65535u
#define DCEP_MAX_PACKET_SIZE 512
/* Match the private Salts legacy-DATA gate: complete user records are bounded
 * to 24 KiB. Slots bound simultaneous usrsctp partial-delivery records; this
 * does not claim RFC 8260 I-DATA interleaving support. */
#define SCTP_REASSEMBLY_MESSAGE_MAX (24u * 1024u)
#define SCTP_REASSEMBLY_SLOTS 8u

/* SCTP PPIDs */
#define SCTP_PPID_DCEP 50
#define SCTP_PPID_STRING 51
#define SCTP_PPID_BINARY 53
#define SCTP_PPID_STRING_EMPTY 56
#define SCTP_PPID_BINARY_EMPTY 57

/* DCEP message types */
#define DCEP_DATA_CHANNEL_OPEN 0x03
#define DCEP_DATA_CHANNEL_ACK  0x02

/* DCEP channel types */
#define DCEP_CHANNEL_RELIABLE_ORDERED   0x00
#define DCEP_CHANNEL_RELIABLE_UNORDERED 0x80
#define DCEP_CHANNEL_REXMIT             0x01
#define DCEP_CHANNEL_TIMED              0x02

/* ============================================================================
 * Internal Structures
 * ============================================================================ */

typedef struct dc_dtls_flow_s dc_dtls_flow_t;
typedef struct dc_dtls_packet_s dc_dtls_packet_t;

/* Only the DataChannel owner advances DTLS. The transport completes a
 * retained flow token and can release it after the Peer has been destroyed. */
typedef struct {
    dc_dtls_flow_t *flow;
    dc_dtls_packet_t *input_head, *input_tail, *output_head, *output_tail;
    size_t input_count, output_count;
    uint8_t *tcp_record;
    size_t tcp_used;
    int pumping;
    int started;
    int handshake_done;
    native_timer_t *retransmit_timer;  /* DTLS retransmission timer (NULL if no loop) */
} dtls_session_t;

/* One usrsctp callback record under bounded partial delivery. The buffer is
 * owned by the Peer until EOR, abort/reset, or session cleanup. */
typedef struct {
    uint8_t *data;
    size_t length;
    uint16_t stream_id;
    uint16_t stream_sequence;
    uint32_t ppid;
    sctp_assoc_t association_id;
    uint8_t unordered;
    uint8_t discarding;
    uint8_t used;
} sctp_reassembly_slot_t;

enum { SCTP_CALLBACK_CAPACITY = 64 };

/* SCTP session state */
typedef struct {
    struct socket *socket;
    void *address; /* Unique AF_CONN identity; publication under operation_mutex. */
    int reassembly_blocked;
    /* One bounded native-callback handoff; operation_mutex protects publication. */
    struct sctp_callback_record_s *callback_head;
    struct sctp_callback_record_s *callback_tail;
    size_t callback_count;
    int callback_delivery_failed; /* Sticky until socket retirement. */
    sctp_reassembly_slot_t reassembly[SCTP_REASSEMBLY_SLOTS];
} sctp_session_t;

/* Data channel context - internal */
struct turbo_dc_peer_s;

typedef void (*dc_transport_task_fn)(void *arg1, void *arg2);

#ifdef TURBO_MEDIA_TEST_C11_SCTP_BRIDGE
typedef void (*dc_test_dtls_application_data_fn)(
    turbo_dc_peer_t *peer, const uint8_t *data, size_t len, void *user_data);
typedef void (*dc_test_c11_sctp_destroy_fn)(
    turbo_dc_peer_t *peer, void *user_data);
#endif

struct turbo_dc_context_s {
    crypto_tls_credential_object *dtls_identity;
    int is_server;
    int initialized;
    int disable_sctp;
    turbo_dc_transport_t transport;   /* Transport type */
    uint16_t sctp_mtu;                /* SCTP path MTU */
    uint16_t dtls_mtu;                /* DTLS MTU */
    turbo_dc_error_t last_error;      /* Only for errors before peer exists */
    tstr local_fingerprint;         /* SHA-256 hex fingerprint */
    tstr local_fingerprint_hash;    /* "sha-256" */
    sync_thread_t transport_thread;  /* Dedicated CNet owner thread */
    int transport_thread_started;
    sync_mutex_t transport_mutex;
    sync_cond_t transport_cond;
    int transport_sync_initialized;
    int transport_stop_requested;
    int transport_command_pending;
    int transport_command_done;
    dc_transport_task_fn transport_command;
    void *transport_command_arg1;
    void *transport_command_arg2;
    sync_mutex_t peer_mutex;
    sync_cond_t peers_drained;
    int peer_mutex_initialized;
    int destroying;
    struct turbo_dc_peer_s *peers_head;
};

/* Forward declaration */
struct salts_ice_agent_s;

/* Transport operations vtable */
typedef struct {
    void (*send)(struct turbo_dc_peer_s *peer, const void *data, size_t len);
    void (*close)(struct turbo_dc_peer_s *peer);
    void (*destroy)(struct turbo_dc_peer_s *peer);
} dc_transport_ops_t;

/* Peer connection - internal */
struct turbo_dc_peer_s {
    turbo_dc_context_t *ctx;
    struct turbo_dc_peer_s *next_in_context;
    void *user_data;
    int is_dtls_server;

    /* External callbacks and destruction are serialized by this protocol. */
    sync_mutex_t operation_mutex;
    sync_cond_t operation_cond;
    int operation_sync_initialized;
    int destroying;
    uint32_t active_operations;
    int deferred_destroy;  /* operation_mutex; owner reaps after callback unwind. */
    int dtls_retransmit_pending;  /* operation_mutex; bounded timer-to-owner handoff. */

    /* Transport (unified via ops) */
    cnet_client stream_client;
    cnet_listener listener;
    cnet_connection stream_connection;
    cnet_datagram datagram;
    cnet_datagram_peer remote_datagram_peer;
    int stream_client_initialized;
    int listener_initialized;
    int datagram_initialized;
    const dc_transport_ops_t *transport_ops;

    /* Externally owned datagram transport, typically an ICE agent. */
    void *external_transport;
    turbo_dc_transport_send_cb external_transport_send;
    turbo_dc_transport_send_async_cb external_transport_send_async;

    /* DTLS */
    dtls_session_t dtls;
#ifdef TURBO_MEDIA_TEST_C11_SCTP_BRIDGE
    /* Private test target only: redirect authenticated DTLS application data
     * to the C11 Association without changing the production usrsctp path. */
    dc_test_dtls_application_data_fn test_dtls_application_handler;
    void *test_dtls_application_user_data;
    /* Private lifecycle probe. A future adapter must stop/drain/destroy its
     * Association on this owner, after Peer admission/leases drain and before
     * DTLS/provider storage is released. This hook is absent from production. */
    dc_test_c11_sctp_destroy_fn test_c11_sctp_destroy;
    void *test_c11_sctp_destroy_user_data;
#endif

    /* SCTP */
    sctp_session_t sctp;

    /* Data channels */
    hash_map_t channels;  /* uint16_t stream id -> turbo_dc_channel_t * */
    int channels_initialized;
    roaring_bitmap_t *channel_ids;  /* Bitmap for ID allocation */

    /* Error state (per-peer to avoid race conditions) */
    turbo_dc_error_t last_error;

    /* State */
    turbo_dc_state_t state;

    /* Raw RTP/RTCP transport data callback used by media engines. */
    void (*on_transport_data)(void *user_data, const uint8_t *data, size_t len);
    void *transport_data_user_data;
    uint32_t transport_data_callbacks;
    int transport_data_paused;

    /* Callbacks */
    turbo_dc_state_cb on_state;
    turbo_dc_channel_cb on_channel;
    turbo_dc_error_cb on_error;

    /* Remote endpoint */
    tstr remote_host;
    uint16_t remote_port;
    int has_remote_datagram_peer;

    /* Security: expected SHA-256 certificate fingerprint from SDP. */
    uint8_t remote_sha256[TURBO_DC_SHA256_BYTES];
    int have_remote_sha256;

};

/* Data channel - internal */
struct turbo_dc_channel_s {
    turbo_dc_peer_t *peer;
    void *user_data;

    uint16_t id;
    tstr label;
    tstr protocol;

    turbo_dc_channel_config_t config;

    int is_open;
    int dcep_sent;
    size_t buffered_amount;

    /* operation_mutex; closing unpublishes, final callback returns storage. */
    uint32_t callback_refs;
    int closing;

    /* Callbacks */
    turbo_dc_open_cb on_open;
    turbo_dc_message_cb on_message;
    turbo_dc_close_cb on_close;
};

/* ============================================================================
 * Error Handling (internal)
 * ============================================================================ */

void dc_set_peer_error(turbo_dc_peer_t *peer, turbo_dc_error_code_t code, const char *detail);
void dc_notify_state(turbo_dc_peer_t *peer, turbo_dc_state_t new_state);
void dc_fail_peer(turbo_dc_peer_t *peer, turbo_dc_error_code_t code, const char *detail);
int dc_peer_acquire(turbo_dc_peer_t *peer);
void dc_peer_release(turbo_dc_peer_t *peer);
void dc_channel_handle_stream_reset(turbo_dc_peer_t *peer, uint16_t stream_id,
                                    int reset_outgoing);
void dc_channel_handle_all_streams_reset(turbo_dc_peer_t *peer,
                                         int reset_outgoing);
void dc_channel_clear_all_buffered_amount(turbo_dc_peer_t *peer);

/* Legacy - for context-level errors during creation (before peer exists) */
void dc_set_context_error(turbo_dc_context_t *ctx, turbo_dc_error_code_t code, const char *detail);

/* ============================================================================
 * DTLS Session API (internal)
 * ============================================================================ */

int dtls_session_init(turbo_dc_peer_t *peer);
int dtls_session_init_timer(turbo_dc_peer_t *peer);

void dtls_session_cleanup(turbo_dc_peer_t *peer);
void dtls_session_stop(turbo_dc_peer_t *peer);
void dtls_reset_client_hello(turbo_dc_peer_t *peer);
void dtls_poll_retransmit(turbo_dc_peer_t *peer);
void dtls_send_output(turbo_dc_peer_t *peer);
int dtls_write_application_data(turbo_dc_peer_t *, const void *, size_t);
crypto_dtls_stream *dtls_session_stream(const turbo_dc_peer_t *);
void dtls_handle_tcp(turbo_dc_peer_t *, const void *, size_t);
int dc_submit_dtls(turbo_dc_peer_t *, const void *, size_t,
                   turbo_dc_transport_send_done_cb, void *);
void dtls_transport_done(void *, int);
void dc_secure_clear(void *, size_t);
void dtls_process_handshake(turbo_dc_peer_t *peer);
void dtls_handle_incoming(turbo_dc_peer_t *peer, const void *data, size_t len);

/* ============================================================================
 * SCTP Session API (internal)
 * ============================================================================ */

int sctp_global_init(void);
void sctp_global_cleanup(void);
void sctp_global_handle_timers(void);
void sctp_owner_drain_callbacks(turbo_dc_peer_t *peer);

int sctp_session_init(turbo_dc_peer_t *peer);
void sctp_session_close(turbo_dc_peer_t *peer);
void sctp_session_cleanup(turbo_dc_peer_t *peer);
int sctp_start_association(turbo_dc_peer_t *peer);
/* Owner calls these after releasing operation_mutex. */
void sctp_session_input(turbo_dc_peer_t *peer, const void *data, size_t length);
ssize_t sctp_send_message(turbo_dc_peer_t *peer, const void *data, size_t length,
                          struct sctp_sendv_spa *spa);
int sctp_reset_channel_stream(turbo_dc_peer_t *peer, uint16_t stream_id);
int sctp_session_is_sender_dry(turbo_dc_peer_t *peer);

/* SCTP callbacks (called by usrsctp) */
int sctp_outbound_packet_cb(void *addr, void *data, size_t length, uint8_t tos, uint8_t set_df);
int sctp_inbound_packet_cb(struct socket *sock, union sctp_sockstore addr,
                            void *data, size_t datalen,
                            struct sctp_rcvinfo rcv, int flags, void *ulp_info);

/* ============================================================================
 * DCEP Protocol API (internal)
 * ============================================================================ */

int dcep_send_open(turbo_dc_channel_t *channel);
int dcep_send_ack(turbo_dc_peer_t *peer, uint16_t stream_id);
void dcep_handle_message(turbo_dc_peer_t *peer, uint16_t stream_id,
                         const uint8_t *data, size_t len);
int dcep_text_valid(const uint8_t *text, size_t length);

/* ============================================================================
 * Transport Helper (internal)
 * ============================================================================ */

/* Serialize DTLS/SCTP state operations on the DataChannel owner thread. */
int dc_peer_post_owner_sync(turbo_dc_peer_t *peer,
                            dc_transport_task_fn task,
                            void *arg1, void *arg2);
#ifdef TURBO_MEDIA_TEST_C11_SCTP_BRIDGE
int dc_peer_set_test_dtls_application_handler(
    turbo_dc_peer_t *peer,
    dc_test_dtls_application_data_fn handler,
    void *user_data);
int dtls_test_write_application_data(turbo_dc_peer_t *peer,
                                     const void *data, size_t len);
#endif
int turbo_dc_peer_set_external_transport(turbo_dc_peer_t *peer,
                                         void *transport,
                                         turbo_dc_transport_send_cb send_cb);
void dc_send_transport_data(turbo_dc_peer_t *peer, const void *data, size_t len);

/* ============================================================================
 * Utility Helpers
 * ============================================================================ */

static inline void put_be16(uint8_t *buf, uint16_t val) {
    buf[0] = (uint8_t)(val >> 8);
    buf[1] = (uint8_t)(val & 0xFF);
}

static inline uint16_t get_be16(const uint8_t *buf) {
    return (uint16_t)((buf[0] << 8) | buf[1]);
}

static inline void put_be32(uint8_t *buf, uint32_t val) {
    buf[0] = (uint8_t)(val >> 24);
    buf[1] = (uint8_t)(val >> 16);
    buf[2] = (uint8_t)(val >> 8);
    buf[3] = (uint8_t)val;
}

static inline uint32_t get_be32(const uint8_t *buf) {
    return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
           ((uint32_t)buf[2] << 8) | (uint32_t)buf[3];
}

/* ============================================================================
 * Channel ID Allocation (roaring bitmap)
 * ============================================================================ */

static inline int peer_alloc_channel_id(turbo_dc_peer_t *peer, uint16_t *out_id) {
    uint32_t start_id = (peer && peer->is_dtls_server) ? 1u : 0u;

    /* WebRTC DataChannel reserves even stream IDs for the DTLS client and odd
     * stream IDs for the DTLS server. */
    for (uint32_t id = start_id; id < MAX_CHANNELS; id += 2) {
        if (!roaring_bitmap_contains(peer->channel_ids, id)) {
            roaring_bitmap_add(peer->channel_ids, id);
            *out_id = (uint16_t)id;
            return 0;
        }
    }
    return -1;  /* No free IDs */
}

static inline turbo_dc_channel_t *peer_get_channel(turbo_dc_peer_t *peer,
                                                    uint16_t id) {
    turbo_dc_channel_t **channel;

    if (!peer) return NULL;
    channel = (turbo_dc_channel_t **)hash_map_get(&peer->channels, &id);
    return channel ? *channel : NULL;
}

static inline int peer_set_channel(turbo_dc_peer_t *peer,
                                   uint16_t id,
                                   turbo_dc_channel_t *channel) {
    if (!peer || !channel) return -1;
    return hash_map_put(&peer->channels, &id, &channel) == STL_OK ? 0 : -1;
}

static inline void peer_remove_channel(turbo_dc_peer_t *peer, uint16_t id) {
    if (peer) {
        hash_map_remove(&peer->channels, &id, NULL);
    }
}

static inline void peer_free_channel_id(turbo_dc_peer_t *peer, uint16_t id) {
    roaring_bitmap_remove(peer->channel_ids, id);
}

static inline void peer_mark_channel_id(turbo_dc_peer_t *peer, uint16_t id) {
    roaring_bitmap_add(peer->channel_ids, id);
}

/* The caller holds a Peer operation lease across admission and release.
 * Every channel-map/ID access that can race with receive uses this mutex. */
static inline turbo_dc_channel_t *dc_channel_admit(turbo_dc_peer_t *peer,
                                                   uint16_t id) {
    turbo_dc_channel_t *channel;
    if (!peer || !peer->operation_sync_initialized) return NULL;
    sync_mutex_lock(&peer->operation_mutex);
    channel = !peer->destroying && peer->channels_initialized
                  ? peer_get_channel(peer, id) : NULL;
    if (channel && !channel->closing && channel->callback_refs < UINT32_MAX - 1u)
        ++channel->callback_refs;
    else
        channel = NULL;
    sync_mutex_unlock(&peer->operation_mutex);
    return channel;
}

static inline void dc_channel_release(turbo_dc_channel_t *channel) {
    turbo_dc_peer_t *peer;
    int reclaim = 0;
    if (!channel || !channel->peer) return;
    peer = channel->peer;
    sync_mutex_lock(&peer->operation_mutex);
    if (channel->callback_refs > 0) --channel->callback_refs;
    if (channel->closing && channel->callback_refs == 0) {
        peer_free_channel_id(peer, channel->id);
        reclaim = 1;
    }
    sync_mutex_unlock(&peer->operation_mutex);
    if (reclaim) {
        tstr_free(channel->label);
        tstr_free(channel->protocol);
        free(channel);
    }
}

#ifdef __cplusplus
}
#endif

#endif /* TURBO_DATACHANNEL_INTERNAL_H */
