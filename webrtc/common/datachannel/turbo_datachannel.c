/**
 * turbo_datachannel.c - WebRTC Data Channel API implementation
 *
 * This file contains the public API and coordination logic.
 * Protocol implementations are split into separate files:
 * - dcep_protocol.c - DCEP message handling
 * - dtls_session.c - DTLS wrapper
 * - sctp_session.c - SCTP wrapper
 */

#include "turbo_datachannel_internal.h"
#include "turbo_cnet_send_internal.h"
#include <core/error.h>
#include <memory/buffer.h>
#include <stdlib.h>
#include <string.h>
#include <core/tstr.h>
#include "core/tlog.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#endif
#include "ice/salts_ice.h"
#include "turbo_srtp_defs.h"

#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
ssize_t turbo_media_test_channel_sendv(
    struct socket *socket, const void *data, size_t length,
    struct sockaddr *address, int address_count, void *info,
    socklen_t info_length, unsigned int info_type, int flags);
#endif

/* DTLS identity owned by Salts Crypto. */
#include "dc_certificate.h"

/* SRTP profile key length helper */
size_t srtp_profile_key_len(uint16_t profile) {
    switch (profile) {
        case SRTP_PROFILE_AES128_CM_SHA1_80:
        case SRTP_PROFILE_AES128_CM_SHA1_32:
        case SRTP_PROFILE_AEAD_AES_128_GCM:
            return 16;
        case SRTP_PROFILE_AEAD_AES_256_GCM:
            return 32;
        default:
            return 16;
    }
}

/* SRTP profile salt length helper */
size_t srtp_profile_salt_len(uint16_t profile) {
    switch (profile) {
        case SRTP_PROFILE_AES128_CM_SHA1_80:
        case SRTP_PROFILE_AES128_CM_SHA1_32:
            return 14;
        case SRTP_PROFILE_AEAD_AES_128_GCM:
        case SRTP_PROFILE_AEAD_AES_256_GCM:
            return 12;
        default:
            return 14;
    }
}

/* Derive SRTP keys from DTLS handshake */
int srtp_derive_keys_from_dtls(void *stream,
                               srtp_keying_material_t *keys,
                               uint16_t profile) {
    if (!stream || !keys) return -1;
    uint16_t selected;
    if (crypto_dtls_stream_srtp_profile(stream, &selected) != 0 || profile != selected)
        return -1;

    size_t key_len = srtp_profile_key_len(profile);
    size_t salt_len = srtp_profile_salt_len(profile);
    size_t total_len = 2 * (key_len + salt_len);

    /* Buffer for keying material:
     * client_key || server_key || client_salt || server_salt
     */
    uint8_t keying_material[128];
    if (total_len > sizeof(keying_material)) return -1;

    const crypto_dtls_export_request request = {
        .label = DTLS_SRTP_PROFILE_LABEL,
        .label_size = sizeof(DTLS_SRTP_PROFILE_LABEL) - 1u
    };
    if (crypto_dtls_stream_export(stream, &request, keying_material, total_len) != 0)
        return -1;

    /* Parse keying material */
    uint8_t *p = keying_material;
    memcpy(keys->client_key, p, key_len);
    p += key_len;
    memcpy(keys->server_key, p, key_len);
    p += key_len;
    memcpy(keys->client_salt, p, salt_len);
    p += salt_len;
    memcpy(keys->server_salt, p, salt_len);

    keys->key_len = key_len;
    keys->salt_len = salt_len;

    /* Clear sensitive data from stack */
    dc_secure_clear(keying_material, sizeof(keying_material));

    return 0;
}

/* ============================================================================
 * Internal Helpers
 * ============================================================================ */
 
/* ============================================================================
 * Transport Helpers
 * ============================================================================ */

enum {
    DC_CNET_CONNECTION_CAPACITY = 1,
    DC_CNET_QUEUE_CAPACITY = 64,
    DC_CNET_MAX_SEND_BYTES = 64 * 1024,
    DC_CNET_RECEIVE_BYTES = 64 * 1024,
    DC_CNET_POLL_INTERVAL_MS = 1,
    DC_CNET_STOP_TIMEOUT_MS = 5000,
    DC_CNET_LISTENER_BACKLOG = 128,
    DC_CNET_DATAGRAM_SEND_CAPACITY = 64,
    DC_CNET_DATAGRAM_REQUEST_CAPACITY = 128,
    DC_CNET_DATAGRAM_COMPLETION_CAPACITY = 64
};

#define DC_CNET_POLL_INTERVAL_NS \
    ((uint64_t)DC_CNET_POLL_INTERVAL_MS * UINT64_C(1000000))

static SALTS_THREAD_LOCAL turbo_dc_context_t *g_dc_transport_owner = NULL;
/* Allows a transport-data callback to deregister itself without waiting for
 * its own in-flight callback count to reach zero. */
static SALTS_THREAD_LOCAL turbo_dc_peer_t *g_dc_transport_data_callback_peer = NULL;

static int dc_is_ipv6_host(const char *host) {
    return host && strchr(host, ':') != NULL;
}

static int dc_is_on_transport_thread(const turbo_dc_context_t *ctx) {
    return ctx && g_dc_transport_owner == ctx;
}

int dc_peer_acquire(turbo_dc_peer_t *peer) {
    if (!peer || !peer->operation_sync_initialized) {
        return -1;
    }

    sync_mutex_lock(&peer->operation_mutex);
    if (peer->destroying) {
        sync_mutex_unlock(&peer->operation_mutex);
        return -1;
    }
    peer->active_operations++;
    sync_mutex_unlock(&peer->operation_mutex);
    return 0;
}

void dc_peer_release(turbo_dc_peer_t *peer) {
    if (!peer || !peer->operation_sync_initialized) {
        return;
    }

    sync_mutex_lock(&peer->operation_mutex);
    if (peer->active_operations > 0) {
        peer->active_operations--;
    }
    if (peer->destroying && peer->active_operations == 0 &&
        peer->transport_data_callbacks == 0) {
        sync_cond_broadcast(&peer->operation_cond);
    }
    sync_mutex_unlock(&peer->operation_mutex);
}

static void dc_peer_finish_destroy(turbo_dc_peer_t *peer);
static void dc_reap_deferred_peers(turbo_dc_context_t *ctx);

static int dc_peer_begin_destroy(turbo_dc_peer_t *peer) {
    if (!peer || !peer->operation_sync_initialized) {
        return -1;
    }

    sync_mutex_lock(&peer->operation_mutex);
    if (peer->destroying) {
        sync_mutex_unlock(&peer->operation_mutex);
        return -1;
    }
    peer->destroying = 1;
    if (dc_is_on_transport_thread(peer->ctx)) {
        /* The caller may hold a lease while waiting for this callback/task.
         * Close admission now, but leave storage intact until owner unwind. */
        peer->deferred_destroy = 1;
        sync_mutex_unlock(&peer->operation_mutex);
        return 1;
    }
    while (peer->active_operations != 0 ||
           peer->transport_data_callbacks != 0) {
        sync_cond_wait(&peer->operation_cond, &peer->operation_mutex);
    }
    sync_mutex_unlock(&peer->operation_mutex);
    return 0;
}

static void dc_peer_unlink_from_context(turbo_dc_peer_t *peer) {
    turbo_dc_peer_t **cursor;
    turbo_dc_context_t *ctx;

    if (!peer || !peer->ctx || !peer->ctx->peer_mutex_initialized) {
        return;
    }

    ctx = peer->ctx;
    sync_mutex_lock(&ctx->peer_mutex);
    cursor = &ctx->peers_head;
    while (*cursor) {
        if (*cursor == peer) {
            *cursor = peer->next_in_context;
            peer->next_in_context = NULL;
            sync_cond_broadcast(&ctx->peers_drained);
            break;
        }
        cursor = &(*cursor)->next_in_context;
    }
    sync_mutex_unlock(&ctx->peer_mutex);
}

static int dc_peer_callbacks_allowed(turbo_dc_peer_t *peer) {
    int allowed;
    sync_mutex_lock(&peer->operation_mutex);
    allowed = !peer->deferred_destroy;
    sync_mutex_unlock(&peer->operation_mutex);
    return allowed;
}

static int dc_state_transition_allowed(turbo_dc_state_t old_state,
                                       turbo_dc_state_t new_state) {
    if (old_state == new_state || old_state == TURBO_DC_STATE_CLOSED) {
        return 0;
    }
    if (old_state == TURBO_DC_STATE_DISCONNECTING) {
        return new_state == TURBO_DC_STATE_CLOSED;
    }
    if (old_state == TURBO_DC_STATE_FAILED) {
        return new_state == TURBO_DC_STATE_DISCONNECTING ||
               new_state == TURBO_DC_STATE_CLOSED;
    }
    return 1;
}

void dc_notify_state(turbo_dc_peer_t *peer, turbo_dc_state_t new_state) {
    turbo_dc_state_t old_state;

    if (!peer) return;
    old_state = peer->state;
    if (!dc_state_transition_allowed(old_state, new_state)) return;

    peer->state = new_state;
    if (peer->on_state && dc_peer_callbacks_allowed(peer)) {
        peer->on_state(peer, old_state, new_state, peer->user_data);
    }
}

void dc_fail_peer(turbo_dc_peer_t *peer, turbo_dc_error_code_t code,
                  const char *detail) {
    const char *message;
    turbo_dc_state_t old_state;

    if (!peer) return;

    dc_set_peer_error(peer, code, detail);
    message = detail ? detail : turbo_dc_error_string(code);
    old_state = peer->state;
    if (old_state == TURBO_DC_STATE_FAILED ||
        old_state == TURBO_DC_STATE_DISCONNECTING ||
        old_state == TURBO_DC_STATE_CLOSED) {
        return;
    }

    peer->state = TURBO_DC_STATE_FAILED;
    if (peer->on_error && dc_peer_callbacks_allowed(peer)) {
        peer->on_error(peer, code, message, peer->user_data);
    }
    /* on_error is reentrant: Close may have replaced FAILED with the terminal
     * DISCONNECTING/CLOSED sequence, and Destroy may have revoked callbacks.
     * Never publish a stale FAILED event after either action. */
    if (peer->state == TURBO_DC_STATE_FAILED &&
        peer->on_state && dc_peer_callbacks_allowed(peer)) {
        peer->on_state(peer, old_state, TURBO_DC_STATE_FAILED,
                       peer->user_data);
    }
}

static void dc_notify_closed(turbo_dc_peer_t *peer) {
    if (!peer || peer->state == TURBO_DC_STATE_CLOSED) return;
    dc_notify_state(peer, TURBO_DC_STATE_CLOSED);
}

static int dc_post_sync(turbo_dc_context_t *ctx, dc_transport_task_fn fn,
                        void *arg1, void *arg2) {
    if (!ctx || !fn) {
        return SALTS_EINVAL;
    }
    if (dc_is_on_transport_thread(ctx)) {
        fn(arg1, arg2);
        return SALTS_OK;
    }

    sync_mutex_lock(&ctx->transport_mutex);
    while (ctx->transport_command_pending && !ctx->transport_stop_requested) {
        sync_cond_wait(&ctx->transport_cond, &ctx->transport_mutex);
    }
    if (ctx->transport_stop_requested) {
        sync_mutex_unlock(&ctx->transport_mutex);
        return SALTS_ESHUTDOWN;
    }
    ctx->transport_command = fn;
    ctx->transport_command_arg1 = arg1;
    ctx->transport_command_arg2 = arg2;
    ctx->transport_command_done = 0;
    ctx->transport_command_pending = 1;
    sync_cond_broadcast(&ctx->transport_cond);
    while (!ctx->transport_command_done && !ctx->transport_stop_requested) {
        sync_cond_wait(&ctx->transport_cond, &ctx->transport_mutex);
    }
    ctx->transport_command_pending = 0;
    sync_cond_broadcast(&ctx->transport_cond);
    sync_mutex_unlock(&ctx->transport_mutex);
    return ctx->transport_stop_requested ? SALTS_ESHUTDOWN : SALTS_OK;
}

int dc_peer_post_owner_sync(turbo_dc_peer_t *peer,
                            dc_transport_task_fn task,
                            void *arg1, void *arg2) {
    if (!peer || !peer->ctx) return SALTS_EINVAL;
    return dc_post_sync(peer->ctx, task, arg1, arg2);
}

