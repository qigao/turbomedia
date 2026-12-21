#include "browser.h"
#include "rtc_leg.h"

#include <chttp_app/application.h>
#include <core/clock.h>
#include <core/tlog.h>
#include <errno.h>
#include <json_parser.h>
#include <stdlib.h>
#include <string.h>
#include <threads/threads.h>

enum {
    WS_MESSAGE_BYTES = GATEWAY_SDP_BYTES + 4096,
    WS_CONNECTION_CAPACITY = 16,
    WS_COMMAND_QUEUE_CAPACITY = 8,
    WS_EVENT_CAPACITY = 16,
    WS_TIMEOUT_MS = 5000, WS_PING_INTERVAL_MS = 2000
};

typedef struct browser_session {
    gateway_browser *browser;
    chttp_server_websocket_session session;
    tstr pending[WS_COMMAND_QUEUE_CAPACITY];
    unsigned pending_head;
    unsigned pending_count;
    uint64_t generation;
    uint64_t authorized_generation;
    uint64_t owner_generation;
    uint64_t opened_at;
    uint64_t next_ping_at;
    int attached;
} browser_session;

struct gateway_browser {
    gateway_browser_config config;
    chttp_application application;
    salts_configurator_provider_binding provider;
    salts_configurator_deployment deployment;
    chttp_websocket_endpoint endpoint;
    chttp_controller controller;
    cnet_tls_server_config tls;
    sync_mutex_t lock;
    browser_session sessions[WS_CONNECTION_CAPACITY];
    uint64_t next_generation;
    int running;
};

cmeta_reflect_data(gateway_browser, "turbomedia.sip_gateway.Browser",
                   cmeta_field(int, running));
cmeta_component_empty(TurboSipGatewayBrowser);

static cmeta_status provider_create(void *user, const cmeta_data_desc *data, const void *config,
                                    const salts_configurator_dependency *deps, size_t count,
                                    cmeta_object_ref *out)
{
    (void)data;
    (void)config;
    (void)deps;
    return count ? CMETA_INVALID_ARGUMENT :
        cmeta_object_borrow(out, user, cmeta_reflected_data(gateway_browser), NULL);
}

static int same_session(const chttp_server_websocket_session *left,
                        const chttp_server_websocket_session *right)
{
    return left->impl == right->impl && left->connection_slot == right->connection_slot &&
           left->connection_generation == right->connection_generation &&
           left->stream_id == right->stream_id;
}

static void clear_pending_commands(browser_session *slot)
{
    while (slot->pending_count) {
        tstr_free(slot->pending[slot->pending_head]);
        slot->pending[slot->pending_head] = NULL;
        slot->pending_head = (slot->pending_head + 1u) % WS_COMMAND_QUEUE_CAPACITY;
        --slot->pending_count;
    }
    slot->pending_head = 0;
}

static void terminal(void *user, const chttp_response_outcome *outcome)
{
    browser_session *slot = user;
    gateway_browser *browser = slot->browser;
    (void)outcome;
    sync_mutex_lock(&browser->lock);
    slot->attached = 0;
    slot->authorized_generation = 0;
    clear_pending_commands(slot);
    sync_mutex_unlock(&browser->lock);
}

CHTTP_ACTION(sip_gateway_open);
int sip_gateway_open(void *user, const chttp_invocation *invocation)
{
    gateway_browser *browser = user;
    const chttp_server_request_view *request = chttp_invocation_request(invocation);
    const char *origin = request ? chttp_server_request_header(request, "Origin") : NULL;
    if (!origin || strcmp(origin, browser->config.origin) != 0)
        return chttp_invocation_respond(invocation, 403, NULL, NULL, 0);

    sync_mutex_lock(&browser->lock);
    browser_session *slot = NULL;
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i) {
        if (!browser->sessions[i].attached) {
            slot = &browser->sessions[i];
            break;
        }
    }
    if (!slot || !browser->running || browser->next_generation == UINT64_MAX) {
        sync_mutex_unlock(&browser->lock);
        return chttp_invocation_respond(invocation, 503, NULL, NULL, 0);
    }
    int status = chttp_invocation_websocket_attach(invocation, &slot->session, terminal, slot);
    if (status == SALTS_OK) {
        slot->opened_at = monotonic_ms();
        slot->next_ping_at = slot->opened_at + WS_PING_INTERVAL_MS;
        slot->attached = 1;
        slot->generation = ++browser->next_generation;
    }
    sync_mutex_unlock(&browser->lock);
    return status == SALTS_OK ? chttp_invocation_websocket_accept(invocation) : status;
}

