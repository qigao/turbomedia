#include "trunk_tls.h"
#include "sip-message.h"

#include <core/clock.h>
#include <core/fmt.h>
#include <core/tlog.h>
#include <crypto/symmetric.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
    TLS_TRUNK_INBOUND = GATEWAY_MAX_CALLS,
    TLS_TRUNK_CONNECTIONS = TLS_TRUNK_INBOUND + 1,
    TLS_TRUNK_CONNECT_MS = 5000,
    TLS_TRUNK_FRAME_MS = 5000,
    TLS_TRUNK_RETRY_MS = 1000,
    TLS_TRUNK_STOP_MS = 2000
};

typedef struct trunk_stream {
    struct gateway_trunk_tls *trunk;
    cnet_connection connection;
    size_t used;
    size_t expected;
    uint64_t frame_deadline;
    int ready;
    uint8_t frame[SIP_DATAGRAM_MAX_BYTES];
} trunk_stream;

typedef struct trunk_send_frame {
    size_t size;
    uint8_t data[];
} trunk_send_frame;

struct gateway_trunk_tls {
    cnet_client io;
    cnet_listener listener;
    cnet_tls_client dial_tls;
    cnet_tls_server accept_tls;
    cnet_datagram_peer peer;
    const char *peer_host;
    const char *peer_sha256;
    tstr uri;
    turbo_sip_client_t *sip;
    uint64_t next_dial;
    int require_sdes;
    int stopping;
    trunk_stream dial;
    trunk_stream accepted[TLS_TRUNK_INBOUND];
};

static uint64_t stream_route(cnet_connection connection)
{
    return (uint64_t)connection.generation << 32 | connection.slot;
}

static void close_stream(trunk_stream *stream)
{
    if (stream->trunk->require_sdes)
        salts_crypto_clear(stream->frame, stream->used);
    stream->ready = 0;
    (void)cnet_close(&stream->trunk->io, stream->connection);
}

static void stream_state(void *user, cnet_connection connection, cnet_connection_state state,
                         const cnet_error *error)
{
    trunk_stream *stream = user;
    gateway_trunk_tls *trunk = stream->trunk;
    if (state == CNET_CONNECTION_CONNECTED) {
        char digest[CNET_TLS_PEER_CERTIFICATE_SHA256_CAPACITY];
        if (cnet_tls_peer_certificate_sha256(&trunk->io, connection, digest) != SALTS_OK ||
            !vstr_ieq(vstr_from_cstr(digest), vstr_from_cstr(trunk->peer_sha256))) {
            TLOG_WARN("SIP TLS peer certificate fingerprint did not match");
            close_stream(stream);
        } else if (cnet_receive(&trunk->io, connection, 1) == SALTS_OK) {
            stream->ready = 1;
            char version[32];
            size_t version_size;
            if (cnet_tls_negotiated_version(&trunk->io, connection, version, sizeof(version),
                                            &version_size) == SALTS_OK)
                TLOG_INFOF("SIP trunk {} TLS peer verified with {}",
                           stream == &trunk->dial ? "outbound" : "inbound", version);
        } else {
            close_stream(stream);
        }
    } else if (state == CNET_CONNECTION_FAILED || state == CNET_CONNECTION_CLOSED) {
        stream->connection = (cnet_connection){0};
        stream->ready = 0;
        if (trunk->require_sdes)
            salts_crypto_clear(stream->frame, stream->used);
        stream->used = stream->expected = 0;
        if (stream == &trunk->dial)
            trunk->next_dial = monotonic_ms() + TLS_TRUNK_RETRY_MS;
        if (state == CNET_CONNECTION_FAILED && error)
            TLOG_WARNF("SIP TLS connection failed at {} with {}", error->stage, error->status);
    }
}