int turbo_dc_peer_is_on_owner(const turbo_dc_peer_t *peer) {
    return peer && peer->ctx && g_dc_transport_owner == peer->ctx;
}

typedef struct {
    turbo_dc_owner_operation_fn operation;
    void *context;
    int result;
} dc_owner_operation_t;

static void dc_owner_operation_task(void *arg1, void *arg2) {
    dc_owner_operation_t *command = arg1;
    (void)arg2;
    command->result = command->operation(command->context);
}

int turbo_dc_peer_run_on_owner(turbo_dc_peer_t *peer,
    turbo_dc_owner_operation_fn operation, void *context) {
    if (!operation || !peer || dc_peer_acquire(peer) != 0) return -1;
    dc_owner_operation_t command = {
        .operation = operation, .context = context, .result = -1
    };
    int status = dc_peer_post_owner_sync(peer, dc_owner_operation_task,
                                         &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.result : -1;
}

#ifdef TURBO_MEDIA_TEST_C11_SCTP_BRIDGE
typedef struct dc_test_dtls_handler_command_s {
    turbo_dc_peer_t *peer;
    dc_test_dtls_application_data_fn handler;
    void *user_data;
} dc_test_dtls_handler_command_t;

static void dc_peer_set_test_dtls_handler_owner_task(void *arg1, void *arg2) {
    dc_test_dtls_handler_command_t *command =
        (dc_test_dtls_handler_command_t *)arg1;
    (void)arg2;
    if (!command || !command->peer) return;
    command->peer->test_dtls_application_handler = command->handler;
    command->peer->test_dtls_application_user_data = command->user_data;
}

int dc_peer_set_test_dtls_application_handler(
    turbo_dc_peer_t *peer,
    dc_test_dtls_application_data_fn handler,
    void *user_data) {
    dc_test_dtls_handler_command_t command;
    int status;
    if (!peer || dc_peer_acquire(peer) != 0) return -1;
    command.peer = peer;
    command.handler = handler;
    command.user_data = user_data;
    status = dc_peer_post_owner_sync(peer,
                                     dc_peer_set_test_dtls_handler_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? 0 : -1;
}
#endif

static int dc_resolve_datagram_peer(const char *host, uint16_t port,
                                    cnet_datagram_peer *out_peer) {
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    char port_buf[16];
    int rc;

    if (!host || !host[0] || port == 0 || !out_peer) return SALTS_EINVAL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    snprintf(port_buf, sizeof(port_buf), "%u", (unsigned)port);
    rc = getaddrinfo(host, port_buf, &hints, &result);
    if (rc != 0 || !result) {
        if (result) freeaddrinfo(result);
        return SALTS_ENOENT;
    }

    memset(out_peer, 0, sizeof(*out_peer));
    if (result->ai_family == AF_INET) {
        const struct sockaddr_in *address = (const struct sockaddr_in *)result->ai_addr;
        out_peer->family = CNET_DATAGRAM_ADDRESS_IPV4;
        out_peer->port = ntohs(address->sin_port);
        memcpy(out_peer->address, &address->sin_addr, sizeof(address->sin_addr));
    } else if (result->ai_family == AF_INET6) {
        const struct sockaddr_in6 *address = (const struct sockaddr_in6 *)result->ai_addr;
        out_peer->family = CNET_DATAGRAM_ADDRESS_IPV6;
        out_peer->port = ntohs(address->sin6_port);
        out_peer->scope_id = address->sin6_scope_id;
        memcpy(out_peer->address, &address->sin6_addr, sizeof(address->sin6_addr));
    } else {
        freeaddrinfo(result);
        return SALTS_ENOTSUP;
    }
    freeaddrinfo(result);
    return SALTS_OK;
}

static int dc_is_dtls_record(const uint8_t *data, size_t len) {
    uint8_t first_byte;

    if (!data || len == 0) {
        return 0;
    }

    first_byte = data[0];
    return first_byte >= 20 && first_byte <= 63;
}

static int dc_is_rtp_or_rtcp_packet(const uint8_t *data, size_t len) {
    uint8_t first_byte;

    if (!data || len < 2) {
        return 0;
    }

    first_byte = data[0];
    return first_byte >= 128 && first_byte <= 191;
}

static void dc_handle_incoming_packet(turbo_dc_peer_t *peer, const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;

    if (!peer || !bytes || len == 0) {
        return;
    }

    if (dc_is_dtls_record(bytes, len)) {
        dtls_handle_incoming(peer, bytes, len);
        return;
    }

    if (dc_is_rtp_or_rtcp_packet(bytes, len)) {
        turbo_dc_transport_data_cb callback = NULL;
        void *user_data = NULL;

        sync_mutex_lock(&peer->operation_mutex);
        if (!peer->destroying && !peer->transport_data_paused &&
            peer->on_transport_data) {
            callback = peer->on_transport_data;
            user_data = peer->transport_data_user_data;
            peer->transport_data_callbacks++;
        }
        sync_mutex_unlock(&peer->operation_mutex);

        if (callback) {
            turbo_dc_peer_t *previous_callback_peer =
                g_dc_transport_data_callback_peer;
            g_dc_transport_data_callback_peer = peer;
            callback(user_data, bytes, len);
            g_dc_transport_data_callback_peer = previous_callback_peer;
            sync_mutex_lock(&peer->operation_mutex);
            if (peer->transport_data_callbacks > 0) {
                peer->transport_data_callbacks--;
            }
            if (peer->transport_data_callbacks == 0) {
                sync_cond_broadcast(&peer->operation_cond);
            }
            sync_mutex_unlock(&peer->operation_mutex);
        }
    }
}

static void dc_stream_state_cb(void *user, cnet_connection connection,
                               cnet_connection_state state,
                               const cnet_error *error) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)user;
    (void)connection;
    if (!peer) return;
    if (state == CNET_CONNECTION_CONNECTED) {
        if (dtls_session_init_timer(peer) != 0 ||
            cnet_receive(&peer->stream_client, peer->stream_connection, 1u) != SALTS_OK) {
            dc_fail_peer(peer, TURBO_DC_ERROR_CREATE_TRANSPORT,
                         "failed to initialize CNet stream receive");
            return;
        }
        dc_notify_state(peer, TURBO_DC_STATE_CONNECTING);
        if (!peer->ctx->is_server) dtls_process_handshake(peer);
    } else if (state == CNET_CONNECTION_FAILED) {
        dc_fail_peer(peer, TURBO_DC_ERROR_CONNECT_FAILED,
                     error && error->stage ? error->stage : "CNet stream failed");
    } else if (state == CNET_CONNECTION_CLOSED) {
        dc_notify_closed(peer);
    }
}

static void dc_stream_receive_cb(void *user, cnet_connection connection,
                                 const cnet_receive_view *view) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)user;
    if (!peer || !view) return;
    if (peer->dtls.tcp_used || dc_is_dtls_record(view->data, view->size))
        dtls_handle_tcp(peer, view->data, view->size);
    else dc_handle_incoming_packet(peer, view->data, view->size);
    (void)cnet_receive(&peer->stream_client, connection, 1u);
}

static void dc_datagram_receive_cb(void *user, cnet_datagram *datagram,
                                   const cnet_datagram_peer *remote,
                                   const cnet_receive_view *view) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)user;
    if (!peer || !remote || !view) return;
    if (peer->is_dtls_server && !dtls_session_stream(peer)) {
        peer->remote_datagram_peer = *remote;
        peer->has_remote_datagram_peer = 1;
    }
    const cnet_datagram_peer *selected = &peer->remote_datagram_peer;
    if (remote->family == selected->family && remote->port == selected->port &&
        remote->scope_id == selected->scope_id &&
        memcmp(remote->address, selected->address, sizeof(remote->address)) == 0)
        dc_handle_incoming_packet(peer, view->data, view->size);
    (void)cnet_datagram_receive(datagram, 1u);
}

static void dc_datagram_dtls_done(void *user, cnet_datagram *datagram,
    const cnet_datagram_peer *remote, size_t size, int status, uint64_t tag) {
    (void)user;
    (void)datagram;
    (void)remote;
    (void)size;
    if (tag) dtls_transport_done((void *)(uintptr_t)tag, status);
}

static void dc_stream_dtls_done(void *user, const cnet_send_result *result) {
    dtls_transport_done(user, result->status);
}

int dc_submit_dtls(turbo_dc_peer_t *peer, const void *data, size_t len,
                   turbo_dc_transport_send_done_cb done, void *operation) {
    if (peer->external_transport && peer->external_transport_send) {
        if (peer->external_transport_send_async)
            return peer->external_transport_send_async(peer->external_transport, data, len,
                                                        done, operation);
        peer->external_transport_send(peer->external_transport, data, len);
        done(operation, 0);
        return 0;
    }
    if (peer->datagram_initialized && peer->has_remote_datagram_peer)
        return cnet_datagram_send(&peer->datagram, &peer->remote_datagram_peer,
                                   data, len, (uint64_t)(uintptr_t)operation);
    if (!peer->stream_client_initialized || !peer->stream_connection.generation)
        return SALTS_ENOTCONN;
    mem_buffer_t *buffer = mem_get_buffer(mem_global(), len);
    if (!buffer) return SALTS_ENOMEM;
    memcpy(mem_buffer_data(buffer), data, len);
    mem_set_used(buffer, len);
    mem_slice_t slice = mem_slice(buffer, 0, len);
    const cnet_send_options send = {
        .segments = &slice, .segment_count = 1, .complete = dc_stream_dtls_done,
        .user = operation
    };
    cnet_operation op;
    const int status = cnet_send(&peer->stream_client, peer->stream_connection, &send, &op, NULL);
    mem_slice_release(&slice);
    mem_buffer_release(buffer);
    return status;
}

typedef struct {
    turbo_dc_peer_t *peer;
    const void *data;
    size_t len;
    int status;
} dc_send_command_t;

static void dc_send_task(void *arg1, void *arg2) {
    dc_send_command_t *command = (dc_send_command_t *)arg1;
    turbo_dc_peer_t *peer;
    (void)arg2;
    if (!command || !command->peer) return;
    peer = command->peer;
    command->status = SALTS_ENOTCONN;
    if (peer->ctx->transport == TURBO_DC_TRANSPORT_TCP &&
        peer->stream_client_initialized && peer->stream_connection.generation != 0u) {
        if (command->len > DC_CNET_MAX_SEND_BYTES) {
            command->status = SALTS_EMSGSIZE;
            return;
        }
        command->status = turbo_media_cnet_send_copy(
            &peer->stream_client, peer->stream_connection,
            command->data, command->len, 0);
    } else if (peer->ctx->transport == TURBO_DC_TRANSPORT_UDP &&
               peer->datagram_initialized && peer->has_remote_datagram_peer) {
        command->status = cnet_datagram_send(&peer->datagram,
                                             &peer->remote_datagram_peer,
                                             command->data, command->len, 0u);
    }
}

static void direct_send(turbo_dc_peer_t *peer, const void *data, size_t len) {
    dc_send_command_t command;
    if (!peer || !data || len == 0) return;
    command = (dc_send_command_t){peer, data, len, SALTS_EINVAL};
    if (dc_post_sync(peer->ctx, dc_send_task, &command, NULL) != SALTS_OK ||
        command.status != SALTS_OK) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT,
                          error_code_string(command.status));
    }
}

static void dc_transport_close_task(void *arg1, void *arg2) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
    int *status = (int *)arg2;

    if (status) *status = 0;
    if (!peer) return;

    switch (peer->ctx->transport) {
        case TURBO_DC_TRANSPORT_TCP:
            if (peer->stream_client_initialized &&
                peer->stream_connection.generation != 0u)
                (void)cnet_close(&peer->stream_client, peer->stream_connection);
            if (peer->listener_initialized) (void)cnet_listener_close(&peer->listener);
            break;

        case TURBO_DC_TRANSPORT_UDP:
        default:
            if (peer->datagram_initialized)
                (void)cnet_datagram_stop(&peer->datagram, DC_CNET_STOP_TIMEOUT_MS);
            break;
    }
}