static int token_matches(const char *token, const void *data, size_t size)
{
    unsigned difference = 0;
    if (strlen(token) != size)
        return 0;
    const unsigned char *provided = data;
    for (size_t i = 0; i < size; ++i)
        difference |= (unsigned char)token[i] ^ provided[i];
    return difference == 0;
}

static void send_session_error(const chttp_server_websocket_session *session, int code)
{
    json_value_t *message = json_create_object();
    int valid = message && json_object_set_string(message, "type", "error") &&
                json_object_set_number(message, "code", code);
    size_t len = 0;
    char *wire = valid ? json_serialize(message, &len) : NULL;
    if (wire && len <= WS_MESSAGE_BYTES)
        (void)chttp_server_websocket_send_text(session, wire, len);
    json_serialize_free(wire);
    json_free(message);
}

CHTTP_WEBSOCKET_EVENT_ACTION(sip_gateway_message);
int sip_gateway_message(void *user, const chttp_websocket_event_view *scope)
{
    gateway_browser *browser = user;
    const chttp_websocket_event *event = scope->event;
    if (event->kind != CHTTP_WEBSOCKET_EVENT_MESSAGE)
        return SALTS_OK;
    const chttp_server_websocket_session session = *scope->peer;
    int abort = 0;
    int overflow = 0;
    sync_mutex_lock(&browser->lock);
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i) {
        browser_session *slot = &browser->sessions[i];
        if (!slot->attached || !same_session(&session, &slot->session))
            continue;
        if (event->message_type != CHTTP_WEBSOCKET_MESSAGE_TEXT || !event->size ||
            event->size > WS_MESSAGE_BYTES) {
            abort = 1;
        } else if (!slot->authorized_generation) {
            unsigned authorized_count = 0;
            for (unsigned j = 0; j < WS_CONNECTION_CAPACITY; ++j)
                if (browser->sessions[j].attached && browser->sessions[j].authorized_generation)
                    ++authorized_count;
            if (authorized_count < GATEWAY_MAX_CALLS &&
                token_matches(browser->config.token, event->data, event->size))
                slot->authorized_generation = slot->generation;
            else
                abort = 1;
        } else if (slot->pending_count >= WS_COMMAND_QUEUE_CAPACITY) {
            overflow = 1;
        } else {
            tstr wire = tstr_new_len(event->data, event->size);
            if (!wire) {
                overflow = 1;
            } else {
                const unsigned tail = (slot->pending_head + slot->pending_count) %
                                      WS_COMMAND_QUEUE_CAPACITY;
                slot->pending[tail] = wire;
                ++slot->pending_count;
            }
        }
        if (abort)
            slot->authorized_generation = 0;
        break;
    }
    sync_mutex_unlock(&browser->lock);
    if (overflow)
        send_session_error(&session, -EBUSY);
    else if (abort)
        (void)chttp_server_websocket_abort(&session);
    return SALTS_OK;
}

static int set_string_view(json_value_t *object, const char *key, vstr view)
{
    if (!view.len) return 1;
    json_value_t *value = json_create_string_n(view.data, view.len);
    if (value && json_object_add_checked(object, key, value)) return 1;
    json_free(value);
    return 0;
}