static int consume_messages(trunk_stream *stream)
{
    gateway_trunk_tls *trunk = stream->trunk;
    while (stream->used > 0) {
        size_t consumed;
        if (stream->expected == 0 && stream->frame[0] == '\r') {
            if (stream->used < 2)
                return 0;
            if (stream->frame[1] != '\n')
                return -EPROTO;
            consumed = 2; /* RFC 3261 leading CRLF. */
        } else {
            if (stream->expected == 0) {
                int bytes = sip_message_stream_size(stream->frame, stream->used);
                if (bytes <= 0)
                    return bytes;
                stream->expected = (size_t)bytes;
            }
            if (stream->used < stream->expected)
                return 0;
            consumed = stream->expected;
            (void)turbo_sip_client_input_stream(trunk->sip, stream->frame, consumed,
                trunk->peer_host, stream_route(stream->connection));
            stream->expected = 0;
        }
        stream->used -= consumed;
        memmove(stream->frame, stream->frame + consumed, stream->used);
        if (trunk->require_sdes)
            salts_crypto_clear(stream->frame + stream->used, consumed);
        if (stream->used)
            stream->frame_deadline = monotonic_ms() + TLS_TRUNK_FRAME_MS;
    }
    return 0;
}

static void receive_stream(void *user, cnet_connection connection, const cnet_receive_view *view)
{
    trunk_stream *stream = user;
    for (size_t offset = 0; stream->ready && offset < view->size;) {
        if (!stream->used)
            stream->frame_deadline = monotonic_ms() + TLS_TRUNK_FRAME_MS;
        size_t bytes = sizeof(stream->frame) - stream->used;
        if (bytes > view->size - offset)
            bytes = view->size - offset;
        memcpy(stream->frame + stream->used, (const uint8_t *)view->data + offset, bytes);
        stream->used += bytes;
        offset += bytes;
        if (consume_messages(stream) || stream->used == sizeof(stream->frame)) {
            TLOG_WARN("SIP TLS peer sent invalid or oversized message framing");
            close_stream(stream);
            return;
        }
    }
    if (stream->ready && cnet_receive(&stream->trunk->io, connection, 1) != SALTS_OK)
        close_stream(stream);
}

static cnet_observer observer_for(trunk_stream *stream)
{
    return (cnet_observer){.on_state = stream_state, .on_receive = receive_stream, .user = stream};
}

static int accept_peer(gateway_trunk_tls *trunk)
{
    cnet_accepted_stream accepted = CNET_ACCEPTED_STREAM_INIT;
    const int status = cnet_listener_accept_detached(&trunk->listener, &accepted);
    if (status == SALTS_ETIMEDOUT)
        return 0;
    if (status != SALTS_OK)
        return status;
    if (accepted.peer.family == trunk->peer.family &&
        memcmp(accepted.peer.address, trunk->peer.address, 4) == 0) {
        for (unsigned i = 0; i < TLS_TRUNK_INBOUND; ++i) {
            trunk_stream *slot = &trunk->accepted[i];
            if (slot->connection.generation)
                continue;
            cnet_observer observer = observer_for(slot);
            const int result = cnet_client_adopt_accepted_tls(&trunk->io, &accepted,
                &trunk->accept_tls, &observer, &slot->connection);
            if (result != SALTS_OK)
                TLOG_WARNF("SIP TLS peer could not be admitted with status {}", result);
            return 0;
        }
    }
    return cnet_accepted_stream_close(&accepted);
}