static void dc_transport_destroy_task(void *arg1, void *arg2) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
    int *status = (int *)arg2;

    if (status) *status = 0;
    if (!peer) return;

    switch (peer->ctx->transport) {
        case TURBO_DC_TRANSPORT_TCP:
            if (peer->stream_client_initialized) {
                (void)cnet_client_stop(&peer->stream_client, DC_CNET_STOP_TIMEOUT_MS);
                (void)cnet_client_destroy(&peer->stream_client);
                peer->stream_client_initialized = 0;
            }
            if (peer->listener_initialized) {
                (void)cnet_listener_close(&peer->listener);
                (void)cnet_listener_destroy(&peer->listener);
                peer->listener_initialized = 0;
            }
            break;

        case TURBO_DC_TRANSPORT_UDP:
        default:
            if (peer->datagram_initialized) {
                (void)cnet_datagram_stop(&peer->datagram, DC_CNET_STOP_TIMEOUT_MS);
                (void)cnet_datagram_destroy(&peer->datagram);
                peer->datagram_initialized = 0;
            }
            break;
    }
}

static void direct_close(turbo_dc_peer_t *peer) {
    int status = 0;
    if (!peer) return;
    dc_post_sync(peer->ctx, dc_transport_close_task, peer, &status);
}

static void direct_destroy(turbo_dc_peer_t *peer) {
    int status = 0;
    if (!peer) return;
    dc_post_sync(peer->ctx, dc_transport_destroy_task, peer, &status);
}

static const dc_transport_ops_t g_direct_ops = {
    .send = direct_send,
    .close = direct_close,
    .destroy = direct_destroy
};

/* Direct TCP and UDP must use the same platform-native CNet backend.
 * Backend selection is a platform property, not an address-family policy. */
static native_io_backend_kind dc_native_backend(void) {
#if defined(_WIN32)
    return NATIVE_IO_BACKEND_IOCP;
#elif defined(__APPLE__)
    return NATIVE_IO_BACKEND_KQUEUE;
#elif defined(__linux__)
    return NATIVE_IO_BACKEND_EPOLL;
#else
#error Unsupported DataChannel direct transport platform
#endif
}

static void dc_start_transport_task(void *arg1, void *arg2) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
    int *status = (int *)arg2;

    if (status) *status = -1;
    if (!peer || !peer->ctx) return;

    switch (peer->ctx->transport) {
        case TURBO_DC_TRANSPORT_TCP:
        {
            cnet_client_config client_config = {
                .backend = dc_native_backend(),
                .connection_capacity = DC_CNET_CONNECTION_CAPACITY,
                .command_capacity = DC_CNET_QUEUE_CAPACITY,
                .request_capacity = DC_CNET_QUEUE_CAPACITY,
                .completion_batch_capacity = DC_CNET_QUEUE_CAPACITY,
                .event_capacity = DC_CNET_QUEUE_CAPACITY,
                .max_send_bytes = DC_CNET_MAX_SEND_BYTES,
                .receive_buffer_bytes = DC_CNET_RECEIVE_BYTES,
                .connect_timeout_ms = DC_CNET_STOP_TIMEOUT_MS,
                .read_timeout_ms = 0,
                .write_timeout_ms = DC_CNET_STOP_TIMEOUT_MS,
                .tls_io_buffer_bytes = 0,
                .tls_handshake_timeout_ms = 0,
                .command_buffer_bytes = DC_CNET_MAX_SEND_BYTES,
                .event_buffer_bytes = DC_CNET_RECEIVE_BYTES
            };
            cnet_observer observer = {
                .on_state = dc_stream_state_cb,
                .on_receive = dc_stream_receive_cb,
                .user = peer,
                .on_send = NULL
            };
            int rc = cnet_client_init(&peer->stream_client, &client_config);
            if (rc != SALTS_OK) {
                dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, error_code_string(rc));
                return;
            }
            peer->stream_client_initialized = 1;
            if (peer->ctx->is_server) {
                cnet_listener_config listener_config = {
                    .backend = client_config.backend,
                    .host = peer->remote_host && peer->remote_host[0]
                                ? peer->remote_host : "0.0.0.0",
                    .port = peer->remote_port,
                    .backlog = DC_CNET_LISTENER_BACKLOG
                };
                rc = cnet_listener_init(&peer->listener, &listener_config);
                if (rc != SALTS_OK) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_LISTEN_FAILED, error_code_string(rc));
                    return;
                }
                peer->listener_initialized = 1;
                peer->transport_ops = &g_direct_ops;
                dc_notify_state(peer, TURBO_DC_STATE_CONNECTING);
                if (status) *status = 0;
            } else {
                char uri[512];
                int written = snprintf(uri, sizeof(uri),
                    dc_is_ipv6_host(peer->remote_host) ? "tcp://[%s]:%u" : "tcp://%s:%u",
                    peer->remote_host, (unsigned)peer->remote_port);
                cnet_connect_options options = {.uri = uri, .observer = observer};
                if (written < 0 || (size_t)written >= sizeof(uri)) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CONNECT_FAILED, "CNet URI too long");
                    return;
                }
                rc = cnet_connect(&peer->stream_client, &options,
                                  &peer->stream_connection);
                if (rc != SALTS_OK) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CONNECT_FAILED, error_code_string(rc));
                    return;
                }
                peer->transport_ops = &g_direct_ops;
                if (status) *status = 0;
            }
            break;
        }

        case TURBO_DC_TRANSPORT_KCP:
            dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT,
                              "KCP transport requires a configured CNet packet session");
            return;

        case TURBO_DC_TRANSPORT_UDP:
        default: {
            cnet_datagram_config config = CNET_DATAGRAM_CONFIG_INIT;
            const char *bind_host = dc_is_ipv6_host(peer->remote_host) ? "::" : "0.0.0.0";
            int rc;
            config.backend = dc_native_backend();
            config.host = peer->ctx->is_server && peer->remote_host && peer->remote_host[0]
                            ? peer->remote_host : bind_host;
            config.port = peer->ctx->is_server ? peer->remote_port : 0;
            config.send_capacity = DC_CNET_DATAGRAM_SEND_CAPACITY;
            config.request_capacity = DC_CNET_DATAGRAM_REQUEST_CAPACITY;
            config.completion_batch_capacity = DC_CNET_DATAGRAM_COMPLETION_CAPACITY;
            config.max_datagram_bytes = CNET_DATAGRAM_MAX_PAYLOAD_BYTES;
            config.receive_buffer_bytes = CNET_DATAGRAM_MAX_PAYLOAD_BYTES;
            config.observer.on_receive = dc_datagram_receive_cb;
            config.observer.on_send = dc_datagram_dtls_done;
            config.observer.user = peer;
            rc = cnet_datagram_init(&peer->datagram, &config);
            if (rc != SALTS_OK) {
                dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, error_code_string(rc));
                return;
            }
            peer->datagram_initialized = 1;
            if (peer->ctx->is_server) {
                if (cnet_datagram_receive(&peer->datagram, 1u) != SALTS_OK) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "failed to start datagram receive");
                    return;
                }
                peer->transport_ops = &g_direct_ops;
                if (dtls_session_init_timer(peer) != 0) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "failed to create DTLS timer");
                    return;
                }
                dc_notify_state(peer, TURBO_DC_STATE_CONNECTING);
                if (status) *status = 0;
            } else {
                rc = dc_resolve_datagram_peer(peer->remote_host, peer->remote_port,
                                              &peer->remote_datagram_peer);
                if (rc != SALTS_OK) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CONNECT_FAILED, error_code_string(rc));
                    return;
                }
                peer->has_remote_datagram_peer = 1;
                if (cnet_datagram_receive(&peer->datagram, 1u) != SALTS_OK) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "failed to start datagram receive");
                    return;
                }
                peer->transport_ops = &g_direct_ops;
                if (dtls_session_init_timer(peer) != 0) {
                    dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "failed to create DTLS timer");
                    return;
                }
                dc_notify_state(peer, TURBO_DC_STATE_CONNECTING);
                dtls_process_handshake(peer);
                if (status) *status = 0;
            }
            break;
        }
    }
}

static void dc_peer_progress_owner(turbo_dc_peer_t *peer) {
    size_t events = 0;
    int destroying;
    if (!peer) return;
    sync_mutex_lock(&peer->operation_mutex);
    destroying = peer->destroying;
    sync_mutex_unlock(&peer->operation_mutex);
    if (destroying) return;
    sctp_owner_drain_callbacks(peer);
    dtls_poll_retransmit(peer);
    if (peer->listener_initialized && peer->stream_connection.generation == 0u) {
        int ready = 0;
        if (cnet_listener_wait(&peer->listener, 0u, &ready) == SALTS_OK && ready) {
            cnet_observer observer = {
                .on_state = dc_stream_state_cb,
                .on_receive = dc_stream_receive_cb,
                .user = peer,
                .on_send = NULL
            };
            (void)cnet_listener_accept(&peer->listener, &peer->stream_client,
                                       &observer, &peer->stream_connection);
        }
    }
    if (peer->stream_client_initialized)
        (void)cnet_client_poll(&peer->stream_client, 0u, &events);
    if (peer->datagram_initialized)
        (void)cnet_datagram_poll(&peer->datagram, 0u, &events);
}

/* With the context registry locked, retain the next live peer. The lease
 * prevents external retirement/unlink while that peer is being processed. */
static turbo_dc_peer_t *dc_progress_next_locked(turbo_dc_peer_t *peer) {
    while (peer && dc_peer_acquire(peer) != 0)
        peer = peer->next_in_context;
    return peer;
}

static void dc_context_progress_owner(turbo_dc_context_t *ctx) {
    sync_mutex_lock(&ctx->peer_mutex);
    turbo_dc_peer_t *peer = dc_progress_next_locked(ctx->peers_head);
    sync_mutex_unlock(&ctx->peer_mutex);
    while (peer) {
        /* Never hold the registry lock across protocol/application code.
         * A callback may create or retire another peer in this context. */
        dc_peer_progress_owner(peer);
        sync_mutex_lock(&ctx->peer_mutex);
        turbo_dc_peer_t *next = dc_progress_next_locked(peer->next_in_context);
        dc_peer_release(peer);
        sync_mutex_unlock(&ctx->peer_mutex);
        peer = next;
    }
}

static void dc_transport_thread_main(void *arg) {
    turbo_dc_context_t *ctx = (turbo_dc_context_t *)arg;
    if (!ctx) return;
    g_dc_transport_owner = ctx;
    for (;;) {
        dc_transport_task_fn command = NULL;
        void *arg1 = NULL;
        void *arg2 = NULL;

        dc_reap_deferred_peers(ctx);
        sync_mutex_lock(&ctx->transport_mutex);
        if (!ctx->transport_stop_requested &&
            (!ctx->transport_command_pending || ctx->transport_command_done)) {
            (void)sync_cond_timedwait(&ctx->transport_cond, &ctx->transport_mutex,
                                       DC_CNET_POLL_INTERVAL_NS);
        }
        if (ctx->transport_stop_requested) {
            sync_mutex_unlock(&ctx->transport_mutex);
            break;
        }
        if (ctx->transport_command_pending && !ctx->transport_command_done) {
            command = ctx->transport_command;
            arg1 = ctx->transport_command_arg1;
            arg2 = ctx->transport_command_arg2;
        }
        sync_mutex_unlock(&ctx->transport_mutex);

        if (command) {
            command(arg1, arg2);
            sync_mutex_lock(&ctx->transport_mutex);
            ctx->transport_command_done = 1;
            sync_cond_broadcast(&ctx->transport_cond);
            sync_mutex_unlock(&ctx->transport_mutex);
        }

        /* A completed command must never skip the bounded progress pass.
         * Even continuous synchronous callers cannot starve native I/O or
         * queued SCTP notifications. */
        dc_context_progress_owner(ctx);
    }
    g_dc_transport_owner = NULL;
}

/* ============================================================================
 * Transport Operations - externally owned datagram transport
 * ============================================================================ */

static void external_transport_send(turbo_dc_peer_t *peer,
                                    const void *data,
                                    size_t len) {
    if (peer->external_transport && peer->external_transport_send) {
        peer->external_transport_send(peer->external_transport, data, len);
    }
}

static void external_transport_close(turbo_dc_peer_t *peer) {
    (void)peer;
}

static void external_transport_destroy(turbo_dc_peer_t *peer) {
    peer->external_transport = NULL;
    peer->external_transport_send = NULL;
    peer->external_transport_send_async = NULL;
}