static int set_caller_id(json_value_t *message, const gateway_event *incoming)
{
    if (!incoming || (!incoming->caller_restricted &&
                      !incoming->caller_number.len && !incoming->caller_name.len))
        return 1;
    json_value_t *caller = json_create_object();
    if (caller &&
        (incoming->caller_restricted ? json_object_set_bool(caller, "private", true) :
            set_string_view(caller, "number", incoming->caller_number) &&
            set_string_view(caller, "name", incoming->caller_name)) &&
        json_object_add_checked(message, "caller", caller))
        return 1;
    json_free(caller);
    return 0;
}

static void send_message(gateway_browser *browser, uint64_t generation,
                         const char *type, uint64_t id, int code, vstr sdp, char digit,
                         const gateway_event *incoming)
{
    chttp_server_websocket_session session = {0};
    sync_mutex_lock(&browser->lock);
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i) {
        const browser_session *slot = &browser->sessions[i];
        if (slot->attached && generation && slot->authorized_generation == generation) {
            session = slot->session;
            break;
        }
    }
    sync_mutex_unlock(&browser->lock);
    if (!session.impl)
        return;

    json_value_t *message = json_create_object();
    int valid = message && json_object_set_string(message, "type", type);
    if (valid && id) {
        json_value_t *call_id = json_create_uint64(id);
        valid = call_id && json_object_add_checked(message, "call_id", call_id);
        if (!valid)
            json_free(call_id);
    }
    if (valid && code)
        valid = json_object_set_number(message, "code", code);
    if (valid && sdp.len)
        valid = set_string_view(message, "sdp", sdp);
    if (valid && digit) {
        const char value[] = { digit, '\0' };
        valid = json_object_set_string(message, "digit", value);
    }
    if (valid)
        valid = set_caller_id(message, incoming);
    size_t len = 0;
    char *wire = valid ? json_serialize(message, &len) : NULL;
    if (!wire || len > WS_MESSAGE_BYTES ||
        chttp_server_websocket_send_text(&session, wire, len) != SALTS_OK)
        (void)chttp_server_websocket_abort(&session);
    json_serialize_free(wire);
    json_free(message);
}

void gateway_browser_event(void *user, const gateway_event *event)
{
    gateway_browser *browser = user;
    static const char *const types[] = {
        [GATEWAY_INCOMING] = "incoming", [GATEWAY_ANSWER] = "answer",
        [GATEWAY_RINGING] = "ringing", [GATEWAY_CONNECTED] = "connected",
        [GATEWAY_DTMF] = "dtmf", [GATEWAY_ENDED] = "ended"
    };
    send_message(browser, event->browser_id, types[event->type], event->call_id,
                 event->sip_code, event->sdp, event->digit,
                 event->type == GATEWAY_INCOMING ? event : NULL);
}

static int call_id_from_json(const json_value_t *message, uint64_t *out)
{
    size_t len = 0;
    const char *text = json_number_text(json_object_get(message, "call_id"), &len);
    uint64_t id = 0;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9')
            return 0;
        unsigned digit = (unsigned)(text[i] - '0');
        if (id > (UINT64_MAX - digit) / 10u)
            return 0;
        id = id * 10u + digit;
    }
    if (!id)
        return 0;
    *out = id;
    return 1;
}

static void handle_command(gateway_browser *browser, sip_gateway *gateway, uint64_t generation, tstr wire)
{
    json_value_t *message = json_parse(wire, tstr_len(wire));
    vstr type = json_get_string_v(message, "type");
    uint64_t id = 0;
    int status = 0;
    if (vstr_eq(type, vstr_from_cstr("dial"))) {
        status = gateway_dial(gateway, generation, json_get_string_v(message, "number"),
                               json_get_string_v(message, "sdp"), &id);
    } else if (call_id_from_json(message, &id)) {
        if (vstr_eq(type, vstr_from_cstr("accept"))) {
            status = gateway_accept(gateway, generation, id, json_get_string_v(message, "sdp"));
        } else if (vstr_eq(type, vstr_from_cstr("hangup"))) {
            status = gateway_hangup(gateway, generation, id);
        } else if (vstr_eq(type, vstr_from_cstr("dtmf"))) {
            vstr digit = json_get_string_v(message, "digit");
            status = digit.len == 1 ? gateway_dtmf(gateway, generation, id, digit.data[0]) : -1;
        } else {
            status = -1;
        }
    } else {
        status = -1;
    }
    send_message(browser, generation, status ? "error" : "accepted", id, status, (vstr){0}, 0, NULL);
    json_free(message);
}

