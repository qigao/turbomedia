#include "rtc_leg_internal.h"

#include "ivr_room_revocation.h"
#include "turbo_http_media_client.h"
#include "turbo_media_call_grant.h"
#include "turbo_media_ids.h"
#include <core/clock.h>
#include <core/fmt.h>
#include <core/tlog.h>
#include <json_parser.h>
#include <string.h>

enum {
    REQUEST_MS = 4000, CONNECT_MS = 8000, CLOSE_MS = 8000,
    PROMPT_PENDING_MS = 1000, CONTROL_POLL_MS = 150, LIVE_POLL_MS = 750,
    MEDIA_POLL_MS = 5, DIGIT_BITS = 8, DIGIT_MASK = 255
};

/* The desk controller owns RoomService I/O and both transport lifetimes.
 * The audio publisher never waits for an HTTP poll. Its call and transport
 * are immutable from thread creation to join. */
typedef struct desk_call {
    gateway_rtc_leg *leg;
    turbo_http_media_client_t *control;
    ivr_call_ref_t call;
    ivr_whep_transport_t *rx;
    ivr_whip_transport_t *tx;
    sync_thread_t sender;
    int sending;
    int listening;
    int loopback;
    char interaction[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char offer[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char listener[TURBO_PARTICIPANT_ID_MAX];
    const char *operation;
    int status;
    json_value_t *reply;
} desk_call;

static int valid_id(const char *value, size_t capacity)
{
    return turbo_media_path_id_valid(value, capacity) &&
           strcmp(value, ".") && strcmp(value, "..");
}

static int valid_token(const char *token)
{
    return token && *token && token[strspn(token,
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.")] == '\0';
}

static int client_for(const char *url, const char *token, turbo_http_media_client_t **client)
{
    turbo_http_media_client_config_t config = TURBO_HTTP_MEDIA_CLIENT_CONFIG_INIT;
    config.base_url = url;
    config.media_token = token;
    config.timeout_ms = REQUEST_MS;
    config.allow_plaintext_loopback = 1;
    return turbo_http_media_client_create(&config, client);
}

int gateway_desk_config_valid(const gateway_desk_config *config, unsigned capacity)
{
    if (config->caller_lookup != 0 && config->caller_lookup != 1) return 0;
    int enabled = config->control_url || config->sfu_url || config->room || config->caller_lookup;
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i)
        enabled |= config->participant[i] || config->token[i];
    if (!enabled)
        return 1;
    if (!config->control_url || !config->sfu_url || !valid_id(config->room, TURBO_ROOM_ID_MAX))
        return 0;
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i) {
        if (i >= capacity) {
            if (config->participant[i] || config->token[i])
                return 0;
            continue;
        }
        if (!valid_id(config->participant[i], TURBO_PARTICIPANT_ID_MAX) ||
            !valid_token(config->token[i]))
            return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(config->participant[i], config->participant[j]) ||
                !strcmp(config->token[i], config->token[j]))
                return 0;
    }
    /* Use the transport's own origin and TLS policy before binding the trunk. */
    const char *urls[] = {config->control_url, config->sfu_url};
    for (unsigned i = 0; i < 2; ++i) {
        turbo_http_media_client_t *client = NULL;
        if (client_for(urls[i], NULL, &client) != 0)
            return 0;
        turbo_http_media_client_destroy(client);
    }
    return 1;
}

static const char *field(const json_value_t *object, const char *key)
{
    const json_value_t *value = object ? json_object_get(object, key) : NULL;
    return value && json_type(value) == JSON_STRING ? json_string(value) : NULL;
}

static int generation(const json_value_t *object, const char *key, uint32_t *out)
{
    const json_value_t *value = object ? json_object_get(object, key) : NULL;
    if (!value || json_type(value) != JSON_NUMBER)
        return -1;
    double n = json_number(value);
    if (!(n >= 0 && n <= UINT32_MAX) || (uint32_t)n != n)
        return -1;
    *out = (uint32_t)n;
    return 0;
}

static int code(const desk_call *desk, int status, const char *expected)
{
    const char *actual = field(desk->reply, "code");
    return desk->status == status && actual && !strcmp(actual, expected);
}

static int request(desk_call *desk, const char *operation, const char *path, const char *body)
{
    turbo_http_media_response_t response = {0};
    desk->operation = operation;
    desk->status = 0;
    json_free(desk->reply);
    desk->reply = NULL;
    if (turbo_http_media_request(desk->control, "POST", path, "application/json",
                                 NULL, body, &response) != 0)
        return -1;
    desk->status = response.status;
    desk->reply = json_parse(response.body, strlen(response.body));
    if (!desk->reply || json_type(desk->reply) != JSON_OBJECT)
        return -1;
    const json_value_t *ok = json_object_get(desk->reply, "ok");
    return response.status == 200 && ok && json_type(ok) == JSON_BOOL && json_bool(ok) ? 0 : -1;
}

static int command(desk_call *desk, const char *type, const char *fields)
{
    char body[512];
    const gateway_desk_config *config = desk->leg->desk;
    const int length = fmt(body, sizeof(body),
        "{{\"type\":\"{}\",\"room_id\":\"{}\",\"participant_id\":\"{}\","
        "\"call_generation\":{},\"interaction_id\":\"{}\",\"offer_id\":\"{}\"{}}}",
        type, config->room, config->participant[desk->leg->slot],
        desk->call.call_generation, desk->interaction, desk->offer, fields);
    if (length <= 0 || (size_t)length >= sizeof(body))
        return -1;
    return request(desk, type, "/api/v1/commands", body);
}

static int running(desk_call *desk)
{
    return !atomic_load(&desk->leg->stop) && !atomic_load(&desk->leg->media_error);
}

static int pause_control(desk_call *desk, unsigned ms)
{
    uint64_t start = monotonic_ms();
    do {
        if (!running(desk))
            return -1;
        if (atomic_load(&desk->leg->input) & DIGIT_MASK)
            break;
        sleep_ms(MEDIA_POLL_MS);
    } while (monotonic_ms() - start < ms);
    return 0;
}

static int receive_audio(void *user, const ivr_call_ref_t *call, const uint8_t *pcm,
                         size_t bytes, uint32_t rate, uint64_t timestamp)
{
    gateway_rtc_leg *leg = user;
    (void)call;
    (void)timestamp;
    if (rate != SIP_SAMPLE_RATE || !bytes || bytes % sizeof(int16_t) ||
        bytes / sizeof(int16_t) > PCM_MAX_INPUT_SAMPLES) {
        atomic_store(&leg->media_error, 1);
        return -1;
    }
    gateway_pcm_push(leg, &leg->to_sip, pcm, bytes / sizeof(int16_t));
    return 0;
}

static int create_listener(desk_call *desk, const char *token)
{
    const ivr_whep_transport_config_t config = {
        .sfu_base_url = desk->leg->desk->sfu_url, .media_token = token,
        .allow_plaintext_loopback = 1, .allow_loopback = desk->loopback,
        .sample_rate = SIP_SAMPLE_RATE, .connect_timeout_ms = CONNECT_MS,
        .http_timeout_ms = REQUEST_MS, .on_audio = receive_audio, .audio_context = desk->leg
    };
    return valid_token(token) &&
           ivr_whep_transport_create(&config, &desk->rx) == IVR_OK ? 0 : -1;
}

static int listen_to(desk_call *desk, const char *participant, int require_frame)
{
    desk->operation = "WHEP";
    if (!running(desk) ||
        ivr_whep_transport_start(desk->rx, &desk->call, participant) != IVR_OK)
        return -1;
    const uint64_t start = monotonic_ms();
    while (!ivr_whep_transport_connected(desk->rx) ||
           (require_frame && !ivr_whep_transport_frames_received(desk->rx))) {
        if (monotonic_ms() - start >= CONNECT_MS || pause_control(desk, MEDIA_POLL_MS))
            return -1;
    }
    desk->listening = 1;
    return 0;
}

static int admit(desk_call *desk)
{
    gateway_rtc_leg *leg = desk->leg;
    const gateway_desk_config *config = leg->desk;
    const char *id = config->participant[leg->slot];
    char join[384];
    int length = fmt(join, sizeof(join),
        "{{\"room_id\":\"{}\",\"room_type\":\"call\",{}{}{}\"participant\":"
        "{{\"participant_id\":\"{}\",\"role\":\"guest\"}}}}", config->room,
        config->caller_lookup ? "\"sip_caller\":\"" : "", leg->caller,
        config->caller_lookup ? "\"," : "", id);
    memset(leg->caller, 0, sizeof(leg->caller));
    if (length <= 0 || (size_t)length >= sizeof(join) ||
        request(desk, "join", "/api/v1/join", join) != 0)
        return -1;
    uint32_t gen;
    const json_value_t *joined = json_object_get(desk->reply, "participant");
    if (!joined || json_type(joined) != JSON_OBJECT || generation(joined, "call_generation", &gen) || !gen)
        return -1;
    const json_value_t *identity = json_object_get(joined, "interaction_id");
    if (!identity || json_type(identity) != JSON_STRING ||
        !turbo_media_interaction_id_valid(json_string(identity), json_string_len(identity)))
        return -1;
    memcpy(desk->interaction, json_string(identity), sizeof(desk->interaction));

    const ivr_bytes_view_t room = {config->room, strlen(config->room)};
    const ivr_bytes_view_t participant = {id, strlen(id)};
    desk->call = (ivr_call_ref_t){
        .tenant_id = room, .room_id = room, .provider_session_id = participant,
        .call_id = participant, .dialog_id = {"sip", 3}, .call_generation = gen
    };
    while (running(desk)) {
        if (command(desk, "issue_call_media_grant", "") == 0)
            break;
        if (!code(desk, 503, "CALL_PROMPT_PENDING") || pause_control(desk, PROMPT_PENDING_MS))
            return -1;
    }
    uint32_t issued;
    if (!running(desk) || generation(desk->reply, "call_generation", &issued) || issued != gen ||
        create_listener(desk, field(desk->reply, "media_token")) || listen_to(desk, id, 0))
        return -1;
    /* Answer only when the prompt listener is usable. The SIP owner opens
       the media gate after ACK, before RoomService starts the menu. */
    atomic_store(&leg->ready, 1);
    while (!atomic_load(&leg->media_enabled))
        if (pause_control(desk, MEDIA_POLL_MS))
            return -1;
    return running(desk) ? command(desk, "set_participant_session_state",
                                   ",\"session_state\":\"connected\"") : -1;
}

uint32_t gateway_rtc_desk_input(const gateway_rtc_leg *leg)
{
    return (uint32_t)(atomic_load(&leg->input) >> DIGIT_BITS);
}

void gateway_rtc_desk_digit(gateway_rtc_leg *leg, char digit)
{
    if (!digit || !strchr("0123456789*#", digit))
        return;
    uint_fast64_t window = atomic_load(&leg->input);
    if (window && !(window & DIGIT_MASK))
        atomic_compare_exchange_strong(&leg->input, &window, window | (unsigned char)digit);
}

static void send_audio(void *user)
{
    desk_call *desk = user;
    gateway_rtc_leg *leg = desk->leg;
    ivr_media_transport_t pipe;
    ivr_whip_transport_get_transport(desk->tx, &pipe);
    uint64_t next = monotonic_ms();
    while (running(desk)) {
        const uint64_t now = monotonic_ms();
        if (now < next) {
            sleep_ms(2);
            continue;
        }
        /* Until both endpoints acknowledge reception, and during SIP
           silence, send muted frames so the browser can verify its path. */
        int16_t pcm[GATEWAY_PCM_SAMPLES] = {0};
        if (atomic_load(&leg->live))
            gateway_pcm_pop(leg, &leg->to_rtc, pcm);
        if (pipe.play_audio(pipe.context, &desk->call, (const uint8_t *)pcm,
                            sizeof(pcm), SIP_SAMPLE_RATE) != 0) {
            atomic_store(&leg->media_error, 1);
            return;
        }
        next = (now - next < PCM_FRAME_MS ? next : now) + PCM_FRAME_MS;
    }
}

static int start_publication(desk_call *desk)
{
    const char *offer = field(desk->reply, "offer_id");
    const char *listener = field(desk->reply, "subscribe_id");
    const ivr_whip_transport_config_t config = {
        .sfu_base_url = desk->leg->desk->sfu_url, .media_token = field(desk->reply, "publish_token"),
        .publisher_id = field(desk->reply, "publish_id"), .sample_rate = SIP_SAMPLE_RATE,
        .allow_plaintext_loopback = 1, .allow_loopback = desk->loopback,
        .http_timeout_ms = REQUEST_MS, .connect_timeout_ms = CONNECT_MS
    };
    if (!valid_id(offer, sizeof(desk->offer)) || !valid_id(listener, sizeof(desk->listener)) ||
        !valid_id(config.publisher_id, TURBO_PARTICIPANT_ID_MAX) ||
        !strcmp(listener, config.publisher_id) || !valid_token(config.media_token))
        return -1;
    memcpy(desk->listener, listener, strlen(listener) + 1);
    memcpy(desk->offer, offer, strlen(offer) + 1);
    desk->operation = "WHIP";
    if (create_listener(desk, field(desk->reply, "subscribe_token")) ||
        ivr_whip_transport_create(&config, &desk->tx) != IVR_OK ||
        ivr_whip_transport_start(desk->tx, &desk->call) != IVR_OK)
        return -1;
    const uint64_t start = monotonic_ms();
    while (!ivr_whip_transport_connected(desk->tx))
        if (monotonic_ms() - start >= CONNECT_MS || pause_control(desk, MEDIA_POLL_MS))
            return -1;
    if (!running(desk) || sync_thread_create(&desk->sender, send_audio, desk) != 0)
        return -1;
    desk->sending = 1;
    return command(desk, "call_media_published", "");
}

static int handoff(desk_call *desk)
{
    gateway_rtc_leg *leg = desk->leg;
    atomic_store(&leg->input, 0);
    while (running(desk)) {
        uint32_t gen;
        const char *state = field(desk->reply, "agent_state");
        const char *offer = field(desk->reply, "offer_id");
        if (!state || generation(desk->reply, "call_generation", &gen) ||
            gen != desk->call.call_generation ||
            (desk->tx && (!offer || strcmp(offer, desk->offer))))
            return -1;
        /* A pending acceptance can still be retiring the prompt grant. Drain
           its callbacks and samples before starting the new publication. */
        const json_value_t *audio = json_object_get(desk->reply, "queue_audio");
        if (audio && json_type(audio) != JSON_BOOL) return -1;
        const int retired = ((!strcmp(state, "queued") || !strcmp(state, "offered")) &&
                             !(audio && json_bool(audio))) ||
                            (!strcmp(state, "connecting") && field(desk->reply, "publish_token"));
        if (!desk->tx && desk->rx && retired) {
            ivr_whep_room_revoked(desk->rx, &desk->call);
            ivr_whep_transport_destroy(desk->rx);
            desk->rx = NULL;
            desk->listening = 0;
            sync_mutex_lock(&leg->mutex);
            leg->to_sip = (pcm_slot){0};
            sync_mutex_unlock(&leg->mutex);
            if (!running(desk))
                break;
        }
        if (!strcmp(state, "connecting")) {
            if (!desk->tx && field(desk->reply, "publish_token")) {
                if (start_publication(desk))
                    return -1;
                continue;
            }
            const json_value_t *both = json_object_get(desk->reply, "both_published");
            if (desk->tx && !desk->listening && both && json_type(both) == JSON_BOOL && json_bool(both)) {
                if (listen_to(desk, desk->listener, 1) || !running(desk) ||
                    command(desk, "call_media_ready", ""))
                    return -1;
                continue;
            }
        } else if (!strcmp(state, "active")) {
            if (!desk->tx || !desk->listening || !ivr_whep_transport_connected(desk->rx))
                return -1;
            atomic_store(&leg->live, 1);
        } else if (desk->tx || (strcmp(state, "draining") && strcmp(state, "queued") &&
                               strcmp(state, "offered"))) {
            return -1;
        }
        if (pause_control(desk, atomic_load(&leg->live) ? LIVE_POLL_MS : CONTROL_POLL_MS))
            break;
        if (command(desk, "get_call_input", ""))
            return -1;
    }
    return 0;
}

static int run_dialog(desk_call *desk)
{
    if (admit(desk))
        return -1;
    gateway_rtc_leg *leg = desk->leg;
    while (running(desk)) {
        uint_fast64_t input = atomic_load(&leg->input);
        if (input & DIGIT_MASK) {
            atomic_store(&leg->input, 0);
            char fields[64];
            const char digit = (char)(input & DIGIT_MASK);
            const int n = fmt(fields, sizeof(fields), ",\"input_generation\":{},\"digit\":\"{}\"",
                              (uint32_t)(input >> DIGIT_BITS), vstr_from_buf(&digit, 1));
            if (n <= 0 || (size_t)n >= sizeof(fields))
                return -1;
            if (command(desk, "submit_call_dtmf", fields)) {
                if (code(desk, 409, "CALL_INPUT_STALE"))
                    continue;
                return -1;
            }
            if (!json_object_get(desk->reply, "input_generation"))
                return 0;
        } else if (command(desk, "get_call_input", "")) {
            return -1;
        }
        if (field(desk->reply, "agent_state"))
            return handoff(desk);
        uint32_t window;
        if (generation(desk->reply, "input_generation", &window))
            return -1;
        /* Preserve a key that arrived during this HTTP poll only when
           the very same input window is still open. */
        if (gateway_rtc_desk_input(leg) != window)
            atomic_store(&leg->input, (uint_fast64_t)window << DIGIT_BITS);
        if (!ivr_whep_transport_connected(desk->rx) || pause_control(desk, CONTROL_POLL_MS))
            return -1;
    }
    return 0;
}

static int close_generation(desk_call *desk)
{
    uint64_t start = monotonic_ms();
    for (;;) {
        if (!command(desk, "remove_participant", "") || code(desk, 409, "CCXML_CALL_STALE"))
            return 0;
        if (!code(desk, 503, "CALL_MEDIA_CLOSE_PENDING") || monotonic_ms() - start >= CLOSE_MS)
            return -1;
        sleep_ms(CONTROL_POLL_MS);
    }
}

void gateway_desk_owner(void *user)
{
    gateway_rtc_leg *leg = user;
    const gateway_desk_config *config = leg->desk;
    desk_call desk = {.leg = leg, .operation = "control",
                      .loopback = !strncmp(config->sfu_url, "http://", 7)};
    int rc = client_for(config->control_url, config->token[leg->slot], &desk.control);
    if (rc == 0 && running(&desk))
        rc = run_dialog(&desk);
    const int cancelled = atomic_exchange(&leg->stop, 1);
    atomic_store(&leg->ready, 0);
    atomic_store(&leg->live, 0);
    atomic_store(&leg->input, 0);
    if (desk.sending)
        sync_thread_join(&desk.sender);
    if (!cancelled && (atomic_load(&leg->media_error) ||
        (rc && !code(&desk, 409, "CCXML_CALL_STALE") && !code(&desk, 409, "CCXML_CALL_ENDING") &&
         !code(&desk, 503, "CALL_MEDIA_CLOSE_PENDING"))))
        TLOG_ERRORF("SIP desk slot {} failed at {} (HTTP {}, media error {})",
                    leg->slot + 1u, desk.operation, desk.status, atomic_load(&leg->media_error));
    if (desk.call.call_generation) {
        if (close_generation(&desk)) {
            TLOG_ERRORF("SIP desk slot {} could not confirm generation {} closure (HTTP {})",
                        leg->slot + 1u, desk.call.call_generation, desk.status);
        } else {
            ivr_whep_room_revoked(desk.rx, &desk.call);
            ivr_whip_room_revoked(desk.tx, &desk.call);
        }
    }
    ivr_whep_transport_destroy(desk.rx);
    ivr_whip_transport_destroy(desk.tx);
    json_free(desk.reply);
    turbo_http_media_client_destroy(desk.control);
    atomic_store(&leg->ended, 1);
}