static const dc_transport_ops_t g_external_transport_ops = {
    .send = external_transport_send,
    .close = external_transport_close,
    .destroy = external_transport_destroy
};

static void ice_agent_transport_send(void *transport,
                                     const void *data,
                                     size_t len) {
    (void)ice_agent_send((salts_ice_agent_t *)transport, data, len);
}

static int ice_agent_transport_send_dtls(void *transport, const void *data, size_t len,
    turbo_dc_transport_send_done_cb done, void *operation) {
    const int status = ice_agent_send(transport, data, len);
    done(operation, status);
    return 0;
}

/* ============================================================================
 * Transport Helper
 * ============================================================================ */

typedef struct dc_transport_send_command_s {
    turbo_dc_peer_t *peer;
    const void *data;
    size_t len;
} dc_transport_send_command_t;

static void dc_transport_send_owner_task(void *arg1, void *arg2) {
    dc_transport_send_command_t *command = (dc_transport_send_command_t *)arg1;
    (void)arg2;
    if (!command || !command->peer || !command->data || command->len == 0) {
        return;
    }
    if (command->peer->transport_ops && command->peer->transport_ops->send) {
        command->peer->transport_ops->send(command->peer, command->data,
                                           command->len);
    }
}

void turbo_dc_peer_send_transport_data(turbo_dc_peer_t *peer, const void *data, size_t len) {
    dc_transport_send_command_t command;
    if (!peer || !data || len == 0 || dc_peer_acquire(peer) != 0) {
        return;
    }
    command.peer = peer;
    command.data = data;
    command.len = len;
    (void)dc_peer_post_owner_sync(peer, dc_transport_send_owner_task,
                                  &command, NULL);
    dc_peer_release(peer);
}

/* Internal alias for backward compatibility */
void dc_send_transport_data(turbo_dc_peer_t *peer, const void *data, size_t len) {
    turbo_dc_peer_send_transport_data(peer, data, len);
}

/* Called with operation_mutex held; the callback completion releases the
 * lease and signals this same condition. Self-detach must not wait on itself. */
static void dc_peer_drain_transport_data_locked(turbo_dc_peer_t *peer) {
    if (g_dc_transport_data_callback_peer == peer) return;
    while (peer->transport_data_callbacks != 0)
        sync_cond_wait(&peer->operation_cond, &peer->operation_mutex);
}

TURBO_MEDIA_C_API int turbo_dc_peer_set_transport_data_handler(
    turbo_dc_peer_t *peer,
    turbo_dc_transport_data_cb cb,
    void *user_data) {
    if (!peer || dc_peer_acquire(peer) != 0) {
        return -1;
    }

    sync_mutex_lock(&peer->operation_mutex);
    peer->on_transport_data = cb;
    peer->transport_data_user_data = user_data;
    if (!cb) dc_peer_drain_transport_data_locked(peer);
    sync_mutex_unlock(&peer->operation_mutex);
    dc_peer_release(peer);
    return 0;
}

int turbo_dc_peer_set_transport_data_enabled(turbo_dc_peer_t *peer, int enabled) {
    if (!peer || turbo_dc_peer_is_on_owner(peer) || dc_peer_acquire(peer) != 0)
        return -1;

    sync_mutex_lock(&peer->operation_mutex);
    peer->transport_data_paused = !enabled;
    if (!enabled) dc_peer_drain_transport_data_locked(peer);
    sync_mutex_unlock(&peer->operation_mutex);
    dc_peer_release(peer);
    return 0;
}

/* ============================================================================
 * Context API
 * ============================================================================ */

turbo_dc_context_t *turbo_dc_context_create(const turbo_dc_config_t *config) {
    if (!config) {
        return NULL;
    }

    turbo_dc_context_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }

    ctx->is_server = config->is_server;
    ctx->transport = config->transport;
    ctx->sctp_mtu = config->sctp_mtu ? config->sctp_mtu : SCTP_MTU_DEFAULT;
    ctx->dtls_mtu = config->dtls_mtu ? config->dtls_mtu : DTLS_MTU_DEFAULT;
    ctx->disable_sctp = config->disable_sctp ? 1 : 0;

    if (ctx->dtls_mtu < CRYPTO_DTLS_MIN_MTU || ctx->dtls_mtu > CRYPTO_DTLS_MAX_MTU ||
        ((config->cert_pem == NULL) != (config->key_pem == NULL))) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_SSL_CONTEXT, "invalid DTLS MTU or identity paths");
        free(ctx);
        return NULL;
    }
    ctx->local_fingerprint_hash = tstr_dup("sha-256");
    if (!ctx->local_fingerprint_hash ||
        turbo_dc_create_identity(config->cert_pem, config->key_pem, &ctx->dtls_identity,
                                 &ctx->local_fingerprint) != 0) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_CERT_LOAD, "Salts DTLS identity initialization failed");
        tstr_free(ctx->local_fingerprint_hash);
        free(ctx);
        return NULL;
    }

    if (sctp_global_init() != 0) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_SCTP_INIT, NULL);
        crypto_tls_credential_object_release(ctx->dtls_identity);
        tstr_free(ctx->local_fingerprint);
        tstr_free(ctx->local_fingerprint_hash);
        free(ctx);
        return NULL;
    }

    sync_mutex_init(&ctx->peer_mutex);
    sync_cond_init(&ctx->peers_drained);
    ctx->peer_mutex_initialized = 1;

    {
        /* This thread owns DTLS/SCTP state for direct and externally-owned
         * transports alike. ICE owns only its agent; packet ingress and DTLS
         * timers publish a bounded pending flag consumed here. */
        sync_mutex_init(&ctx->transport_mutex);
        sync_cond_init(&ctx->transport_cond);
        ctx->transport_sync_initialized = 1;
        if (sync_thread_create(&ctx->transport_thread, dc_transport_thread_main, ctx) != 0) {
            dc_set_context_error(ctx, TURBO_DC_ERROR_CREATE_TRANSPORT,
                                 "failed to start CNet transport owner");
            sync_cond_destroy(&ctx->transport_cond);
            sync_mutex_destroy(&ctx->transport_mutex);
            ctx->transport_sync_initialized = 0;
            sync_cond_destroy(&ctx->peers_drained);
            sync_mutex_destroy(&ctx->peer_mutex);
            ctx->peer_mutex_initialized = 0;
            sctp_global_cleanup();
            crypto_tls_credential_object_release(ctx->dtls_identity);
            tstr_free(ctx->local_fingerprint);
            tstr_free(ctx->local_fingerprint_hash);
            free(ctx);
            return NULL;
        }
        ctx->transport_thread_started = 1;
    }

    ctx->initialized = 1;
    return ctx;
}

static void dc_context_close_peer_admission(void *arg1, void *arg2) {
    turbo_dc_context_t *ctx = (turbo_dc_context_t *)arg1;
    turbo_dc_peer_t *peer;
    (void)arg2;
    sync_mutex_lock(&ctx->peer_mutex);
    /* Owner requests only: physical teardown happens after this task exits. */
    for (peer = ctx->peers_head; peer; peer = peer->next_in_context)
        turbo_dc_peer_destroy(peer);
    sync_mutex_unlock(&ctx->peer_mutex);
}

void turbo_dc_context_destroy(turbo_dc_context_t *ctx) {

    if (!ctx) return;

    /* Context destruction is the owner-level quiesce point.  Peers must be
     * gone before the CNet owner, SCTP resources, or context storage is
     * released. */
    if (ctx->peer_mutex_initialized) {
        sync_mutex_lock(&ctx->peer_mutex);
        ctx->destroying = 1;
        sync_mutex_unlock(&ctx->peer_mutex);

        /* Do not take an unretained Peer snapshot: deferred owner retirement
         * can unlink/free it before a foreign destroy call reaches the Peer. */
        (void)dc_post_sync(ctx, dc_context_close_peer_admission, ctx, NULL);
        sync_mutex_lock(&ctx->peer_mutex);
        while (ctx->peers_head)
            sync_cond_wait(&ctx->peers_drained, &ctx->peer_mutex);
        sync_mutex_unlock(&ctx->peer_mutex);
    }

    if (ctx->transport_sync_initialized && ctx->transport_thread_started) {
        sync_mutex_lock(&ctx->transport_mutex);
        ctx->transport_stop_requested = 1;
        sync_cond_broadcast(&ctx->transport_cond);
        sync_mutex_unlock(&ctx->transport_mutex);
    }
    if (ctx->transport_thread_started) {
        sync_thread_join(&ctx->transport_thread);
        sync_thread_destroy(&ctx->transport_thread);
        ctx->transport_thread_started = 0;
    }
    if (ctx->transport_sync_initialized) {
        sync_cond_destroy(&ctx->transport_cond);
        sync_mutex_destroy(&ctx->transport_mutex);
        ctx->transport_sync_initialized = 0;
    }

    if (ctx->dtls_identity) {
        crypto_tls_credential_object_release(ctx->dtls_identity);
    }

    sctp_global_cleanup();

    tstr_free(ctx->local_fingerprint);
    tstr_free(ctx->local_fingerprint_hash);
    if (ctx->peer_mutex_initialized) {
        sync_cond_destroy(&ctx->peers_drained);
        sync_mutex_destroy(&ctx->peer_mutex);
        ctx->peer_mutex_initialized = 0;
    }
    free(ctx);
}

void turbo_dc_global_cleanup(void) {
    sctp_global_cleanup();
}
 
 int turbo_dc_context_get_local_fingerprint(
     turbo_dc_context_t *ctx,
     char *hash,
     size_t hash_len,
     char *fingerprint,
     size_t fp_len
 ) {
     size_t hash_size;
     size_t fingerprint_size;
     if (!ctx || !hash || !fingerprint || hash_len == 0u || fp_len == 0u) {
         return -1;
     }
     hash[0] = '\0';
     fingerprint[0] = '\0';
     if (!ctx->local_fingerprint || !ctx->local_fingerprint[0] ||
         !ctx->local_fingerprint_hash || !ctx->local_fingerprint_hash[0]) {
         return -2;
     }

     hash_size = strlen(ctx->local_fingerprint_hash);
     fingerprint_size = strlen(ctx->local_fingerprint);
     /* Fail atomically on undersized output buffers; never return a truncated
      * fingerprint that could later be mistaken for an identity. */
     if (hash_size >= hash_len || fingerprint_size >= fp_len) {
         return -3;
     }
     memcpy(hash, ctx->local_fingerprint_hash, hash_size + 1u);
     memcpy(fingerprint, ctx->local_fingerprint, fingerprint_size + 1u);
     return 0;
 }

/* ============================================================================
 * Peer API
 * ============================================================================ */

turbo_dc_peer_t *turbo_dc_peer_create(
    turbo_dc_context_t *ctx,
    const char *remote_host,
    uint16_t remote_port,
    void *user_data
) {
    int operation_sync_initialized = 0;

    if (!ctx) {
        return NULL;
    }

    if (!ctx->peer_mutex_initialized) {
        return NULL;
    }

    sync_mutex_lock(&ctx->peer_mutex);
    if (ctx->destroying) {
        sync_mutex_unlock(&ctx->peer_mutex);
        return NULL;
    }

    turbo_dc_peer_t *peer = calloc(1, sizeof(*peer));
    if (!peer) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_ALLOC_PEER, NULL);
        sync_mutex_unlock(&ctx->peer_mutex);
        return NULL;
    }

    peer->ctx = ctx;
    peer->user_data = user_data;
    peer->state = TURBO_DC_STATE_NEW;
    peer->is_dtls_server = ctx->is_server;

    sync_mutex_init(&peer->operation_mutex);
    sync_cond_init(&peer->operation_cond);
    peer->operation_sync_initialized = 1;
    operation_sync_initialized = 1;

    /* Initialize channel ID bitmap */
    peer->channel_ids = roaring_bitmap_create();
    if (!peer->channel_ids) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_ALLOC_PEER, "failed to create channel bitmap");
        goto peer_create_fail;
    }

    if (hash_map_init_bytes(&peer->channels, sizeof(uint16_t), CMETA_ALIGNOF(uint16_t),
                            sizeof(turbo_dc_channel_t *),
                            CMETA_ALIGNOF(turbo_dc_channel_t *), UINT16_MAX,
                            hash_bytes, hash_key_equal, NULL) != STL_OK) {
        dc_set_context_error(ctx, TURBO_DC_ERROR_ALLOC_PEER, "failed to create channel map");
        goto peer_create_fail;
    }
    peer->channels_initialized = 1;

    if (remote_host) {
        peer->remote_host = tstr_dup(remote_host);
    }
    peer->remote_port = remote_port;

    if (dtls_session_init(peer) != 0) {
        goto peer_create_fail;
    }

    if (!ctx->disable_sctp && sctp_session_init(peer) != 0) {
        goto peer_create_fail;
    }

    peer->next_in_context = ctx->peers_head;
    ctx->peers_head = peer;
    sync_mutex_unlock(&ctx->peer_mutex);
    return peer;