static void poll_browser_session(browser_session *slot, sip_gateway *gateway)
{
    gateway_browser *browser = slot->browser;
    tstr commands[WS_COMMAND_QUEUE_CAPACITY];
    unsigned command_count = 0;
    sync_mutex_lock(&browser->lock);
    const uint64_t authorized = slot->authorized_generation;
    const uint64_t now = monotonic_ms();
    const int timed_out = slot->attached && !authorized &&
                          now - slot->opened_at >= WS_TIMEOUT_MS;
    const int ping = authorized && now >= slot->next_ping_at;
    if (ping)
        slot->next_ping_at = now + WS_PING_INTERVAL_MS;
    const chttp_server_websocket_session session = slot->session;
    while (slot->pending_count && command_count < WS_COMMAND_QUEUE_CAPACITY) {
        commands[command_count++] = slot->pending[slot->pending_head];
        slot->pending[slot->pending_head] = NULL;
        slot->pending_head = (slot->pending_head + 1u) % WS_COMMAND_QUEUE_CAPACITY;
        --slot->pending_count;
    }
    if (!slot->pending_count)
        slot->pending_head = 0;
    sync_mutex_unlock(&browser->lock);

    if (timed_out)
        (void)chttp_server_websocket_abort(&session);
    if (ping)
        (void)chttp_server_websocket_send_ping(&session, NULL, 0);
    if (authorized != slot->owner_generation) {
        if (slot->owner_generation)
            (void)gateway_set_session(gateway, slot->owner_generation, 0);
        slot->owner_generation = 0;
        if (authorized && gateway_set_session(gateway, authorized, 1) == 0) {
            slot->owner_generation = authorized;
            send_message(browser, authorized, "ready", 0, 0, (vstr){0}, 0, NULL);
        }
    }
    for (unsigned i = 0; i < command_count; ++i) {
        if (slot->owner_generation)
            handle_command(browser, gateway, slot->owner_generation, commands[i]);
        tstr_free(commands[i]);
    }
}

int gateway_browser_poll(gateway_browser *browser, sip_gateway *gateway)
{
    chttp_server_stats stats;
    if (chttp_application_stats(&browser->application, &stats) != SALTS_OK || !stats.running)
        return -1;
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i)
        poll_browser_session(&browser->sessions[i], gateway);
    return 0;
}

gateway_browser *gateway_browser_start(const gateway_browser_config *config)
{
    if (!config || !config->host || !config->origin || !*config->origin ||
        !config->token || strlen(config->token) < 32u || strlen(config->token) > 256u ||
        (!!config->cert != !!config->key) ||
        (!config->cert && strcmp(config->host, "127.0.0.1") != 0))
        return NULL;
    gateway_browser *browser = calloc(1, sizeof(*browser));
    if (!browser)
        return NULL;
    browser->config = *config;
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i)
        browser->sessions[i].browser = browser;
    sync_mutex_init(&browser->lock);
    browser->running = 1;
    chttp_application_config app = chttp_application_config_default();
    app.http.host = config->host;
    app.http.port = config->port;
    app.http.backlog = WS_CONNECTION_CAPACITY;
#if defined(_WIN32)
    app.http.network.backend = NATIVE_IO_BACKEND_IOCP;
#else
    app.http.network.backend = NATIVE_IO_BACKEND_EPOLL;