gateway_trunk_tls *gateway_trunk_tls_open(const gateway_config *config,
    const cnet_datagram_peer *peer, native_io_backend_kind backend, uint16_t *port)
{
    const gateway_trunk_tls_config *security = &config->trunk_tls;
    if (!security->cert || !security->key || !security->ca || !security->peer_name ||
        !*security->peer_name || !security->peer_sha256 || strlen(security->peer_sha256) != 64 ||
        strspn(security->peer_sha256, "0123456789abcdefABCDEF") != 64) {
        TLOG_ERROR("SIP TLS needs CERT, KEY, CA, PEER_NAME and a 64-digit PEER_SHA256");
        return NULL;
    }
    cnet_tls_protocol_version version = CNET_TLS_PROTOCOL_VERSION_DEFAULT;
    if (security->version) {
        if (strcmp(security->version, "1.2") == 0)
            version = CNET_TLS_PROTOCOL_VERSION_1_2;
        else if (strcmp(security->version, "1.3") == 0)
            version = CNET_TLS_PROTOCOL_VERSION_1_3;
        else {
            TLOG_ERROR("Invalid SIP trunk TLS version. Expected 1.2 or 1.3.");
            return NULL;
        }
    }
    gateway_trunk_tls *trunk = calloc(1, sizeof(*trunk));
    if (!trunk)
        return NULL;
    trunk->peer = *peer;
    trunk->peer_host = config->trunk_host;
    trunk->peer_sha256 = security->peer_sha256;
    trunk->require_sdes = config->require_sdes;
    trunk->dial.trunk = trunk;
    for (unsigned i = 0; i < TLS_TRUNK_INBOUND; ++i)
        trunk->accepted[i].trunk = trunk;
    trunk->uri = tstr_format("tls://{}:{}", config->trunk_host, (unsigned)config->trunk_port);
    const cnet_tls_client_config dial = {
        .size = sizeof(dial), .ca_file = security->ca, .cert_file = security->cert,
        .key_file = security->key, .server_name = security->peer_name,
        .minimum_version = version, .maximum_version = version
    };
    const cnet_tls_server_config accept = {
        .size = sizeof(accept), .ca_file = security->ca, .cert_file = security->cert,
        .key_file = security->key, .client_auth = CNET_TLS_CLIENT_AUTH_REQUIRED,
        .minimum_version = version, .maximum_version = version
    };
    const cnet_client_config io = {
        .backend = backend, .connection_capacity = TLS_TRUNK_CONNECTIONS, .command_capacity = 32,
        .request_capacity = 64, .completion_batch_capacity = 64, .event_capacity = 64,
        .max_send_bytes = SIP_DATAGRAM_MAX_BYTES, .receive_buffer_bytes = SIP_DATAGRAM_MAX_BYTES,
        .connect_timeout_ms = TLS_TRUNK_CONNECT_MS, .write_timeout_ms = TLS_TRUNK_CONNECT_MS,
        .tls_io_buffer_bytes = CNET_TLS_MIN_IO_BUFFER_BYTES, .tls_handshake_timeout_ms = TLS_TRUNK_CONNECT_MS,
        .send_limits = {.connection_operations = 8}
    };
    const cnet_listener_config listener = {
        .backend = backend, .host = config->sip_host, .port = config->sip_port, .backlog = TLS_TRUNK_INBOUND
    };
    if (trunk->uri && cnet_tls_client_init(&trunk->dial_tls, &dial) == SALTS_OK &&
        cnet_tls_server_init(&trunk->accept_tls, &accept) == SALTS_OK &&
        cnet_client_init(&trunk->io, &io) == SALTS_OK &&
        cnet_listener_init(&trunk->listener, &listener) == SALTS_OK &&
        cnet_listener_port(&trunk->listener, port) == SALTS_OK)
        return trunk;
    if (gateway_trunk_tls_close(trunk))
        TLOG_ERROR("SIP TLS initialization cleanup did not settle");
    return NULL;
}