peer_create_fail:
    sctp_session_close(peer);
    dtls_session_cleanup(peer);
    if (peer->channels_initialized) {
        hash_map_destroy(&peer->channels);
        peer->channels_initialized = 0;
    }
    if (peer->channel_ids) {
        roaring_bitmap_free(peer->channel_ids);
    }
    tstr_free(peer->remote_host);
    if (operation_sync_initialized) {
        sync_cond_destroy(&peer->operation_cond);
        sync_mutex_destroy(&peer->operation_mutex);
    }
    free(peer);
    sync_mutex_unlock(&ctx->peer_mutex);
    return NULL;
}

typedef enum dc_peer_callback_kind_e {
    DC_PEER_CALLBACK_STATE,
    DC_PEER_CALLBACK_CHANNEL,
    DC_PEER_CALLBACK_ERROR
} dc_peer_callback_kind_t;

typedef struct dc_peer_callback_command_s {
    turbo_dc_peer_t *peer;
    dc_peer_callback_kind_t kind;
    turbo_dc_state_cb on_state;
    turbo_dc_channel_cb on_channel;
    turbo_dc_error_cb on_error;
} dc_peer_callback_command_t;

static void dc_peer_callback_owner_task(void *arg1, void *arg2) {
    dc_peer_callback_command_t *command = (dc_peer_callback_command_t *)arg1;
    (void)arg2;
    if (!command || !command->peer) return;
    sync_mutex_lock(&command->peer->operation_mutex);
    switch (command->kind) {
        case DC_PEER_CALLBACK_STATE:
            command->peer->on_state = command->on_state;
            break;
        case DC_PEER_CALLBACK_CHANNEL:
            command->peer->on_channel = command->on_channel;
            break;
        case DC_PEER_CALLBACK_ERROR:
            command->peer->on_error = command->on_error;
            break;
    }
    sync_mutex_unlock(&command->peer->operation_mutex);
}

static void dc_peer_set_callback(turbo_dc_peer_t *peer,
                                 dc_peer_callback_kind_t kind,
                                 turbo_dc_state_cb on_state,
                                 turbo_dc_channel_cb on_channel,
                                 turbo_dc_error_cb on_error) {
    dc_peer_callback_command_t command;
    if (!peer || dc_peer_acquire(peer) != 0) return;
    command.peer = peer;
    command.kind = kind;
    command.on_state = on_state;
    command.on_channel = on_channel;
    command.on_error = on_error;
    (void)dc_peer_post_owner_sync(peer, dc_peer_callback_owner_task,
                                  &command, NULL);
    dc_peer_release(peer);
}

void turbo_dc_peer_on_state(turbo_dc_peer_t *peer, turbo_dc_state_cb cb) {
    dc_peer_set_callback(peer, DC_PEER_CALLBACK_STATE, cb, NULL, NULL);
}

void turbo_dc_peer_on_channel(turbo_dc_peer_t *peer, turbo_dc_channel_cb cb) {
    dc_peer_set_callback(peer, DC_PEER_CALLBACK_CHANNEL, NULL, cb, NULL);
}

void turbo_dc_peer_on_error(turbo_dc_peer_t *peer, turbo_dc_error_cb cb) {
    dc_peer_set_callback(peer, DC_PEER_CALLBACK_ERROR, NULL, NULL, cb);
}
 
static int dc_ascii_equal_ignore_case(const char *left, const char *right) {
    unsigned char a;
    unsigned char b;

    if (!left || !right) return 0;
    while (*left && *right) {
        a = (unsigned char)*left++;
        b = (unsigned char)*right++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return 0;
    }
    return *left == '\0' && *right == '\0';
}

static int dc_hex_nibble(unsigned char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int dc_parse_remote_fingerprint(const char *hash, const char *fingerprint,
                                       uint8_t sha256[TURBO_DC_SHA256_BYTES]) {
    if (!hash || !fingerprint) return -1;
    if (!dc_ascii_equal_ignore_case(hash, "sha-256")) return -2;
    if (strlen(fingerprint) != TURBO_DC_SHA256_BYTES * 3u - 1u) return -3;
    for (size_t i = 0; i < TURBO_DC_SHA256_BYTES; ++i) {
        int high = dc_hex_nibble((unsigned char)fingerprint[3u * i]);
        int low = dc_hex_nibble((unsigned char)fingerprint[3u * i + 1u]);
        if (high < 0 || low < 0 || (i && fingerprint[3u * i - 1u] != ':'))
            return -3;
        sha256[i] = (uint8_t)((high << 4) | low);
    }
    return 0;
}

/* A standalone fingerprint setter retains the configured role. Negotiated
 * SDP uses both parameters, and all paths use this same owner operation. */
enum { DC_DTLS_KEEP_ROLE = -1 };

typedef struct {
    turbo_dc_peer_t *peer;
    turbo_dc_remote_dtls_t *parameters;
    int commit;
    int status;
    turbo_dc_remote_dtls_publish_cb publish;
    void *publish_context;
} dc_peer_remote_dtls_command_t;

static void dc_peer_remote_dtls_owner_task(void *arg1, void *arg2) {
    dc_peer_remote_dtls_command_t *command = arg1;
    turbo_dc_peer_t *peer = command->peer;
    turbo_dc_remote_dtls_t *parameters = command->parameters;
    (void)arg2;

    command->status = -1;
    if (!peer->dtls.flow || peer->state == TURBO_DC_STATE_DISCONNECTING ||
        peer->state == TURBO_DC_STATE_CLOSED || peer->state == TURBO_DC_STATE_FAILED)
        return;
    if (parameters->is_server != DC_DTLS_KEEP_ROLE &&
        peer->is_dtls_server != parameters->is_server &&
        (peer->dtls.started || peer->state != TURBO_DC_STATE_NEW)) {
        command->status = -2;
        return;
    }
    if (peer->dtls.started &&
        (!peer->have_remote_sha256 ||
         memcmp(peer->remote_sha256, parameters->sha256, sizeof(peer->remote_sha256)) != 0)) {
        command->status = -3;
        return;
    }
    if (!command->commit) {
        parameters->observed_state = peer->state;
        parameters->handshake_started = peer->dtls.started != 0;
    } else {
        if (parameters->is_server != DC_DTLS_KEEP_ROLE &&
            (parameters->observed_state != peer->state ||
             parameters->handshake_started != (peer->dtls.started != 0)))
            return;
        if (parameters->is_server != DC_DTLS_KEEP_ROLE)
            peer->is_dtls_server = parameters->is_server;
        memcpy(peer->remote_sha256, parameters->sha256, sizeof(peer->remote_sha256));
        peer->have_remote_sha256 = 1;
        if (command->publish) command->publish(command->publish_context);
    }
    command->status = 0;
}

static int dc_peer_apply_remote_dtls(turbo_dc_peer_t *peer,
    turbo_dc_remote_dtls_t *parameters, int commit,
    turbo_dc_remote_dtls_publish_cb publish, void *context) {
    if (!peer || dc_peer_acquire(peer) != 0) return -1;
    dc_peer_remote_dtls_command_t command = {
        .peer = peer, .parameters = parameters, .commit = commit, .status = -1,
        .publish = publish, .publish_context = context
    };
    int status = dc_peer_post_owner_sync(peer, dc_peer_remote_dtls_owner_task,
                                         &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.status : -1;
}

int turbo_dc_peer_set_remote_fingerprint(turbo_dc_peer_t *peer,
    const char *hash, const char *fingerprint) {
    if (!peer) return -1;
    turbo_dc_remote_dtls_t parameters = {.is_server = DC_DTLS_KEEP_ROLE};
    int status = dc_parse_remote_fingerprint(hash, fingerprint, parameters.sha256);
    return status != 0 ? status : dc_peer_apply_remote_dtls(peer, &parameters, 1, NULL, NULL);
}

int turbo_dc_peer_prepare_remote_dtls(turbo_dc_peer_t *peer, int is_server,
    const char *hash, const char *fingerprint, turbo_dc_remote_dtls_t *prepared) {
    if (!peer || !prepared || (is_server != 0 && is_server != 1) ||
        turbo_dc_peer_is_on_owner(peer)) return -1;
    turbo_dc_remote_dtls_t parameters = {.is_server = is_server};
    int status = dc_parse_remote_fingerprint(hash, fingerprint, parameters.sha256);
    if (status != 0) return status;
    status = dc_peer_apply_remote_dtls(peer, &parameters, 0, NULL, NULL);
    if (status == 0) *prepared = parameters;
    return status;
}

int turbo_dc_peer_commit_remote_dtls(turbo_dc_peer_t *peer,
    const turbo_dc_remote_dtls_t *prepared,
    turbo_dc_remote_dtls_publish_cb publish, void *context) {
    if (!prepared || (prepared->is_server != 0 && prepared->is_server != 1))
        return -1;
    turbo_dc_remote_dtls_t parameters = *prepared;
    return dc_peer_apply_remote_dtls(peer, &parameters, 1, publish, context);
}

typedef struct dc_peer_role_command_s {
    turbo_dc_peer_t *peer;
    int is_server;
    int status;
} dc_peer_role_command_t;

static void dc_peer_set_role_owner_task(void *arg1, void *arg2) {
    dc_peer_role_command_t *command = (dc_peer_role_command_t *)arg1;
    turbo_dc_peer_t *peer;
    (void)arg2;
    if (!command || !command->peer) return;
    peer = command->peer;
    command->status = -1;
    if (!peer->dtls.flow || peer->dtls.started) return;
    if (peer->state != TURBO_DC_STATE_NEW) {
        command->status = -2;
        return;
    }
    peer->is_dtls_server = command->is_server ? 1 : 0;
    command->status = 0;
}

int turbo_dc_peer_set_dtls_role(turbo_dc_peer_t *peer, int is_server) {
    dc_peer_role_command_t command;
    int status;
    if (!peer || dc_peer_acquire(peer) != 0) return -1;
    command.peer = peer;
    command.is_server = is_server;
    command.status = -1;
    status = dc_peer_post_owner_sync(peer, dc_peer_set_role_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.status : -1;
}

typedef struct dc_peer_role_query_s {
    turbo_dc_peer_t *peer;
    int is_server;
} dc_peer_role_query_t;

static void dc_peer_get_role_owner_task(void *arg1, void *arg2) {
    dc_peer_role_query_t *query = (dc_peer_role_query_t *)arg1;
    (void)arg2;
    if (query && query->peer) query->is_server = query->peer->is_dtls_server;
}

int turbo_dc_peer_is_dtls_server(const turbo_dc_peer_t *peer) {
    dc_peer_role_query_t query;
    int status;
    if (!peer || dc_peer_acquire((turbo_dc_peer_t *)peer) != 0) return 0;
    query.peer = (turbo_dc_peer_t *)peer;
    query.is_server = 0;
    status = dc_peer_post_owner_sync((turbo_dc_peer_t *)peer,
                                     dc_peer_get_role_owner_task,
                                     &query, NULL);
    dc_peer_release((turbo_dc_peer_t *)peer);
    return status == SALTS_OK ? query.is_server : 0;
}

static int dc_peer_set_external_transport_owner_impl(
    turbo_dc_peer_t *peer, void *transport,
    turbo_dc_transport_send_cb send_cb, turbo_dc_transport_send_async_cb async_cb) {
    int rc;
    void *old_transport;
    turbo_dc_transport_send_cb old_send;
    turbo_dc_transport_send_async_cb old_async;
    const dc_transport_ops_t *old_ops;

    if (!peer) return -1;
    if (!transport) {
        dtls_reset_client_hello(peer);
        peer->external_transport = NULL;
        peer->external_transport_send = NULL;
        peer->external_transport_send_async = NULL;
        if (peer->transport_ops == &g_external_transport_ops) {
            peer->transport_ops = NULL;
        }
        return 0;
    }
    if (!send_cb) return -1;
    if (peer->transport_ops && peer->transport_ops != &g_external_transport_ops) {
        return -2;
    }

    old_transport = peer->external_transport;
    old_send = peer->external_transport_send;
    old_async = peer->external_transport_send_async;
    old_ops = peer->transport_ops;
    peer->external_transport = transport;
    peer->external_transport_send = send_cb;
    peer->external_transport_send_async = async_cb;
    peer->transport_ops = &g_external_transport_ops;

    rc = dtls_session_init_timer(peer);
    if (rc != 0) {
        peer->external_transport = old_transport;
        peer->external_transport_send = old_send;
        peer->external_transport_send_async = old_async;
        peer->transport_ops = old_ops;
    } else {
        dtls_reset_client_hello(peer);
    }
    return rc;
}

typedef struct dc_external_transport_command_s {
    turbo_dc_peer_t *peer;
    void *transport;
    turbo_dc_transport_send_cb send_cb;
    turbo_dc_transport_send_async_cb async_cb;
    int result;
} dc_external_transport_command_t;

static void dc_peer_set_external_transport_owner_task(void *arg1, void *arg2) {
    dc_external_transport_command_t *command =
        (dc_external_transport_command_t *)arg1;
    (void)arg2;
    if (!command) return;
    command->result = dc_peer_set_external_transport_owner_impl(
        command->peer, command->transport, command->send_cb, command->async_cb);
}

int turbo_dc_peer_set_external_transport(turbo_dc_peer_t *peer,
                                         void *transport,
                                         turbo_dc_transport_send_cb send_cb) {
    return turbo_dc_peer_set_external_transport_async(peer, transport, send_cb, NULL);
}

int turbo_dc_peer_set_external_transport_async(turbo_dc_peer_t *peer,
    void *transport, turbo_dc_transport_send_cb send_cb,
    turbo_dc_transport_send_async_cb async_cb) {
    dc_external_transport_command_t command;
    int status;
    if (!peer || dc_peer_acquire(peer) != 0) return -1;
    command.peer = peer;
    command.transport = transport;
    command.send_cb = send_cb;
    command.async_cb = async_cb;
    command.result = -1;
    status = dc_peer_post_owner_sync(peer,
                                     dc_peer_set_external_transport_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.result : -1;
}

typedef struct dc_incoming_packet_command_s {
    turbo_dc_peer_t *peer;
    const void *data;
    size_t len;
} dc_incoming_packet_command_t;

static void dc_incoming_packet_task(void *arg1, void *arg2) {
    dc_incoming_packet_command_t *command =
        (dc_incoming_packet_command_t *)arg1;
    (void)arg2;
    if (!command || !command->peer || !command->data || command->len == 0) {
        return;
    }
    dc_handle_incoming_packet(command->peer, command->data, command->len);
}

void turbo_dc_peer_feed_transport_data(turbo_dc_peer_t *peer,
                                       const void *data,
                                       size_t len) {
    dc_incoming_packet_command_t command;
    if (!peer || !data || len == 0 || dc_peer_acquire(peer) != 0) return;

    command.peer = peer;
    command.data = data;
    command.len = len;
    (void)dc_peer_post_owner_sync(peer, dc_incoming_packet_task, &command, NULL);
    dc_peer_release(peer);
}

static void dc_external_handshake_task(void *arg1, void *arg2) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
    int *status = (int *)arg2;
    if (status) *status = -1;
    if (!peer) return;
    peer->state = TURBO_DC_STATE_CONNECTING;
    dtls_process_handshake(peer);
    if (status && peer->state != TURBO_DC_STATE_FAILED) *status = 0;
}

static void dc_peer_poll_task(void *arg1, void *arg2) {
    (void)arg2;
    dc_peer_progress_owner((turbo_dc_peer_t *)arg1);
}

int turbo_dc_peer_set_ice_agent(turbo_dc_peer_t *peer, struct salts_ice_agent_s *ice_agent) {
    if (!peer || !ice_agent || ice_agent_get_state(ice_agent) == ICE_STATE_CLOSED) {
        return -1;
    }

    return turbo_dc_peer_set_external_transport_async(
        peer, ice_agent, ice_agent_transport_send, ice_agent_transport_send_dtls);
}

void turbo_dc_peer_feed_ice_data(turbo_dc_peer_t *peer, const void *data, size_t len) {
    turbo_dc_peer_feed_transport_data(peer, data, len);
}

int turbo_dc_peer_connect(turbo_dc_peer_t *peer) {
    int status = -1;

    if (!peer || dc_peer_acquire(peer) != 0) {
        return -1;
    }

    if (peer->external_transport) {
        TLOG_INFO("DC peer connect via external datagram transport");

        /* ICE callbacks may arrive on the ICE owner thread, while the public
         * connect API is called by signaling/application code. Keep DTLS
         * handshake state on the DataChannel owner in both cases. */
        if (dc_peer_post_owner_sync(peer, dc_external_handshake_task,
                                    peer, &status) != SALTS_OK) {
            status = -1;
        }
        dc_peer_release(peer);
        return status;
    }

    /* ICE transport requires ICE agent to be set first */
    if (peer->ctx->transport == TURBO_DC_TRANSPORT_ICE) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "ICE transport requires ice_agent");
        dc_peer_release(peer);
        return -1;
    }

    if (!peer->ctx->transport_sync_initialized ||
        !peer->ctx->transport_thread_started) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "transport context is not initialized");
        dc_peer_release(peer);
        return -1;
    }

    if (dc_post_sync(peer->ctx, dc_start_transport_task, peer, &status) != 0) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_CREATE_TRANSPORT, "failed to schedule transport setup");
        dc_peer_release(peer);
        return -1;
    }

    dc_peer_release(peer);
    return status;
}