#endif
    app.http.network.connection_capacity = WS_CONNECTION_CAPACITY;
    app.http.network.receive_buffer_bytes = WS_MESSAGE_BYTES + 64u;
    app.http.network.max_send_bytes = WS_MESSAGE_BYTES + 64u;
    /* Bound idle reads before upgrade. Authenticated WebSockets answer the
     * periodic PING automatically and refresh that same network deadline. */
    app.http.network.read_timeout_ms = WS_TIMEOUT_MS;
    app.deadlines.headers_ms = WS_TIMEOUT_MS;
    app.deadlines.body_ms = WS_TIMEOUT_MS;
    app.http.route_capacity = 1;
    app.http.enable_http2 = 0;
    app.http.h2_stream_capacity = 0;
    app.http.h2_input_buffer_bytes = 0;
    app.http.h2_output_buffer_bytes = 0;
    app.http.h2_hpack_dynamic_table_bytes = 0;
    app.http.h2_max_settings_count = 0;
    if (config->cert) {
        browser->tls = (cnet_tls_server_config){
            .size = sizeof(browser->tls), .cert_file = config->cert, .key_file = config->key,
            .security_profile = config->tls_profile
        };
        app.http.tls = &browser->tls;
        app.http.network.tls_io_buffer_bytes = CNET_TLS_MIN_IO_BUFFER_BYTES;
        app.http.network.tls_handshake_timeout_ms = WS_TIMEOUT_MS;
    }
    browser->provider = (salts_configurator_provider_binding){
        sizeof(browser->provider), SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION,
        cmeta_component_meta(TurboSipGatewayBrowser), browser, NULL, provider_create, NULL, NULL
    };
    browser->deployment = (salts_configurator_deployment){ &browser->provider, NULL, NULL };
    browser->endpoint = (chttp_websocket_endpoint){
        .opening = CHTTP_GET("/call", sip_gateway_open),
        .event_abi = FunctionAbi(sip_gateway_message), .event = sip_gateway_message,
        .event_capacity = WS_EVENT_CAPACITY, .max_frame_bytes = WS_MESSAGE_BYTES,
        .max_message_bytes = WS_MESSAGE_BYTES, .max_buffered_input_bytes = WS_MESSAGE_BYTES + 64u
    };
    browser->controller = (chttp_controller){
        .component_id = "TurboSipGatewayBrowser", .receiver = cmeta_reflected_data(gateway_browser),
        .websockets = &browser->endpoint, .websocket_count = 1
    };
    app.workers.workers = 1;
    app.workers.capacity = WS_CONNECTION_CAPACITY;
    app.workers.retained_bytes = WS_CONNECTION_CAPACITY * (WS_EVENT_CAPACITY * WS_MESSAGE_BYTES + 65536u);
    app.components = &browser->deployment;
    app.component_count = 1;
    app.dependency_capacity = 1;
    app.controllers = &browser->controller;
    app.controller_count = 1;

    int status = chttp_application_init(&browser->application, &app);
    if (status == SALTS_OK)
        status = chttp_application_start(&browser->application);
    if (status != SALTS_OK) {
        TLOG_ERRORF("SIP gateway WebSocket start failed with status {}", status);
        (void)gateway_browser_close(browser);
        return NULL;
    }
    return browser;
}

uint16_t gateway_browser_port(gateway_browser *browser)
{
    uint16_t port = 0;
    (void)chttp_application_port(&browser->application, &port);
    return port;
}

int gateway_browser_close(gateway_browser *browser)
{
    if (!browser)
        return 0;
    sync_mutex_lock(&browser->lock);
    browser->running = 0;
    sync_mutex_unlock(&browser->lock);
    if (browser->application.impl)
        (void)chttp_application_close(&browser->application, WS_TIMEOUT_MS);
    if (browser->application.impl)
        return -1;
    for (unsigned i = 0; i < WS_CONNECTION_CAPACITY; ++i)
        clear_pending_commands(&browser->sessions[i]);
    sync_mutex_destroy(&browser->lock);
    free(browser);
    return 0;
}