int gateway_trunk_tls_poll(gateway_trunk_tls *trunk, turbo_sip_client_t *client)
{
    trunk->sip = client;
    const uint64_t now = monotonic_ms();
    if (!trunk->stopping) {
        int status = accept_peer(trunk);
        if (status != SALTS_OK)
            return status;
        if (!trunk->dial.connection.generation && now >= trunk->next_dial) {
            const cnet_connect_options opts = {
                .uri = trunk->uri, .observer = observer_for(&trunk->dial), .tls_client = &trunk->dial_tls
            };
            trunk->next_dial = now + TLS_TRUNK_RETRY_MS;
            status = cnet_connect(&trunk->io, &opts, &trunk->dial.connection);
            if (status != SALTS_OK)
                TLOG_WARNF("SIP TLS dial admission failed with status {}", status);
        }
    }
    if (trunk->dial.ready && trunk->dial.used && now >= trunk->dial.frame_deadline)
        close_stream(&trunk->dial);
    for (unsigned i = 0; i < TLS_TRUNK_INBOUND; ++i) {
        trunk_stream *stream = &trunk->accepted[i];
        if (stream->ready && stream->used && now >= stream->frame_deadline)
            close_stream(stream);
    }
    size_t events;
    return cnet_client_poll(&trunk->io, 0, &events);
}

int gateway_trunk_tls_ready(const gateway_trunk_tls *trunk)
{
    return trunk->dial.ready;
}

static void release_send_frame(void *data, void *user)
{
    trunk_send_frame *frame = user;
    salts_crypto_clear(data, frame->size);
    free(frame);
}

static mem_buffer_t *copy_send_frame(const void *packet, size_t bytes, int sensitive)
{
    if (sensitive) {
        trunk_send_frame *frame = malloc(sizeof(*frame) + bytes);
        if (!frame) return NULL;
        frame->size = bytes;
        mem_buffer_t *buffer = mem_wrap_external(frame->data, bytes, release_send_frame, frame);
        if (!buffer) {
            free(frame);
            return NULL;
        }
        memcpy(frame->data, packet, bytes);
        return buffer;
    }
    mem_buffer_t *buffer = mem_get_buffer(mem_global(), bytes);
    if (buffer) {
        memcpy(mem_buffer_data(buffer), packet, bytes);
        mem_set_used(buffer, bytes);
    }
    return buffer;
}

int gateway_trunk_tls_send(gateway_trunk_tls *trunk, uint64_t route, const void *packet, size_t bytes)
{
    trunk_stream *stream = &trunk->dial;
    if (route && route != stream_route(stream->connection)) {
        stream = NULL;
        for (unsigned i = 0; i < TLS_TRUNK_INBOUND; ++i)
            if (route == stream_route(trunk->accepted[i].connection)) {
                stream = &trunk->accepted[i];
                break;
            }
    }
    if (!stream || !stream->ready)
        return -ENOTCONN;
    if (!bytes || bytes > SIP_DATAGRAM_MAX_BYTES)
        return -EINVAL;
    mem_buffer_t *buffer = copy_send_frame(packet, bytes, trunk->require_sdes);
    if (!buffer)
        return -ENOMEM;
    const int status = cnet_send_buffer(&trunk->io, stream->connection, buffer);
    mem_buffer_release(buffer);
    return status;
}

void gateway_trunk_tls_stop_admission(gateway_trunk_tls *trunk)
{
    trunk->stopping = 1;
}

int gateway_trunk_tls_close(gateway_trunk_tls *trunk)
{
    if (!trunk)
        return 0;
    if (trunk->listener.impl && cnet_listener_close(&trunk->listener) != SALTS_OK)
        return -EIO;
    if (trunk->io.impl && (cnet_client_stop(&trunk->io, TLS_TRUNK_STOP_MS) != SALTS_OK ||
                           cnet_client_destroy(&trunk->io) != SALTS_OK))
        return -EIO;
    if (trunk->accept_tls.impl && cnet_tls_server_destroy(&trunk->accept_tls) != SALTS_OK)
        return -EIO;
    if (trunk->dial_tls.impl && cnet_tls_client_destroy(&trunk->dial_tls) != SALTS_OK)
        return -EIO;
    tstr_free(trunk->uri);
    if (trunk->require_sdes) {
        salts_crypto_clear(trunk->dial.frame, sizeof(trunk->dial.frame));
        salts_crypto_clear(trunk->accepted, sizeof(trunk->accepted));
    }
    free(trunk);
    return 0;
}