int turbo_dc_peer_poll(turbo_dc_peer_t *peer) {
    /* Explicit progress is an external control operation, never recursive
     * from a DataChannel owner that may still be executing callbacks. */
    if (!peer || g_dc_transport_owner || dc_peer_acquire(peer) != 0)
        return -1;

    const int status = dc_peer_post_owner_sync(peer, dc_peer_poll_task, peer, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? 0 : -1;
}

typedef struct dc_peer_state_query_s {
    turbo_dc_peer_t *peer;
    turbo_dc_state_t state;
} dc_peer_state_query_t;

static void dc_peer_state_query_owner_task(void *arg1, void *arg2) {
    dc_peer_state_query_t *query = (dc_peer_state_query_t *)arg1;
    (void)arg2;
    if (query && query->peer) query->state = query->peer->state;
}

turbo_dc_state_t turbo_dc_peer_get_state(turbo_dc_peer_t *peer) {
    dc_peer_state_query_t query;
    int status;
    if (!peer || dc_peer_acquire(peer) != 0) return TURBO_DC_STATE_CLOSED;
    query.peer = peer;
    query.state = TURBO_DC_STATE_CLOSED;
    status = dc_peer_post_owner_sync(peer, dc_peer_state_query_owner_task,
                                     &query, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? query.state : TURBO_DC_STATE_CLOSED;
}

static void dc_peer_close_impl(turbo_dc_peer_t *peer) {
    if (!peer) return;

    /* Partial-delivery storage belongs to this Peer and must not outlive any
     * terminal path, including a Peer that reached CLOSED before destroy. */
    sctp_session_cleanup(peer);
    if (peer->state == TURBO_DC_STATE_CLOSED) return;

    dc_notify_state(peer, TURBO_DC_STATE_DISCONNECTING);
    dtls_session_stop(peer);

    sctp_session_close(peer);

    if (peer->transport_ops && peer->transport_ops->close) {
        peer->transport_ops->close(peer);
    }

    dc_notify_closed(peer);
}

static void dc_peer_close_owner_task(void *arg1, void *arg2) {
    (void)arg2;
    dc_peer_close_impl((turbo_dc_peer_t *)arg1);
}

static void dc_peer_destroy_resources_owner_task(void *arg1, void *arg2) {
    turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
    size_t slot;
    (void)arg2;
    if (!peer) return;

    /* All protocol/transport teardown runs after admission is closed and all
     * active leases have drained, on the same owner as DTLS/SCTP state. */
    dc_peer_close_impl(peer);
#ifdef TURBO_MEDIA_TEST_C11_SCTP_BRIDGE
    if (peer->test_c11_sctp_destroy) {
        dc_test_c11_sctp_destroy_fn destroy = peer->test_c11_sctp_destroy;
        void *user_data = peer->test_c11_sctp_destroy_user_data;
        /* Revoke before entry so a reentrant teardown cannot run twice. */
        peer->test_c11_sctp_destroy = NULL;
        peer->test_c11_sctp_destroy_user_data = NULL;
        destroy(peer, user_data);
    }
#endif
    dtls_session_cleanup(peer);

    sctp_session_close(peer);

    if (peer->transport_ops && peer->transport_ops->destroy) {
        peer->transport_ops->destroy(peer);
    }

    while (peer->channels_initialized &&
           !hash_map_empty(&peer->channels)) {
        int removed = 0;
        for (slot = 0; slot < hash_map_capacity(&peer->channels); slot++) {
            const uint16_t *id = (const uint16_t *)hash_map_key_at(
                &peer->channels, slot);
            turbo_dc_channel_t **channel = (turbo_dc_channel_t **)
                hash_map_value_at(&peer->channels, slot);
            if (id && channel && *channel) {
                turbo_dc_channel_t *owned = *channel;
                hash_map_remove(&peer->channels, id, NULL);
                tstr_free(owned->label);
                tstr_free(owned->protocol);
                free(owned);
                removed = 1;
                break;
            }
        }
        if (!removed) break;
    }
    if (peer->channels_initialized) {
        hash_map_destroy(&peer->channels);
        peer->channels_initialized = 0;
    }
    if (peer->channel_ids) {
        roaring_bitmap_free(peer->channel_ids);
        peer->channel_ids = NULL;
    }

    tstr_free(peer->remote_host);
    peer->remote_host = NULL;
}

void turbo_dc_peer_close(turbo_dc_peer_t *peer) {
    if (!peer || dc_peer_acquire(peer) != 0) return;
    (void)dc_peer_post_owner_sync(peer, dc_peer_close_owner_task, peer, NULL);
    dc_peer_release(peer);
}

static void dc_peer_finish_destroy(turbo_dc_peer_t *peer) {

    /* Keep the Peer linked until all cleanup that can touch its context is
     * complete. The owner task performs protocol/transport teardown; unlinking
     * and freeing the synchronization object happen only after it returns. */
    if (dc_peer_post_owner_sync(peer,
                                dc_peer_destroy_resources_owner_task,
                                peer, NULL) != SALTS_OK) {
        TLOG_ERROR("failed to dispatch Peer destruction to DataChannel owner");
        return;
    }

    dc_peer_unlink_from_context(peer);
    sync_cond_destroy(&peer->operation_cond);
    sync_mutex_destroy(&peer->operation_mutex);
    free(peer);
}

/* Called only between owner tasks/poll batches, never from a user callback. */
static void dc_reap_deferred_peers(turbo_dc_context_t *ctx) {
    for (;;) {
        turbo_dc_peer_t *peer;
        sync_mutex_lock(&ctx->peer_mutex);
        for (peer = ctx->peers_head; peer; peer = peer->next_in_context) {
            int ready;
            sync_mutex_lock(&peer->operation_mutex);
            ready = peer->deferred_destroy && peer->active_operations == 0 &&
                    peer->transport_data_callbacks == 0;
            sync_mutex_unlock(&peer->operation_mutex);
            if (ready) break;
        }
        sync_mutex_unlock(&ctx->peer_mutex);
        if (!peer) return;
        dc_peer_finish_destroy(peer);
    }
}

void turbo_dc_peer_destroy(turbo_dc_peer_t *peer) {
    if (!peer || dc_peer_begin_destroy(peer) != 0) return;
    dc_peer_finish_destroy(peer);
}

typedef struct dc_peer_srtp_keys_command_s {
    turbo_dc_peer_t *peer;
    void *material;
    uint16_t profile;
} dc_peer_srtp_keys_command_t;

static void dc_peer_get_srtp_keys_owner_task(void *arg1, void *arg2) {
    dc_peer_srtp_keys_command_t *command =
        (dc_peer_srtp_keys_command_t *)arg1;
    turbo_dc_peer_t *peer;
    uint16_t profile;
    (void)arg2;
    if (!command || !command->peer || !command->material) return;
    peer = command->peer;
    crypto_dtls_stream *stream = dtls_session_stream(peer);
    if (crypto_dtls_stream_srtp_profile(stream, &profile) != 0) return;
    if (srtp_derive_keys_from_dtls(stream, command->material, profile) == 0)
        command->profile = profile;
}

uint16_t turbo_dc_peer_get_srtp_keys(turbo_dc_peer_t *peer, void *material) {
    dc_peer_srtp_keys_command_t command;
    int status;
    if (!peer || !material || dc_peer_acquire(peer) != 0) return 0;
    command.peer = peer;
    command.material = material;
    command.profile = 0;
    status = dc_peer_post_owner_sync(peer, dc_peer_get_srtp_keys_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.profile : 0;
}

/* ============================================================================
 * Channel API
 * ============================================================================ */

static turbo_dc_channel_t *dc_channel_create_owner_impl(
    turbo_dc_peer_t *peer, const char *label,
    const turbo_dc_channel_config_t *config) {
    turbo_dc_channel_t *channel;
    uint16_t channel_id;
    size_t label_length;
    size_t protocol_length = 0u;
    if (!peer || !label) return NULL;
    if (peer->ctx && peer->ctx->disable_sctp) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_INVALID_PEER_STATE,
                          "data channels are disabled for this DTLS transport");
        return NULL;
    }
    label_length = strlen(label);
    if (config && config->protocol) protocol_length = strlen(config->protocol);
    if (label_length > MAX_LABEL_LEN || protocol_length > MAX_PROTOCOL_LEN ||
        !dcep_text_valid((const uint8_t *)label, label_length) ||
        !dcep_text_valid((const uint8_t *)(config ? config->protocol : NULL),
                         protocol_length)) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_INVALID_PEER_STATE,
                          "invalid data channel label or protocol");
        return NULL;
    }
    sync_mutex_lock(&peer->operation_mutex);
    if (peer->destroying || peer_alloc_channel_id(peer, &channel_id) != 0) {
        sync_mutex_unlock(&peer->operation_mutex);
        dc_set_peer_error(peer, TURBO_DC_ERROR_ALLOC_CHANNEL, "no free channel IDs");
        return NULL;
    }
    channel = calloc(1, sizeof(*channel));
    if (!channel) {
        peer_free_channel_id(peer, channel_id);
        sync_mutex_unlock(&peer->operation_mutex);
        dc_set_peer_error(peer, TURBO_DC_ERROR_ALLOC_CHANNEL, NULL);
        return NULL;
    }
    channel->peer = peer;
    channel->id = channel_id;
    channel->label = tstr_dup(label);
    if (config) {
        if (config->max_retransmits < 0 || config->max_lifetime_ms < 0 ||
            (config->max_retransmits > 0 && config->max_lifetime_ms > 0)) {
            dc_set_peer_error(peer, TURBO_DC_ERROR_INVALID_PEER_STATE,
                              "invalid partial reliability configuration");
            goto channel_create_fail;
        }
        channel->config = *config;
        if (config->protocol) channel->protocol = tstr_dup(config->protocol);
    } else {
        channel->config = turbo_dc_default_channel_config();
    }
    if (!channel->label || (config && config->protocol && !channel->protocol)) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_ALLOC_CHANNEL, NULL);
        goto channel_create_fail;
    }
    if (peer_set_channel(peer, channel_id, channel) != 0) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_ALLOC_CHANNEL, "channel map is full");
        goto channel_create_fail;
    }
    sync_mutex_unlock(&peer->operation_mutex);
    return channel;

channel_create_fail:
    peer_free_channel_id(peer, channel_id);
    sync_mutex_unlock(&peer->operation_mutex);
    tstr_free(channel->label);
    tstr_free(channel->protocol);
    free(channel);
    return NULL;
}

typedef struct dc_channel_create_command_s {
    turbo_dc_peer_t *peer;
    const char *label;
    const turbo_dc_channel_config_t *config;
    turbo_dc_channel_t *channel;
} dc_channel_create_command_t;

static void dc_channel_create_owner_task(void *arg1, void *arg2) {
    dc_channel_create_command_t *command = (dc_channel_create_command_t *)arg1;
    (void)arg2;
    if (!command) return;
    command->channel = dc_channel_create_owner_impl(
        command->peer, command->label, command->config);
}

turbo_dc_channel_t *turbo_dc_channel_create(
    turbo_dc_peer_t *peer,
    const char *label,
    const turbo_dc_channel_config_t *config
) {
    dc_channel_create_command_t command;
    int status;
    if (!peer || !label || dc_peer_acquire(peer) != 0) return NULL;
    command.peer = peer;
    command.label = label;
    command.config = config;
    command.channel = NULL;
    status = dc_peer_post_owner_sync(peer, dc_channel_create_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.channel : NULL;
}

static int dc_channel_open_owner_impl(turbo_dc_channel_t *channel) {
    if (!channel || !channel->peer) {
        return -1;
    }

    /* A peer-created channel is already open after its ACK is admitted. Do
     * not send a local OPEN on the remote role's SID if application code
     * calls Open reentrantly from on_channel. */
    if (channel->is_open) {
        return 0;
    }

    if (channel->peer->state != TURBO_DC_STATE_CONNECTED) {
        TLOG_INFOF("DCEP OPEN deferred sid={} peer_state={}", channel->id, (int)channel->peer->state);
        dc_set_peer_error(channel->peer, TURBO_DC_ERROR_PEER_NOT_CONNECTED, NULL);
        return -1;
    }

    if (channel->dcep_sent) {
        return 0;
    }

    if (dcep_send_open(channel) != 0) {
        dc_set_peer_error(channel->peer, TURBO_DC_ERROR_DCEP_SEND_OPEN, NULL);
        return -1;
    }

    TLOG_INFOF("DCEP OPEN queued sid={} label='{}'", channel->id, channel->label ? channel->label : "");
    return 0;
}

typedef struct dc_channel_int_command_s {
    turbo_dc_channel_t *channel;
    int result;
} dc_channel_int_command_t;

static void dc_channel_open_owner_task(void *arg1, void *arg2) {
    dc_channel_int_command_t *command = (dc_channel_int_command_t *)arg1;
    (void)arg2;
    if (!command) return;
    command->result = dc_channel_open_owner_impl(command->channel);
}

int turbo_dc_channel_open(turbo_dc_channel_t *channel) {
    dc_channel_int_command_t command;
    turbo_dc_peer_t *peer;
    int status;
    if (!channel || !channel->peer) return -1;
    peer = channel->peer;
    if (dc_peer_acquire(peer) != 0) return -1;
    command.channel = channel;
    command.result = -1;
    status = dc_peer_post_owner_sync(peer, dc_channel_open_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.result : -1;
}

typedef enum dc_channel_callback_kind_e {
    DC_CHANNEL_CALLBACK_OPEN,
    DC_CHANNEL_CALLBACK_MESSAGE,
    DC_CHANNEL_CALLBACK_CLOSE,
    DC_CHANNEL_CALLBACK_SET_USER_DATA,
    DC_CHANNEL_CALLBACK_GET_USER_DATA
} dc_channel_callback_kind_t;

typedef struct dc_channel_callback_command_s {
    turbo_dc_channel_t *channel;
    dc_channel_callback_kind_t kind;
    turbo_dc_open_cb on_open;
    turbo_dc_message_cb on_message;
    turbo_dc_close_cb on_close;
    void *user_data;
    void *result_user_data;
} dc_channel_callback_command_t;

static void dc_channel_callback_owner_task(void *arg1, void *arg2) {
    dc_channel_callback_command_t *command =
        (dc_channel_callback_command_t *)arg1;
    (void)arg2;
    if (!command || !command->channel) return;
    sync_mutex_lock(&command->channel->peer->operation_mutex);
    if (command->channel->closing &&
        command->kind != DC_CHANNEL_CALLBACK_GET_USER_DATA) {
        sync_mutex_unlock(&command->channel->peer->operation_mutex);
        return;
    }
    switch (command->kind) {
        case DC_CHANNEL_CALLBACK_OPEN:
            command->channel->on_open = command->on_open;
            break;
        case DC_CHANNEL_CALLBACK_MESSAGE:
            command->channel->on_message = command->on_message;
            break;
        case DC_CHANNEL_CALLBACK_CLOSE:
            command->channel->on_close = command->on_close;
            break;
        case DC_CHANNEL_CALLBACK_SET_USER_DATA:
            command->channel->user_data = command->user_data;
            break;
        case DC_CHANNEL_CALLBACK_GET_USER_DATA:
            command->result_user_data = command->channel->user_data;
            break;
    }
    sync_mutex_unlock(&command->channel->peer->operation_mutex);
}

static void dc_channel_update(turbo_dc_channel_t *channel,
                              dc_channel_callback_kind_t kind,
                              turbo_dc_open_cb on_open,
                              turbo_dc_message_cb on_message,
                              turbo_dc_close_cb on_close,
                              void *user_data,
                              void **result_user_data) {
    dc_channel_callback_command_t command;
    turbo_dc_peer_t *peer;
    if (!channel || !channel->peer) return;
    peer = channel->peer;
    if (dc_peer_acquire(peer) != 0) return;
    command.channel = channel;
    command.kind = kind;
    command.on_open = on_open;
    command.on_message = on_message;
    command.on_close = on_close;
    command.user_data = user_data;
    command.result_user_data = NULL;
    if (dc_peer_post_owner_sync(peer, dc_channel_callback_owner_task,
                                &command, NULL) == SALTS_OK &&
        result_user_data) {
        *result_user_data = command.result_user_data;
    }
    dc_peer_release(peer);
}

void turbo_dc_channel_on_open(turbo_dc_channel_t *channel, turbo_dc_open_cb cb) {
    dc_channel_update(channel, DC_CHANNEL_CALLBACK_OPEN, cb, NULL, NULL,
                      NULL, NULL);
}

void turbo_dc_channel_on_message(turbo_dc_channel_t *channel,
                                 turbo_dc_message_cb cb) {
    dc_channel_update(channel, DC_CHANNEL_CALLBACK_MESSAGE, NULL, cb, NULL,
                      NULL, NULL);
}

void turbo_dc_channel_on_close(turbo_dc_channel_t *channel, turbo_dc_close_cb cb) {
    dc_channel_update(channel, DC_CHANNEL_CALLBACK_CLOSE, NULL, NULL, cb,
                      NULL, NULL);
}

void turbo_dc_channel_set_user_data(turbo_dc_channel_t *channel, void *user_data) {
    dc_channel_update(channel, DC_CHANNEL_CALLBACK_SET_USER_DATA, NULL, NULL,
                      NULL, user_data, NULL);
}

void *turbo_dc_channel_get_user_data(turbo_dc_channel_t *channel) {
    void *result = NULL;
    dc_channel_update(channel, DC_CHANNEL_CALLBACK_GET_USER_DATA, NULL, NULL,
                      NULL, NULL, &result);
    return result;
}

static int dc_channel_send_owner_impl(
    turbo_dc_channel_t *channel,
    const void *data,
    size_t len,
    int is_binary
) {
    if (!channel || !channel->peer) {
        return -1;
    }
    if (!data) {
        dc_set_peer_error(channel->peer, TURBO_DC_ERROR_NULL_DATA, NULL);
        return -1;
    }

    sync_mutex_lock(&channel->peer->operation_mutex);
    int ready = channel->is_open && !channel->closing;
    sync_mutex_unlock(&channel->peer->operation_mutex);
    if (!ready) {
        dc_set_peer_error(channel->peer, TURBO_DC_ERROR_CHANNEL_NOT_OPEN, NULL);
        return -1;
    }

    turbo_dc_peer_t *peer = channel->peer;
    if (!peer->sctp.socket) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_INVALID_PEER_STATE, NULL);
        return -1;
    }

    uint8_t empty_payload = 0;
    const void *wire_data = data;
    size_t wire_len = len;
    uint32_t ppid;
    if (len == 0) {
        /* RFC 8831 section 6.6 represents an empty logical message as one
         * zero octet with PPID 56/57; zero-length SCTP user data is invalid. */
        ppid = is_binary ? SCTP_PPID_BINARY_EMPTY : SCTP_PPID_STRING_EMPTY;
        wire_data = &empty_payload;
        wire_len = 1u;
    } else {
        ppid = is_binary ? SCTP_PPID_BINARY : SCTP_PPID_STRING;
    }

    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags = SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = channel->id;
    spa.sendv_sndinfo.snd_ppid = htonl(ppid);

    if (!channel->config.ordered) {
        spa.sendv_sndinfo.snd_flags |= SCTP_UNORDERED;
    }

    if (channel->config.max_retransmits < 0 || channel->config.max_lifetime_ms < 0 ||
        (channel->config.max_retransmits > 0 && channel->config.max_lifetime_ms > 0)) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_SEND,
                          "retransmit and lifetime limits are mutually exclusive");
        return -1;
    }
    /* Both limits are signed int fields. Negative values were rejected above,
     * so every remaining value is representable as uint32_t; comparing an int
     * against UINT32_MAX is an always-false check on supported targets. */
    if (channel->config.max_retransmits > 0) {
        spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
        spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_RTX;
        spa.sendv_prinfo.pr_value = (uint32_t)channel->config.max_retransmits;
    } else if (channel->config.max_lifetime_ms > 0) {
        spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
        spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_TTL;
        spa.sendv_prinfo.pr_value = (uint32_t)channel->config.max_lifetime_ms;
    }

#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
    ssize_t sent = turbo_media_test_channel_sendv(
        peer->sctp.socket, wire_data, wire_len, NULL, 0, &spa, sizeof(spa),
        SCTP_SENDV_SPA, 0);
#else
    ssize_t sent = sctp_send_message(peer, wire_data, wire_len, &spa);
#endif

    if (sent < 0 || (size_t)sent != wire_len) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_SEND, NULL);
        return -1;
    }

    if (len > 0u) {
        sync_mutex_lock(&peer->operation_mutex);
        if (channel->buffered_amount <= SIZE_MAX - len) {
            channel->buffered_amount += len;
        } else {
            channel->buffered_amount = SIZE_MAX;
        }
        sync_mutex_unlock(&peer->operation_mutex);
    }

    return 0;
}

typedef struct dc_channel_send_command_s {
    turbo_dc_channel_t *channel;
    const void *data;
    size_t len;
    int is_binary;
    int result;
} dc_channel_send_command_t;

static void dc_channel_send_owner_task(void *arg1, void *arg2) {
    dc_channel_send_command_t *command = (dc_channel_send_command_t *)arg1;
    (void)arg2;
    if (!command) return;
    command->result = dc_channel_send_owner_impl(
        command->channel, command->data, command->len, command->is_binary);
}

int turbo_dc_channel_send(
    turbo_dc_channel_t *channel,
    const void *data,
    size_t len,
    int is_binary
) {
    dc_channel_send_command_t command;
    turbo_dc_peer_t *peer;
    int status;
    if (!channel || !channel->peer) return -1;
    peer = channel->peer;
    if (dc_peer_acquire(peer) != 0) return -1;
    command.channel = channel;
    command.data = data;
    command.len = len;
    command.is_binary = is_binary;
    command.result = -1;
    status = dc_peer_post_owner_sync(peer, dc_channel_send_owner_task,
                                     &command, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? command.result : -1;
}

typedef enum dc_channel_query_kind_e {
    DC_CHANNEL_QUERY_LABEL,
    DC_CHANNEL_QUERY_ID,
    DC_CHANNEL_QUERY_IS_OPEN,
    DC_CHANNEL_QUERY_BUFFERED_AMOUNT
} dc_channel_query_kind_t;

typedef struct dc_channel_query_command_s {
    turbo_dc_channel_t *channel;
    dc_channel_query_kind_t kind;
    const char *label;
    uint16_t id;
    int is_open;
    size_t buffered_amount;
} dc_channel_query_command_t;

static void dc_channel_query_owner_task(void *arg1, void *arg2) {
    dc_channel_query_command_t *query = (dc_channel_query_command_t *)arg1;
    (void)arg2;
    if (!query || !query->channel) return;
    sync_mutex_lock(&query->channel->peer->operation_mutex);
    switch (query->kind) {
        case DC_CHANNEL_QUERY_LABEL:
            query->label = query->channel->label;
            break;
        case DC_CHANNEL_QUERY_ID:
            query->id = query->channel->id;
            break;
        case DC_CHANNEL_QUERY_IS_OPEN:
            query->is_open = query->channel->is_open;
            break;
        case DC_CHANNEL_QUERY_BUFFERED_AMOUNT: {
            turbo_dc_peer_t *peer = query->channel->peer;
            size_t buffered = query->channel->buffered_amount;
            int can_query_sctp = buffered > 0u && peer->sctp.socket != NULL &&
                                 peer->sctp.callback_count == 0u;
            sync_mutex_unlock(&peer->operation_mutex);
            if (can_query_sctp && sctp_session_is_sender_dry(peer)) {
                sync_mutex_lock(&peer->operation_mutex);
                query->channel->buffered_amount = 0u;
                buffered = 0u;
                sync_mutex_unlock(&peer->operation_mutex);
            }
            query->buffered_amount = buffered;
            return;
        }
    }
    sync_mutex_unlock(&query->channel->peer->operation_mutex);
}

static int dc_channel_query(turbo_dc_channel_t *channel,
                            dc_channel_query_kind_t kind,
                            dc_channel_query_command_t *query) {
    turbo_dc_peer_t *peer;
    int status;
    if (!channel || !channel->peer || !query) return -1;
    peer = channel->peer;
    if (dc_peer_acquire(peer) != 0) return -1;
    query->channel = channel;
    query->kind = kind;
    query->label = NULL;
    query->id = 0;
    query->is_open = 0;
    query->buffered_amount = 0;
    status = dc_peer_post_owner_sync(peer, dc_channel_query_owner_task,
                                     query, NULL);
    dc_peer_release(peer);
    return status == SALTS_OK ? 0 : -1;
}

const char *turbo_dc_channel_get_label(turbo_dc_channel_t *channel) {
    dc_channel_query_command_t query;
    return dc_channel_query(channel, DC_CHANNEL_QUERY_LABEL, &query) == 0
               ? query.label : NULL;
}

uint16_t turbo_dc_channel_get_id(turbo_dc_channel_t *channel) {
    dc_channel_query_command_t query;
    return dc_channel_query(channel, DC_CHANNEL_QUERY_ID, &query) == 0
               ? query.id : 0;
}

int turbo_dc_channel_is_open(turbo_dc_channel_t *channel) {
    dc_channel_query_command_t query;
    return dc_channel_query(channel, DC_CHANNEL_QUERY_IS_OPEN, &query) == 0
               ? query.is_open : 0;
}

size_t turbo_dc_channel_buffered_amount(turbo_dc_channel_t *channel) {
    dc_channel_query_command_t query;
    return dc_channel_query(channel, DC_CHANNEL_QUERY_BUFFERED_AMOUNT, &query) == 0
               ? query.buffered_amount : 0;
}

static void dc_channel_close_owner_impl_mode(turbo_dc_channel_t *channel,
                                             int reset_outgoing) {
    turbo_dc_peer_t *peer;
    turbo_dc_close_cb on_close;
    void *user_data;
    uint16_t id;
    if (!channel || !channel->peer) return;
    peer = channel->peer;
    sync_mutex_lock(&peer->operation_mutex);
    if (channel->closing) {
        sync_mutex_unlock(&peer->operation_mutex);
        return;
    }
    channel->closing = 1;
    channel->is_open = 0;
    channel->buffered_amount = 0u;
    /* Admission reserves one reference for this once-only close scope. */
    ++channel->callback_refs;
    id = channel->id;
    if (peer_get_channel(peer, id) == channel) peer_remove_channel(peer, id);
    on_close = channel->on_close;
    user_data = channel->user_data;
    sync_mutex_unlock(&peer->operation_mutex);

    /* Native calls and user code may reenter; never hold operation_mutex. */
    if (reset_outgoing && peer->sctp.socket &&
        sctp_reset_channel_stream(peer, id) != 0)
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_SEND, "stream reset failed");
    if (on_close) on_close(channel, user_data);
    dc_channel_release(channel);
}

static void dc_channel_close_owner_impl(turbo_dc_channel_t *channel) {
    dc_channel_close_owner_impl_mode(channel, 1);
}

void dc_channel_handle_stream_reset(turbo_dc_peer_t *peer, uint16_t stream_id,
                                    int reset_outgoing) {
    turbo_dc_channel_t *channel = dc_channel_admit(peer, stream_id);
    if (!channel) return;
    dc_channel_close_owner_impl_mode(channel, reset_outgoing);
    dc_channel_release(channel);
}

void dc_channel_handle_all_streams_reset(turbo_dc_peer_t *peer,
                                         int reset_outgoing) {
    turbo_dc_channel_t **channels;
    size_t capacity;
    size_t count = 0u;
    size_t slot;
    size_t i;

    if (!peer) return;
    sync_mutex_lock(&peer->operation_mutex);
    capacity = peer->channels_initialized ? hash_map_size(&peer->channels) : 0u;
    sync_mutex_unlock(&peer->operation_mutex);
    if (capacity == 0u) return;

    channels = (turbo_dc_channel_t **)calloc(capacity, sizeof(*channels));
    if (!channels) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                          "could not snapshot channels for all-stream reset");
        return;
    }

    /* Snapshot every channel before invoking callbacks. A callback may create
     * another channel, but that new generation was not part of this reset. */
    sync_mutex_lock(&peer->operation_mutex);
    if (peer->channels_initialized) {
        for (slot = 0u;
             slot < hash_map_capacity(&peer->channels) && count < capacity;
             ++slot) {
            const uint16_t *id = (const uint16_t *)hash_map_key_at(
                &peer->channels, slot);
            turbo_dc_channel_t **entry = (turbo_dc_channel_t **)
                hash_map_value_at(&peer->channels, slot);
            turbo_dc_channel_t *channel = entry ? *entry : NULL;
            if (id && channel && !channel->closing &&
                channel->callback_refs < UINT32_MAX - 1u) {
                ++channel->callback_refs;
                channels[count++] = channel;
            }
        }
    }
    sync_mutex_unlock(&peer->operation_mutex);

    for (i = 0u; i < count; ++i) {
        dc_channel_close_owner_impl_mode(channels[i], reset_outgoing);
        dc_channel_release(channels[i]);
    }
    free(channels);
}

void dc_channel_clear_all_buffered_amount(turbo_dc_peer_t *peer) {
    size_t slot;
    if (!peer) return;
    sync_mutex_lock(&peer->operation_mutex);
    if (peer->channels_initialized) {
        for (slot = 0u; slot < hash_map_capacity(&peer->channels); ++slot) {
            turbo_dc_channel_t **entry = (turbo_dc_channel_t **)
                hash_map_value_at(&peer->channels, slot);
            turbo_dc_channel_t *channel = entry ? *entry : NULL;
            if (channel) {
                channel->buffered_amount = 0u;
            }
        }
    }
    sync_mutex_unlock(&peer->operation_mutex);
}

static void dc_channel_close_owner_task(void *arg1, void *arg2) {
    (void)arg2;
    dc_channel_close_owner_impl((turbo_dc_channel_t *)arg1);
}

void turbo_dc_channel_close(turbo_dc_channel_t *channel) {
    turbo_dc_peer_t *peer;
    if (!channel || !channel->peer) return;
    peer = channel->peer;
    if (dc_peer_acquire(peer) != 0) return;
    (void)dc_peer_post_owner_sync(peer, dc_channel_close_owner_task,
                                  channel, NULL);
    dc_peer_release(peer);
}

/* ============================================================================
 * Utility Functions
 * ============================================================================ */

turbo_dc_channel_config_t turbo_dc_default_channel_config(void) {
    turbo_dc_channel_config_t config = {
        .ordered = 1,
        .max_retransmits = 0,
        .max_lifetime_ms = 0,
        .protocol = NULL
    };
    return config;
}

void turbo_dc_handle_timers(void) {
    /* A process-global SCTP timer can emit for any peer. Never pump from
     * a DataChannel owner that another peer's callback might need. */
    if (!g_dc_transport_owner)
        sctp_global_handle_timers();
}
