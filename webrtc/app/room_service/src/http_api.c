#include "room_service/http_api.h"
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
#include "room_service_media.h"
#endif
#include "turbo_media_auth.h"
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#include "room_service_call_media.h"
#include "room_service_handoff.h"
#include "room_service_queue.h"
#include "room_service_customers.h"
#include "turbo_media_caller.h"
#include "room_service_participant.h"
#include "room_service_voice_dialog.h"
#include "room_service_prompt.h"
#include "turbo_media_call_grant.h"
#include <ccxml/ccxml.h>
#include <core/clock.h>
#include <core/fmt.h>
#include <core/tlog.h>
#include <core/vstr.h>
#include <file/fs.h>
#include <queue/disruptor.h>
#include <errno.h>
#include <stdatomic.h>
#endif
#include <chttp_app/application.h>
#include <core/platform.h>
#include <json_parser.h>
#include <core/error_codes.h>
#include <threads/threads.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#define ROOM_SERVICE_CONTROL_AUDIENCE "turbomedia-room-control"
#define ROOM_SERVICE_SCOPE_CONTROL_WRITE "room.control.write"
#define ROOM_SERVICE_SCOPE_CONTROL_DANGEROUS "room.control.dangerous"
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#define ROOM_SERVICE_SCOPE_CALL_CONTROL "room.call.control"
#endif

static room_service_app_server_t *g_room_service_server = NULL;
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
static room_service_http_api_t *g_room_service_http_api = NULL;
#endif

enum {
    ROOM_SERVICE_HTTP_CONNECTION_CAPACITY = 64,
    ROOM_SERVICE_HTTP_COMMAND_CAPACITY = 128,
    ROOM_SERVICE_HTTP_REQUEST_CAPACITY = 128,
    ROOM_SERVICE_HTTP_COMPLETION_CAPACITY = 32,
    ROOM_SERVICE_HTTP_EVENT_CAPACITY = 128,
    ROOM_SERVICE_HTTP_ROUTE_CAPACITY = 64,
    ROOM_SERVICE_HTTP_MAX_ROUTE_PARAM_COUNT = 3,
    ROOM_SERVICE_HTTP_MAX_ROUTE_PARAM_BYTES = 4096,
    ROOM_SERVICE_HTTP_MAX_QUERY_PARAM_COUNT = 32,
    ROOM_SERVICE_HTTP_MAX_QUERY_BYTES = 16 * 1024,
    ROOM_SERVICE_HTTP_MAX_TARGET_BYTES = 16 * 1024,
    ROOM_SERVICE_HTTP_MAX_HEADER_COUNT = 64,
    ROOM_SERVICE_HTTP_MAX_HEADER_BYTES = 32 * 1024,
    ROOM_SERVICE_HTTP_MAX_REQUEST_BODY_BYTES = 4 * 1024 * 1024,
    ROOM_SERVICE_HTTP_MAX_RESPONSE_BODY_BYTES = 4 * 1024 * 1024,
    ROOM_SERVICE_HTTP_MAX_SEND_BYTES =
        ROOM_SERVICE_HTTP_MAX_RESPONSE_BODY_BYTES + 64 * 1024,
    ROOM_SERVICE_HTTP_RECEIVE_BUFFER_BYTES = 32 * 1024,
    ROOM_SERVICE_HTTP_TLS_IO_BUFFER_BYTES = 256 * 1024,
    ROOM_SERVICE_HTTP_BUFFER_CAPACITY_BYTES = 32 * 1024 * 1024,
    ROOM_SERVICE_HTTP_TIMEOUT_MS = 5000,
    ROOM_SERVICE_HTTP_POLL_SLICE_MS = 10
};

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
enum {
    ROOM_SERVICE_CCXML_CALL_CAPACITY = 64,
    ROOM_SERVICE_PROMPT_FACT_CAPACITY = ROOM_SERVICE_CCXML_CALL_CAPACITY * 4,
    ROOM_SERVICE_PROMPT_OPEN_MS = 30000,
    ROOM_SERVICE_PROMPT_PLAY_MS = 20000,
    ROOM_SERVICE_PROMPT_CLOSE_MS = 5000,
    ROOM_SERVICE_PROMPT_POLL_MS = 20
};

static const char room_prompt_prefix[] = "rtc-prompt-";

typedef enum {
    ROOM_PROMPT_RESULT, ROOM_PROMPT_READY, ROOM_PROMPT_DISCONNECTED,
    ROOM_PROMPT_MEDIA_FAILED, ROOM_PROMPT_WORKER_LOST, ROOM_PROMPT_PLAYED,
    ROOM_PROMPT_NOT_PLAYED
} room_prompt_fact_kind_t;

typedef struct {
    char publisher_id[TURBO_PARTICIPANT_ID_MAX];
    uint64_t call_generation;
    uint64_t operation_generation;
    room_prompt_fact_kind_t kind;
    ivr_status_t status;
} room_prompt_fact_t;

typedef struct {
    char publisher_id[TURBO_PARTICIPANT_ID_MAX];
    char grant_id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    uint64_t operation_generation;
    uint64_t play_operation_generation;
    uint64_t deadline_ms;
    uint64_t retry_close_after_ms;
    uint64_t retry_revoke_after_ms;
    ivr_media_command_kind_t pending;
    bool grant_bound;
    bool opened;
    bool ready;
    bool failed;
    bool ended;
    bool played;
} room_prompt_leg_t;

typedef enum {
    CCXML_ADMISSION_UNDECIDED,
    CCXML_ADMISSION_ACCEPT,
    CCXML_ADMISSION_REJECT,
    CCXML_CALL_DISCONNECT
} ccxml_admission_decision_t;

typedef enum {
    CCXML_CALL_ALERTING,
    CCXML_CALL_ACCEPTED,
    CCXML_CALL_CONNECTED,
    CCXML_CALL_ENDING,
    CCXML_CALL_ENDED
} ccxml_call_phase_t;

typedef struct {
    ccxml_session session;
    room_voice_dialog_t *voice;
    char participant_id[TURBO_PARTICIPANT_ID_MAX];
    char media_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char media_subject[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    room_prompt_leg_t prompt;
    room_handoff_t handoff;
    const room_service_ccxml_route_t *route; /* Borrowed from the immutable server config. */
    room_interaction interaction;
    bool caller_grant_bound;
    bool caller_grant_issued;
    bool sfu_busy;
    uint32_t generation;
    ccxml_call_phase_t phase;
    ccxml_admission_decision_t pending;
    ccxml_admission_decision_t decision;
    ccxml_status end_reason;
} ccxml_admission_call_t;
#endif

struct room_service_http_api_s {
    room_service_app_server_t *server;
    sync_mutex_t lifecycle_mutex;
    chttp_application http;
    salts_configurator_provider_binding http_provider;
    salts_configurator_deployment http_deployment;
    chttp_controller http_controller;
    chttp_action http_actions[ROOM_SERVICE_HTTP_ROUTE_CAPACITY];
    int state;
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    ccxml_program ccxml_admission;
    room_voice_store_t *voice_store;
    room_customer_store *customers;
    /* HTTP actions and the prompt thread share one serialized CCXML owner.
       Control WebSocket callbacks publish copied facts and never enter it. */
    sync_mutex_t ccxml_mutex;
    char queue_resource[ROOM_WAV_RESOURCE_SIZE];
    disruptor_t *prompt_facts;
    atomic_bool prompt_running;
    sync_thread_t prompt_thread;
    bool prompt_thread_started;
    /* Under ccxml_mutex. A released slot no longer carries its terminal
       status, so retain a drain error across timeouts until the owner joins. */
    enum { PROMPT_DRAIN_IDLE, PROMPT_DRAIN_ACTIVE, PROMPT_DRAIN_FAILED } prompt_drain;
    ccxml_admission_call_t ccxml_calls[ROOM_SERVICE_CCXML_CALL_CAPACITY];
    room_agent_shift_t shifts[ROOM_SERVICE_CCXML_CALL_CAPACITY];
    /* A journal error stops new admissions. Keep failed identities after
       releasing their slots so a close poll cannot report false success. */
    struct {
        char participant[TURBO_PARTICIPANT_ID_MAX];
        char interaction[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
        uint32_t generation;
    } failed_records[ROOM_SERVICE_CCXML_CALL_CAPACITY];
    uint32_t last_ccxml_generation;
#endif
};

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION

static ivr_status_t publish_prompt_fact(room_service_http_api_t *api,
                                        const char *provider_session_id, uint64_t call_generation,
                                        uint64_t operation, room_prompt_fact_kind_t kind,
                                        ivr_status_t status) {
    if (strncmp(provider_session_id, room_prompt_prefix, sizeof(room_prompt_prefix) - 1u) != 0)
        return IVR_OK;
    if (!api->prompt_facts || strlen(provider_session_id) >= TURBO_PARTICIPANT_ID_MAX)
        return IVR_ESTATE;
    disruptor_cursor_t cursor;
    if (!disruptor_publisher_try_claim(api->prompt_facts, &cursor)) return IVR_ENOSPC;
    room_prompt_fact_t *fact = disruptor_acquire_entry(api->prompt_facts, &cursor);
    *fact = (room_prompt_fact_t){.call_generation = call_generation,
        .operation_generation = operation, .kind = kind, .status = status};
    memcpy(fact->publisher_id, provider_session_id, strlen(provider_session_id) + 1u);
    return disruptor_publisher_publish(api->prompt_facts, &cursor) ? IVR_OK : IVR_ESTATE;
}

static ivr_status_t on_prompt_worker_result(void *user, const ivr_media_command_result_t *result) {
    return publish_prompt_fact(user, result->provider_session_id, result->call_generation,
                               result->operation_generation, ROOM_PROMPT_RESULT, result->status_code);
}

static ivr_status_t on_prompt_worker_recovery(void *user, const ivr_media_command_result_t *result) {
    if (strncmp(result->provider_session_id, room_prompt_prefix, sizeof(room_prompt_prefix) - 1u) != 0)
        return IVR_ESTATE;
    return on_prompt_worker_result(user, result);
}

static ivr_status_t on_prompt_worker_event(void *user, const ivr_media_event_t *event) {
    room_prompt_fact_kind_t kind;
    uint64_t operation = 0u;
    if (strcmp(event->event_type, "rtc.ready") == 0 ||
        strcmp(event->event_type, "rtc.reconnected") == 0) kind = ROOM_PROMPT_READY;
    else if (strcmp(event->event_type, "rtc.disconnected") == 0) kind = ROOM_PROMPT_DISCONNECTED;
    else if (strcmp(event->event_type, "rtc.retry_exhausted") == 0) kind = ROOM_PROMPT_MEDIA_FAILED;
    else if (strcmp(event->event_type, "provider.media.worker_lost") == 0) kind = ROOM_PROMPT_WORKER_LOST;
    else if (strcmp(event->event_type, "playback.finished") == 0 ||
             strcmp(event->event_type, "playback.failed") == 0 ||
             strcmp(event->event_type, "playback.cancelled") == 0) {
        kind = strcmp(event->event_type, "playback.finished") == 0 ? ROOM_PROMPT_PLAYED : ROOM_PROMPT_NOT_PLAYED;
        json_value_t *payload = json_parse(event->payload_json, strlen(event->payload_json));
        const json_value_t *value = payload ? json_object_get(payload, "operation_generation") : NULL;
        const char *generation = value ? json_string(value) : NULL;
        if (generation && generation[0] >= '1' && generation[0] <= '9') {
            char *end;
            errno = 0;
            operation = strtoull(generation, &end, 10);
            if (errno || *end) operation = 0u;
        }
        json_free(payload);
        if (!operation) return IVR_EINVAL;
    } else return IVR_OK;
    return publish_prompt_fact(user, event->provider_session_id, event->call_generation,
                               operation, kind, IVR_OK);
}

ivr_control_media_observer_ops_t room_service_prompt_observer(room_service_http_api_t *api) {
    return (ivr_control_media_observer_ops_t){.context = api,
        .on_media_result = on_prompt_worker_result, .on_media_recovery = on_prompt_worker_recovery,
        .on_media_event = on_prompt_worker_event};
}
static void commit_admission(void *user) {
    ccxml_admission_call_t *call = user;
    call->decision = call->pending;
    call->pending = CCXML_ADMISSION_UNDECIDED;
}

static void discard_admission(void *user) {
    ccxml_admission_call_t *call = user;
    call->pending = CCXML_ADMISSION_UNDECIDED;
}

static scxml_adapter_status prepare_admission(
    ccxml_admission_call_t *call, ccxml_admission_decision_t decision,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    const ccxml_call_phase_t required_phase = decision == CCXML_CALL_DISCONNECT
        ? CCXML_CALL_CONNECTED : CCXML_CALL_ALERTING;
    if (call->phase != required_phase) {
        *error = "CCXML call command is invalid in the current phase";
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    if (call->pending != CCXML_ADMISSION_UNDECIDED) {
        *error = "CCXML transition already has a call decision";
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    call->pending = decision;
    *ticket = (cflow_statechart_effect_ticket){
        .commit = commit_admission,
        .discard = discard_admission,
        .user = call
    };
    return SCXML_ADAPTER_ACCEPTED;
}

static scxml_adapter_status prepare_admission_accept(
    void *user, const ccxml_accept_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    (void)request;
    return prepare_admission(user, CCXML_ADMISSION_ACCEPT, ticket, error);
}

static scxml_adapter_status prepare_admission_reject(
    void *user, const ccxml_reject_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    (void)request;
    return prepare_admission(user, CCXML_ADMISSION_REJECT, ticket, error);
}

static scxml_adapter_status prepare_call_disconnect(
    void *user, const ccxml_disconnect_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    (void)request;
    return prepare_admission(user, CCXML_CALL_DISCONNECT, ticket, error);
}

static bool admission_is_quiescent(void *user) {
    const ccxml_admission_call_t *call = user;
    return call->pending == CCXML_ADMISSION_UNDECIDED;
}

static const ccxml_telephony_adapter_v1 ccxml_admission_telephony = {
    .abi_version = CCXML_TELEPHONY_ADAPTER_ABI_V1,
    .struct_size = sizeof(ccxml_admission_telephony),
    .prepare_accept = prepare_admission_accept,
    .prepare_reject = prepare_admission_reject,
    .prepare_disconnect = prepare_call_disconnect,
    .close = discard_admission,
    .is_quiescent = admission_is_quiescent
};

static int has_ccxml_admission(const room_service_http_api_t *api,
                               const char *room_id) {
    return room_id && api->ccxml_admission.impl &&
           strcmp(room_id, room_service_app_server_get_config(
                               api->server)->ccxml_room_id) == 0;
}

static ccxml_status initialize_ccxml_call(
    ccxml_admission_call_t *call, const ccxml_program *program,
    room_voice_store_t *voice_store) {
    ccxml_session_config config = {
        .program = program,
        .telephony = &ccxml_admission_telephony,
        .telephony_user = call
    };
    if (voice_store) {
        call->voice = room_voice_dialog_create(voice_store, call->participant_id, &config);
        if (!call->voice) return CCXML_ADAPTER_ERROR;
    }
    const ccxml_status status = ccxml_session_init(&call->session, &config);
    if (status != CCXML_OK) {
        room_voice_dialog_destroy(call->voice);
        call->voice = NULL;
    }
    return status;
}

static ccxml_status dispatch_ccxml_call(ccxml_admission_call_t *call,
                                       const char *name) {
    const ccxml_event event = {
        .name = name,
        .name_size = strlen(name),
        .connection_id = call->participant_id,
        .connection_id_size = strlen(call->participant_id)
    };
    call->decision = CCXML_ADMISSION_UNDECIDED;
    return ccxml_session_dispatch(&call->session, &event);
}

static ccxml_status progress_ccxml_voice_dialog(room_service_http_api_t *api,
                                                ccxml_admission_call_t *call) {
    enum { VOICE_PROGRESS_BUDGET = 8 };
    if (!call->voice) return CCXML_OK;
    for (size_t i = 0; i < VOICE_PROGRESS_BUDGET; ++i) {
        ccxml_event event;
        bool progressed;
        const ccxml_status status = room_voice_dialog_progress(call->voice, &event, &progressed);
        if (status != CCXML_OK) return status;
        if (!progressed) return CCXML_OK;
        if (event.name) {
            call->decision = CCXML_ADMISSION_UNDECIDED;
            const ccxml_status dispatch = ccxml_session_dispatch(&call->session, &event);
            if (dispatch != CCXML_OK || call->decision == CCXML_CALL_DISCONNECT) return dispatch;
            if (ccxml_session_is_terminated(&call->session)) {
                return event.reason_size ? CCXML_ADAPTER_ERROR : CCXML_OK;
            }
            const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
            if (config->ccxml_route_count && !event.reason_size &&
                event.name_size == sizeof("dialog.exit") - 1u &&
                memcmp(event.name, "dialog.exit", event.name_size) == 0 &&
                event.result.kind == VXML_CMETA_EXIT_EXPRESSION && event.result.count == 1u &&
                event.result.entries[0].value.kind == VXML_CMETA_VALUE_SINT) {
                for (int i = 0; i < config->ccxml_route_count; ++i) {
                    const room_service_ccxml_route_t *route = &config->ccxml_routes[i];
                    if (event.result.entries[0].value.data.sint != route->exit_code) continue;
                    if (!call->caller_grant_issued || call->handoff.state != HANDOFF_NONE)
                        return CCXML_ADAPTER_ERROR;
                    call->route = route;
                    call->handoff.state = HANDOFF_DRAINING;
                    call->handoff.last_seen[0] = monotonic_ms();
                    return CCXML_OK;
                }
            }
        }
    }
    return CCXML_OK;
}

static ccxml_status destroy_ccxml_call(ccxml_admission_call_t *call) {
    ccxml_session_close(&call->session);
    const ccxml_status status = ccxml_session_destroy(&call->session);
    if (status == CCXML_OK) {
        room_voice_dialog_destroy(call->voice);
        *call = (ccxml_admission_call_t){0};
    }
    return status;
}

static char *issue_sfu_media_token(const room_service_app_config_t *config, const char *room_id,
                                   const char *participant_id, const char *subject, const char *scope) {
    const int64_t now = (int64_t)time(NULL);
    if (now <= 0) return NULL;
    const turbo_media_auth_config_t auth = {
        .issuer = config->sfu_auth_issuer, .active_key_id = config->sfu_auth_key_id,
        .active_secret = config->sfu_auth_secret, .max_ttl_seconds = config->sfu_auth_ttl_seconds
    };
    const turbo_media_auth_claims_t claims = {
        .subject = subject, .audience = "turbomedia-sfu-media", .scope = scope,
        .room_id = room_id, .participant_id = participant_id, .issued_at = now,
        .expires_at = now + config->sfu_auth_ttl_seconds
    };
    return turbo_media_auth_issue(&auth, &claims);
}

static ivr_status_t send_prompt_command(room_service_http_api_t *api, ccxml_admission_call_t *call,
                                        ivr_media_command_kind_t kind, const char *value,
                                        uint64_t timeout_ms) {
    room_prompt_leg_t *leg = &call->prompt;
    if (leg->pending) return IVR_EBUSY;
    if (leg->operation_generation == UINT64_MAX) return IVR_ESTATE;
    const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
    ivr_media_command_t command = {
        .kind = kind, .call_generation = call->generation,
        .operation_generation = leg->operation_generation + 1u, .deadline_timeout_ms = timeout_ms
    };
    memcpy(command.tenant_id, config->ccxml_prompt_worker_tenant,
           strlen(config->ccxml_prompt_worker_tenant) + 1u);
    memcpy(command.room_id, config->ccxml_room_id, strlen(config->ccxml_room_id) + 1u);
    memcpy(command.call_id, call->participant_id, strlen(call->participant_id) + 1u);
    memcpy(command.provider_session_id, leg->publisher_id, strlen(leg->publisher_id) + 1u);
    memcpy(command.dialog_id, leg->publisher_id, strlen(leg->publisher_id) + 1u);
    const int length = fmt(command.message_id, sizeof(command.message_id), "{}-{}",
                           leg->publisher_id, command.operation_generation);
    if (length <= 0 || (size_t)length >= sizeof(command.message_id)) return IVR_EINVAL;
    if (kind == IVR_MEDIA_COMMAND_SESSION_OPEN) {
        const size_t token_length = strlen(value);
        if (token_length >= sizeof(command.publish_token)) return IVR_ENOSPC;
        memcpy(command.publish_token, value, token_length + 1u);
        memcpy(command.publisher_id, leg->publisher_id, strlen(leg->publisher_id) + 1u);
    } else if (kind == IVR_MEDIA_COMMAND_PLAY) {
        const size_t length = strlen(value);
        if (length >= sizeof(command.text)) return IVR_ENOSPC;
        memcpy(command.text, value, length + 1u);
    }
    char worker_id[IVR_MEDIA_ID_CAPACITY];
    ivr_status_t status;
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
    if (!room_test_prompt_response(&command, room_service_prompt_observer(api), &status))
#endif
        status = room_service_app_server_send_ivr_media_command(
            api->server, &command, worker_id, sizeof(worker_id));
    if (status == IVR_OK) {
        leg->operation_generation = command.operation_generation;
        leg->pending = kind;
    }
    return status;
}

/* The first terminal decision fixes the CDR boundary. Media cleanup may
   still be blocked on an SFU reply while another command takes this lock. */
static void begin_ccxml_call_end(ccxml_admission_call_t *call, const char *outcome, uint64_t now) {
    if (call->phase >= CCXML_CALL_ENDING) return;
    call->phase = CCXML_CALL_ENDING;
    if (call->interaction.id[0]) {
        call->interaction.stopped_ms = now;
        call->interaction.outcome = outcome;
    }
}

/* Until the first publisher is allocated, the prompt deadline belongs to
   the original admission. Rejoining must not extend it. */
static void expire_unclaimed_prompt(ccxml_admission_call_t *call, uint64_t now) {
    if (call->phase == CCXML_CALL_ACCEPTED && !call->prompt.publisher_id[0] &&
        call->prompt.deadline_ms && now >= call->prompt.deadline_ms)
        begin_ccxml_call_end(call, "timeout", now);
}

static ivr_status_t open_prompt_leg(room_service_http_api_t *api, ccxml_admission_call_t *call) {
    room_prompt_leg_t *leg = &call->prompt;
    const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
    if (call->sfu_busy) return IVR_EBUSY;
    if (!leg->publisher_id[0]) {
        if (turbo_media_generate_id(leg->grant_id) != 0) return IVR_ESTATE;
        const int length = fmt(leg->publisher_id, sizeof(leg->publisher_id), "{}{}",
                               room_prompt_prefix, leg->grant_id);
        if (length <= 0 || (size_t)length >= sizeof(leg->publisher_id)) return IVR_EINVAL;
        leg->deadline_ms = monotonic_ms() + ROOM_SERVICE_PROMPT_OPEN_MS;
    }
    char media_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char publisher_id[TURBO_PARTICIPANT_ID_MAX];
    char grant_id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    const uint32_t saved_generation = call->generation;
    memcpy(media_route, call->media_route, sizeof(media_route));
    memcpy(publisher_id, leg->publisher_id, sizeof(publisher_id));
    memcpy(grant_id, leg->grant_id, sizeof(grant_id));
    call->sfu_busy = true;
    sync_mutex_unlock(&api->ccxml_mutex);
    const int bind = room_service_update_call_media_grant(api->server, media_route,
        config->ccxml_room_id, publisher_id, grant_id, 1, NULL);
    sync_mutex_lock(&api->ccxml_mutex);
    call->sfu_busy = false;
    if (!call->session.impl || call->generation != saved_generation) return IVR_ESTATE;
    /* A lost response may have committed the grant. Keep the route for revocation. */
    if (bind != ROOM_SERVICE_CALL_MEDIA_REJECTED) leg->grant_bound = true;
    if (bind != 0 || call->phase >= CCXML_CALL_ENDING) return IVR_ESTATE;

    char *token = issue_sfu_media_token(config, config->ccxml_room_id, leg->publisher_id,
        leg->grant_id, "sfu.media.publish sfu.media.trickle sfu.media.delete");
    if (!token) return IVR_ESTATE;
    const ivr_status_t status = send_prompt_command(api, call, IVR_MEDIA_COMMAND_SESSION_OPEN,
                                                   token, ROOM_SERVICE_PROMPT_OPEN_MS);
    free(token);
    return status;
}

static int revoke_ccxml_call_media(room_service_http_api_t *api,
                                   ccxml_admission_call_t *call) {
    if (call->sfu_busy) return 1;
    if (!call->media_route[0]) return 0;
    const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
    room_prompt_leg_t *leg = &call->prompt;
    const uint64_t now = monotonic_ms();
    if (now < leg->retry_revoke_after_ms) return 1;
    if (call->phase >= CCXML_CALL_ENDING && call->handoff.state >= HANDOFF_CONNECTING) {
        call->sfu_busy = true;
        sync_mutex_unlock(&api->ccxml_mutex);
        const int rc = room_handoff_media(&call->handoff, api->server, call->media_route, false);
        sync_mutex_lock(&api->ccxml_mutex);
        call->sfu_busy = false;
        if (rc != 0) {
            leg->retry_revoke_after_ms = monotonic_ms() + UINT64_C(250);
            return -1;
        }
    }
    if (call->caller_grant_bound) {
        char media_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
        char participant_id[TURBO_PARTICIPANT_ID_MAX];
        char media_subject[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
        const uint32_t saved_generation = call->generation;
        memcpy(media_route, call->media_route, sizeof(media_route));
        memcpy(participant_id, call->participant_id, sizeof(participant_id));
        memcpy(media_subject, call->media_subject, sizeof(media_subject));
        call->sfu_busy = true;
        sync_mutex_unlock(&api->ccxml_mutex);
        const int rc = room_service_update_call_media_grant(api->server, media_route,
            config->ccxml_room_id, participant_id, media_subject, 0, NULL);
        sync_mutex_lock(&api->ccxml_mutex);
        call->sfu_busy = false;
        if (!call->session.impl || call->generation != saved_generation) {
            return -1;
        }
        if (rc != 0) {
            if (config->ccxml_prompt_worker_tenant) leg->retry_revoke_after_ms = monotonic_ms() + UINT64_C(250);
            return -1;
        }
        call->caller_grant_bound = false;
    }
    if (leg->grant_bound) {
        char media_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
        char publisher_id[TURBO_PARTICIPANT_ID_MAX];
        char grant_id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
        const uint32_t saved_generation = call->generation;
        memcpy(media_route, call->media_route, sizeof(media_route));
        memcpy(publisher_id, leg->publisher_id, sizeof(publisher_id));
        memcpy(grant_id, leg->grant_id, sizeof(grant_id));
        call->sfu_busy = true;
        sync_mutex_unlock(&api->ccxml_mutex);
        const int rc = room_service_update_call_media_grant(api->server, media_route,
            config->ccxml_room_id, publisher_id, grant_id, 0, NULL);
        sync_mutex_lock(&api->ccxml_mutex);
        call->sfu_busy = false;
        if (!call->session.impl || call->generation != saved_generation) {
            return -1;
        }
        if (rc != 0) {
            leg->retry_revoke_after_ms = monotonic_ms() + UINT64_C(250);
            return -1;
        }
        leg->grant_bound = false;
    }
    if (leg->pending) return 1;
    if (leg->opened) {
        if (monotonic_ms() >= leg->retry_close_after_ms) {
            const ivr_status_t status = send_prompt_command(api, call, IVR_MEDIA_COMMAND_SESSION_CLOSE,
                                                            NULL, ROOM_SERVICE_PROMPT_CLOSE_MS);
            if (status == IVR_ENOTFOUND) leg->opened = false;
            else leg->retry_close_after_ms = monotonic_ms() + UINT64_C(250);
        }
        if (leg->opened) return 1;
    }
    /* A live handoff keeps its route and reservation while retiring IVR.
       A hangup during either unlocked revoke must still release both. */
    if (call->phase == CCXML_CALL_CONNECTED) return 0;
    if (call->handoff.state != HANDOFF_NONE && room_handoff_release(&call->handoff, api->server) != 0)
        return -1;
    call->media_route[0] = '\0';
    call->media_subject[0] = '\0';
    return 0;
}

/* Positive means this slot is still waiting for its journal position. */
static int end_ccxml_call(room_service_http_api_t *api, ccxml_admission_call_t *call) {
    if (call->phase != CCXML_CALL_ENDED) {
        call->phase = CCXML_CALL_ENDED;
        if (!ccxml_session_is_terminated(&call->session)) {
            const ccxml_status status = dispatch_ccxml_call(call, "connection.disconnected");
            if (status != CCXML_OK) call->end_reason = status;
        }
        if (call->end_reason != CCXML_OK) call->interaction.outcome = "failed";
    }
    if (api->customers && call->interaction.id[0]) {
        const int rc = room_customer_finish(api->customers, &call->interaction);
        if (rc > 0) return call->end_reason == CCXML_OK ? 1 : -1;
        if (rc < 0) {
            const size_t index = (size_t)(call - api->ccxml_calls);
            memcpy(api->failed_records[index].participant, call->participant_id, sizeof(call->participant_id));
            memcpy(api->failed_records[index].interaction, call->interaction.id, sizeof(call->interaction.id));
            api->failed_records[index].generation = call->generation;
            api->prompt_drain = PROMPT_DRAIN_FAILED;
            TLOG_ERROR("RoomService failed to persist a call record. Customer admission stopped.");
            call->end_reason = CCXML_ADAPTER_ERROR;
        }
    }
    const ccxml_status status = call->end_reason;
    const ccxml_status close_status = destroy_ccxml_call(call);
    return status == CCXML_OK && close_status == CCXML_OK ? 0 : -1;
}

static ccxml_admission_call_t *find_ccxml_call(room_service_http_api_t *api,
                                              const char *participant_id) {
    if (!participant_id) {
        return NULL;
    }
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        ccxml_admission_call_t *call = &api->ccxml_calls[i];
        if (call->session.impl && strcmp(call->participant_id, participant_id) == 0) {
            return call;
        }
    }
    return NULL;
}
#endif

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
int room_service_http_api_owns_ivr_dialog(
    room_service_http_api_t *api, const char *room_id, const char *call_id,
    uint64_t call_generation, const char *provider_session_id,
    const char *dialog_id) {
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    int owned = 0;
    if (!api || !api->server || !room_id || !call_id ||
        !provider_session_id || !dialog_id || !api->ccxml_admission.impl) {
        return 0;
    }
    const room_service_app_config_t *config =
        room_service_app_server_get_config(api->server);
    if (!config || !config->ccxml_room_id ||
        strcmp(room_id, config->ccxml_room_id) != 0) {
        return 0;
    }
    sync_mutex_lock(&api->ccxml_mutex);
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        const ccxml_admission_call_t *call = &api->ccxml_calls[i];
        if (call->session.impl &&
            call->phase != CCXML_CALL_ENDING &&
            call->phase != CCXML_CALL_ENDED &&
            call->generation == call_generation &&
            strcmp(call->participant_id, call_id) == 0 &&
            call->prompt.publisher_id[0] != '\0' &&
            !call->prompt.failed &&
            strcmp(call->prompt.publisher_id, provider_session_id) == 0 &&
            strcmp(call->prompt.publisher_id, dialog_id) == 0) {
            owned = 1;
            break;
        }
    }
    sync_mutex_unlock(&api->ccxml_mutex);
    return owned;
#else
    (void)api;
    (void)room_id;
    (void)call_id;
    (void)call_generation;
    (void)provider_session_id;
    (void)dialog_id;
    return 0;
#endif
}
#endif

cmeta_reflect_data(room_service_http_api_t, "turbomedia.room.HttpHost",
                   cmeta_field(int, state));
cmeta_component_empty(TurboRoomHttp);

static cmeta_status room_service_http_provider_create(
    void *user, const cmeta_data_desc *data, const void *config,
    const salts_configurator_dependency *dependencies, size_t count,
    cmeta_object_ref *out) {
    (void)data;
    (void)config;
    (void)dependencies;
    if (count != 0u) {
        return CMETA_INVALID_ARGUMENT;
    }
    return cmeta_object_borrow(out, user, cmeta_reflected_data(room_service_http_api_t),
                               NULL);
}

typedef enum room_service_http_state_e {
    ROOM_SERVICE_HTTP_STOPPED = 0,
    ROOM_SERVICE_HTTP_STARTING,
    ROOM_SERVICE_HTTP_RUNNING,
    ROOM_SERVICE_HTTP_STOPPING
} room_service_http_state_t;

typedef struct room_service_http_query_param_s {
    const char *name;
    const char *value;
} room_service_http_query_param_t;

typedef struct Req {
    const chttp_server_request_view *request;
    const char *path;
    const void *body;
    size_t body_len;
    room_service_http_query_param_t
        query_params[ROOM_SERVICE_HTTP_MAX_QUERY_PARAM_COUNT];
    size_t query_param_count;
    char query_storage[ROOM_SERVICE_HTTP_MAX_QUERY_BYTES];
} Req;

typedef struct Res {
    room_service_http_api_t *api;
    const chttp_invocation *invocation;
    int status;
    int allow_wildcard_origin;
} Res;

static const char *get_headers(const Req *req, const char *name) {
    return req && req->request
               ? chttp_server_request_header(req->request, name)
               : NULL;
}

static const char *get_params(const Req *req, const char *name) {
    return req && req->request
               ? chttp_server_request_param(req->request, name)
               : NULL;
}

static int room_service_http_hex_digit(char value) {
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

static int room_service_http_decode_query_component(char *value) {
    char *read_cursor = value;
    char *write_cursor = value;

    if (!value) {
        return -1;
    }
    while (*read_cursor) {
        if (*read_cursor == '%') {
            int high;
            int low;
            if (!read_cursor[1] || !read_cursor[2]) {
                return -1;
            }
            high = room_service_http_hex_digit(read_cursor[1]);
            low = room_service_http_hex_digit(read_cursor[2]);
            if (high < 0 || low < 0 || (high == 0 && low == 0)) {
                return -1;
            }
            *write_cursor++ = (char)((high << 4) | low);
            read_cursor += 3;
        } else {
            *write_cursor++ = *read_cursor == '+' ? ' ' : *read_cursor;
            ++read_cursor;
        }
    }
    *write_cursor = '\0';
    return 0;
}

static int room_service_http_parse_query(Req *req) {
    const char *query;
    const char *fragment;
    size_t query_size;
    char *cursor;

    if (!req || !req->request || !req->request->target) {
        return -1;
    }
    query = strchr(req->request->target, '?');
    if (!query) {
        return 0;
    }
    ++query;
    fragment = strchr(query, '#');
    query_size = fragment ? (size_t)(fragment - query) : strlen(query);
    if (query_size >= sizeof(req->query_storage)) {
        return -1;
    }
    memcpy(req->query_storage, query, query_size);
    req->query_storage[query_size] = '\0';
    cursor = req->query_storage;
    while (*cursor) {
        char *segment = cursor;
        char *separator = strchr(segment, '&');
        char *equals;
        room_service_http_query_param_t *param;

        if (req->query_param_count >=
            ROOM_SERVICE_HTTP_MAX_QUERY_PARAM_COUNT) {
            return -1;
        }
        if (separator) {
            *separator = '\0';
            cursor = separator + 1;
        } else {
            cursor += strlen(cursor);
        }
        equals = strchr(segment, '=');
        if (equals) {
            *equals = '\0';
        }
        if (!segment[0]) {
            return -1;
        }
        param = &req->query_params[req->query_param_count];
        param->name = segment;
        param->value = equals ? equals + 1 : "";
        if (room_service_http_decode_query_component((char *)param->name) != 0 ||
            (equals && room_service_http_decode_query_component(
                           (char *)param->value) != 0)) {
            return -1;
        }
        ++req->query_param_count;
    }
    return 0;
}

static const char *get_query(const Req *req, const char *name) {
    size_t index;

    if (!req || !name) {
        return NULL;
    }
    for (index = 0u; index < req->query_param_count; ++index) {
        if (strcmp(req->query_params[index].name, name) == 0) {
            return req->query_params[index].value;
        }
    }
    return NULL;
}

static int room_service_http_add_cors_headers(Res *res) {
    int status = SALTS_OK;

    if (!res || !res->invocation) {
        return SALTS_EINVAL;
    }
    if (res->allow_wildcard_origin) {
        status = chttp_invocation_set_header(
            res->invocation, "Access-Control-Allow-Origin", "*");
    }
    if (status == SALTS_OK) {
        status = chttp_invocation_set_header(
            res->invocation, "Access-Control-Allow-Methods",
            "GET, POST, OPTIONS");
    }
    if (status == SALTS_OK) {
        status = chttp_invocation_set_header(
            res->invocation, "Access-Control-Allow-Headers",
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
            "Content-Type, Authorization, Idempotency-Key");
#else
            "Content-Type, Authorization");
#endif
    }
    if (status == SALTS_OK) {
        status = chttp_invocation_set_header(
            res->invocation, "Access-Control-Expose-Headers", "Retry-After");
    }
    return status;
}

static void set_header(Res *res, const char *name, const char *value) {
    if (!res || res->status != SALTS_OK) {
        return;
    }
    res->status = chttp_invocation_set_header(res->invocation, name,
                                                    value);
}

static void room_service_http_reply(Res *res, unsigned int status,
                                    const char *content_type,
                                    const void *body, size_t body_size) {
    if (!res || res->status != SALTS_OK) {
        return;
    }
    res->status = room_service_http_add_cors_headers(res);
    if (res->status == SALTS_OK) {
        res->status = chttp_invocation_respond(res->invocation, status,
                                         content_type, body, body_size);
    }
}

static void send_json(Res *res, unsigned int status, const char *body) {
    room_service_http_reply(res, status, "application/json", body,
                            body ? strlen(body) : 0u);
}

static void send_text(Res *res, unsigned int status, const char *body) {
    room_service_http_reply(res, status, "text/plain", body,
                            body ? strlen(body) : 0u);
}

typedef enum room_service_command_access_e {
    ROOM_SERVICE_COMMAND_ACCESS_READ = 0,
    ROOM_SERVICE_COMMAND_ACCESS_WRITE,
    ROOM_SERVICE_COMMAND_ACCESS_DANGEROUS
} room_service_command_access_t;

static void send_error_json(Res *res, int status, const char *code, const char *message);
static char *room_sync_diagnostic_json(room_service_app_server_t *server,
                                       const char *room_id);
static char *room_sync_view_json(room_service_app_server_t *server,
                                 turbo_room_service_t *service,
                                 const char *room_id);
static char *room_state_json(room_service_app_server_t *server,
                             turbo_room_service_t *service,
                             const char *room_id);
static char *conference_policy_json(room_service_app_server_t *server,
                                    const char *room_id);

#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
typedef enum {
    ROOM_SERVICE_ROUTE_TEST_FAILURE_NONE = 0,
    ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_ROOM_CREATE,
    ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLER_JOIN,
    ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLEE_JOIN
} room_service_route_test_failure_stage_t;

static int parse_route_test_failure_stage(
    const char *value, room_service_route_test_failure_stage_t *stage) {
    if (!stage) {
        return -1;
    }

    *stage = ROOM_SERVICE_ROUTE_TEST_FAILURE_NONE;
    if (!value || !value[0]) {
        return 0;
    }
    if (strcmp(value, "after_room_create") == 0) {
        *stage = ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_ROOM_CREATE;
        return 0;
    }
    if (strcmp(value, "after_caller_join") == 0) {
        *stage = ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLER_JOIN;
        return 0;
    }
    if (strcmp(value, "after_callee_join") == 0) {
        *stage = ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLEE_JOIN;
        return 0;
    }

    return -1;
}
#endif

static const char *json_string_field(const json_value_t *obj, const char *key) {
    json_value_t *value;

    if (!obj || !key) {
        return NULL;
    }

    value = json_object_get(obj, key);
    if (!value || json_type(value) != JSON_STRING) {
        return NULL;
    }

    return json_string(value);
}

static int control_auth_enabled(const room_service_app_config_t *config) {
    return config &&
           ((config->control_token && config->control_token[0] != '\0') ||
            (config->auth_active_secret &&
             config->auth_active_secret[0] != '\0'));
}

static turbo_media_auth_config_t signed_auth_config(
    const room_service_app_config_t *config) {
    turbo_media_auth_config_t auth = {0};

    if (!config) {
        return auth;
    }
    auth.issuer = config->auth_issuer;
    auth.active_key_id = config->auth_active_key_id;
    auth.active_secret = config->auth_active_secret;
    auth.previous_key_id = config->auth_previous_key_id;
    auth.previous_secret = config->auth_previous_secret;
    auth.revoked_token_sha256 = config->auth_revoked_token_sha256;
    auth.clock_skew_seconds = config->auth_clock_skew_seconds;
    auth.max_ttl_seconds = config->auth_max_ttl_seconds;
    return auth;
}

static int request_has_control_auth(
    const Req *req, const room_service_app_config_t *config,
    const char *required_scope, const char *room_id,
    const char *participant_id) {
    const char *authorization;
    turbo_media_auth_config_t auth;
    turbo_media_auth_policy_t policy;

    if (!control_auth_enabled(config)) {
        return 1;
    }

    authorization = get_headers(req, "Authorization");
    if (!authorization) {
        authorization = get_headers(req, "authorization");
    }
    auth = signed_auth_config(config);
    memset(&policy, 0, sizeof(policy));
    policy.audience = ROOM_SERVICE_CONTROL_AUDIENCE;
    policy.required_scope = required_scope;
    policy.room_id = room_id;
    policy.participant_id = participant_id;
    return turbo_media_auth_authorize(
               authorization, config->control_token, &auth, &policy) !=
           TURBO_MEDIA_AUTH_DENIED;
}

static room_service_command_access_t command_access_for_type(const char *type) {
    if (!type) {
        return ROOM_SERVICE_COMMAND_ACCESS_WRITE;
    }

    if (strcmp(type, "get_call_center_agent_state") == 0 ||
        strcmp(type, "get_call_center_room") == 0 ||
        strcmp(type, "get_call_center_events") == 0 ||
        strcmp(type, "get_call_center_queue_depth") == 0 ||
        strcmp(type, "get_participant") == 0 ||
        strcmp(type, "get_participant_bandwidth_diagnostic") == 0 ||
        strcmp(type, "get_room_diagnostic") == 0 ||
        strcmp(type, "get_room_state") == 0 ||
        strcmp(type, "get_room_sync_diagnostic") == 0 ||
        strcmp(type, "get_track") == 0 ||
        strcmp(type, "get_subscription") == 0 ||
        strcmp(type, "get_subscription_diagnostic") == 0 ||
        strcmp(type, "get_conference_policy") == 0 ||
        strcmp(type, "peek_call_center_queue") == 0) {
        return ROOM_SERVICE_COMMAND_ACCESS_READ;
    }

    if (strcmp(type, "pop_call_center_queue") == 0 ||
        strcmp(type, "complete_call_center_transfer") == 0 ||
        strcmp(type, "finalize_call_center_room") == 0 ||
        strcmp(type, "start_recording") == 0 ||
        strcmp(type, "stop_recording") == 0 ||
        strcmp(type, "close_room") == 0) {
        return ROOM_SERVICE_COMMAND_ACCESS_DANGEROUS;
    }

    return ROOM_SERVICE_COMMAND_ACCESS_WRITE;
}

static int command_requires_control_auth(const char *type) {
    return command_access_for_type(type) != ROOM_SERVICE_COMMAND_ACCESS_READ;
}

static int require_control_auth(
    Req *req, Res *res, const char *required_scope,
    const char *room_id, const char *participant_id) {
    const room_service_app_config_t *config =
        room_service_app_server_get_config(g_room_service_server);

    if (request_has_control_auth(req, config, required_scope, room_id,
                                 participant_id)) {
        return 0;
    }

    set_header(res, "WWW-Authenticate", "Bearer");
    send_error_json(res, 401, "UNAUTHORIZED", "control token required");
    return -1;
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
static bool request_has_call_scope(const Req *req, room_service_http_api_t *api,
                                   const char *room_id, const char *participant_id,
                                   const char *scope) {
    const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
    if (!config->ccxml_prompt_worker_tenant || !has_ccxml_admission(api, room_id) ||
        !turbo_media_path_id_valid(participant_id, TURBO_PARTICIPANT_ID_MAX)) {
        return false;
    }
    const turbo_media_auth_config_t auth = signed_auth_config(config);
    const turbo_media_auth_policy_t policy = {
        .audience = ROOM_SERVICE_CONTROL_AUDIENCE, .required_scope = scope,
        .room_id = room_id, .participant_id = participant_id
    };
    return turbo_media_auth_authorize(get_headers(req, "Authorization"), NULL, &auth, &policy) ==
           TURBO_MEDIA_AUTH_SIGNED_TOKEN;
}

static bool is_call_control_command(const char *type, const json_value_t *root) {
    if (strcmp(type, "set_participant_session_state") == 0) {
        const char *state = json_string_field(root, "session_state");
        return state && strcmp(state, "connected") == 0;
    }
    return strcmp(type, "issue_call_media_grant") == 0 ||
           strcmp(type, "call_media_published") == 0 ||
           strcmp(type, "call_media_ready") == 0 ||
           strcmp(type, "get_call_input") == 0 ||
           strcmp(type, "submit_call_dtmf") == 0 ||
           strcmp(type, "remove_participant") == 0;
}
#endif

static const char *path_tail(const char *path) {
    const char *tail;

    if (!path || !*path) {
        return NULL;
    }

    tail = strrchr(path, '/');
    if (!tail || !tail[1]) {
        return NULL;
    }

    return tail + 1;
}

static int parse_subscription_diagnostic_path(const char *path, char *room_id,
                                              size_t room_id_size,
                                              char *subscriber_participant_id,
                                              size_t subscriber_size, char *track_id,
                                              size_t track_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    const char *subscriber_start;
    const char *subscriber_end;
    const char *track_start;
    size_t len;

    if (!path || !room_id || !subscriber_participant_id || !track_id) {
        return -1;
    }

    room_id[0] = '\0';
    subscriber_participant_id[0] = '\0';
    track_id[0] = '\0';

    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strncmp(room_end, "/subscription_diagnostic/", 25) != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }
    memcpy(room_id, room_start, len);
    room_id[len] = '\0';

    subscriber_start = room_end + 25;
    subscriber_end = strchr(subscriber_start, '/');
    if (!subscriber_end) {
        return -1;
    }

    len = (size_t)(subscriber_end - subscriber_start);
    if (len == 0 || len >= subscriber_size) {
        return -1;
    }
    memcpy(subscriber_participant_id, subscriber_start, len);
    subscriber_participant_id[len] = '\0';

    track_start = subscriber_end + 1;
    if (!*track_start) {
        return -1;
    }

    len = strlen(track_start);
    if (len >= track_id_size) {
        return -1;
    }
    memcpy(track_id, track_start, len + 1);
    return 0;
}

static int json_bool_field(const json_value_t *obj, const char *key, int def) {
    json_value_t *value;

    if (!obj || !key) {
        return def;
    }

    value = json_object_get(obj, key);
    if (!value || json_type(value) != JSON_BOOL) {
        return def;
    }

    return json_bool(value) ? 1 : 0;
}

static int json_uint32_field(const json_value_t *obj, const char *key,
                             uint32_t *out_value) {
    json_value_t *value;
    double number;

    if (!obj || !key || !out_value) {
        return -1;
    }

    value = json_object_get(obj, key);
    if (!value || json_type(value) != JSON_NUMBER) {
        return -1;
    }

    number = json_number(value);
    if (number < 0 || number > 4294967295.0) {
        return -1;
    }

    *out_value = (uint32_t)number;
    return 0;
}

static int json_uint32_array_field(const json_value_t *obj, const char *key,
                                   uint32_t *values, int max_values, int *out_count) {
    json_value_t *array;
    size_t count;
    size_t i;

    if (!obj || !key || !values || max_values <= 0 || !out_count) {
        return -1;
    }

    *out_count = 0;
    memset(values, 0, sizeof(uint32_t) * (size_t)max_values);

    array = json_object_get(obj, key);
    if (!array) {
        return 0;
    }
    if (json_type(array) != JSON_ARRAY) {
        return -1;
    }

    count = json_array_size(array);
    if ((int)count > max_values) {
        count = (size_t)max_values;
    }

    for (i = 0; i < count; ++i) {
        json_value_t *item = json_array_get(array, i);
        double number;

        if (!item || json_type(item) != JSON_NUMBER) {
            return -1;
        }

        number = json_number(item);
        if (number < 0 || number > 4294967295.0) {
            return -1;
        }

        values[i] = (uint32_t)number;
    }

    *out_count = (int)count;
    return 0;
}

static int append_json_fragment(char **buffer, size_t *length, size_t *capacity,
                                const char *fragment) {
    size_t fragment_len;
    size_t required;
    char *new_buffer;

    if (!buffer || !length || !capacity || !fragment) {
        return -1;
    }

    fragment_len = strlen(fragment);
    required = *length + fragment_len + 1;
    if (required > *capacity) {
        size_t new_capacity = *capacity > 0 ? *capacity : 256;
        while (new_capacity < required) {
            new_capacity *= 2;
        }
        new_buffer = (char *)realloc(*buffer, new_capacity);
        if (!new_buffer) {
            return -1;
        }
        *buffer = new_buffer;
        *capacity = new_capacity;
    }

    memcpy(*buffer + *length, fragment, fragment_len + 1);
    *length += fragment_len;
    return 0;
}

static turbo_room_type_t parse_room_type(const char *value) {
    if (!value || strcmp(value, "conference") == 0) {
        return TURBO_ROOM_TYPE_CONFERENCE;
    }
    if (strcmp(value, "call") == 0) {
        return TURBO_ROOM_TYPE_CALL;
    }
    if (strcmp(value, "webinar") == 0) {
        return TURBO_ROOM_TYPE_WEBINAR;
    }
    return 0;
}

static turbo_participant_role_t parse_role(const char *value) {
    if (!value || strcmp(value, "guest") == 0) {
        return TURBO_PARTICIPANT_ROLE_GUEST;
    }
    if (strcmp(value, "host") == 0) {
        return TURBO_PARTICIPANT_ROLE_HOST;
    }
    if (strcmp(value, "cohost") == 0) {
        return TURBO_PARTICIPANT_ROLE_COHOST;
    }
    if (strcmp(value, "audience") == 0) {
        return TURBO_PARTICIPANT_ROLE_AUDIENCE;
    }
    if (strcmp(value, "customer") == 0) {
        return TURBO_PARTICIPANT_ROLE_CUSTOMER;
    }
    if (strcmp(value, "agent") == 0) {
        return TURBO_PARTICIPANT_ROLE_AGENT;
    }
    if (strcmp(value, "supervisor") == 0) {
        return TURBO_PARTICIPANT_ROLE_SUPERVISOR;
    }
    if (strcmp(value, "qa_observer") == 0 || strcmp(value, "qa") == 0) {
        return TURBO_PARTICIPANT_ROLE_QA_OBSERVER;
    }
    if (strcmp(value, "bot") == 0) {
        return TURBO_PARTICIPANT_ROLE_BOT;
    }
    return 0;
}

static turbo_call_center_supervisor_mode_t parse_call_center_supervisor_mode(
    const char *value) {
    if (!value || strcmp(value, "none") == 0) {
        return TURBO_CALL_CENTER_SUPERVISOR_NONE;
    }
    if (strcmp(value, "monitor") == 0) {
        return TURBO_CALL_CENTER_SUPERVISOR_MONITOR;
    }
    if (strcmp(value, "whisper") == 0) {
        return TURBO_CALL_CENTER_SUPERVISOR_WHISPER;
    }
    if (strcmp(value, "barge") == 0) {
        return TURBO_CALL_CENTER_SUPERVISOR_BARGE;
    }
    return -1;
}

static const char *call_center_supervisor_mode_name(
    turbo_call_center_supervisor_mode_t mode) {
    switch (mode) {
        case TURBO_CALL_CENTER_SUPERVISOR_MONITOR: return "monitor";
        case TURBO_CALL_CENTER_SUPERVISOR_WHISPER: return "whisper";
        case TURBO_CALL_CENTER_SUPERVISOR_BARGE: return "barge";
        case TURBO_CALL_CENTER_SUPERVISOR_NONE:
        default: return "none";
    }
}

static turbo_call_center_queue_side_t parse_call_center_queue_side(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "caller") == 0 || strcmp(value, "customer") == 0) {
        return TURBO_CALL_CENTER_QUEUE_CALLER;
    }
    if (strcmp(value, "callee") == 0 || strcmp(value, "agent") == 0) {
        return TURBO_CALL_CENTER_QUEUE_CALLEE;
    }
    return 0;
}

static turbo_room_track_kind_t parse_track_kind(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "audio") == 0) {
        return TURBO_ROOM_TRACK_AUDIO;
    }
    if (strcmp(value, "video") == 0) {
        return TURBO_ROOM_TRACK_VIDEO;
    }
    return 0;
}

static turbo_room_track_source_t parse_track_source(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "mic") == 0) {
        return TURBO_ROOM_SOURCE_MIC;
    }
    if (strcmp(value, "camera") == 0) {
        return TURBO_ROOM_SOURCE_CAMERA;
    }
    if (strcmp(value, "screen") == 0) {
        return TURBO_ROOM_SOURCE_SCREEN;
    }
    return 0;
}

static turbo_room_video_layer_t parse_video_layer(const char *value) {
    if (!value || strcmp(value, "none") == 0) {
        return TURBO_ROOM_VIDEO_LAYER_NONE;
    }
    if (strcmp(value, "low") == 0) {
        return TURBO_ROOM_VIDEO_LAYER_LOW;
    }
    if (strcmp(value, "medium") == 0 || strcmp(value, "mid") == 0) {
        return TURBO_ROOM_VIDEO_LAYER_MEDIUM;
    }
    if (strcmp(value, "high") == 0) {
        return TURBO_ROOM_VIDEO_LAYER_HIGH;
    }
    return 0;
}

static turbo_participant_session_state_t parse_session_state(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "none") == 0) {
        return TURBO_PARTICIPANT_SESSION_NONE;
    }
    if (strcmp(value, "negotiating") == 0) {
        return TURBO_PARTICIPANT_SESSION_NEGOTIATING;
    }
    if (strcmp(value, "connected") == 0) {
        return TURBO_PARTICIPANT_SESSION_CONNECTED;
    }
    if (strcmp(value, "reconnecting") == 0) {
        return TURBO_PARTICIPANT_SESSION_RECONNECTING;
    }
    if (strcmp(value, "failed") == 0) {
        return TURBO_PARTICIPANT_SESSION_FAILED;
    }
    if (strcmp(value, "closed") == 0) {
        return TURBO_PARTICIPANT_SESSION_CLOSED;
    }
    return 0;
}

static turbo_call_center_agent_state_t parse_call_center_agent_state(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "available") == 0) {
        return TURBO_CALL_CENTER_AGENT_AVAILABLE;
    }
    if (strcmp(value, "reserved") == 0) {
        return TURBO_CALL_CENTER_AGENT_RESERVED;
    }
    if (strcmp(value, "busy") == 0) {
        return TURBO_CALL_CENTER_AGENT_BUSY;
    }
    if (strcmp(value, "offline") == 0) {
        return TURBO_CALL_CENTER_AGENT_OFFLINE;
    }
    if (strcmp(value, "wrap_up") == 0 || strcmp(value, "wrapup") == 0) {
        return TURBO_CALL_CENTER_AGENT_WRAP_UP;
    }
    return 0;
}

static turbo_call_center_room_state_t parse_call_center_room_state(const char *value) {
    if (!value) {
        return 0;
    }
    if (strcmp(value, "active") == 0) {
        return TURBO_CALL_CENTER_ROOM_ACTIVE;
    }
    if (strcmp(value, "wrap_up") == 0 || strcmp(value, "wrapup") == 0) {
        return TURBO_CALL_CENTER_ROOM_WRAP_UP;
    }
    if (strcmp(value, "completed") == 0) {
        return TURBO_CALL_CENTER_ROOM_COMPLETED;
    }
    return 0;
}

static const char *room_status_name(turbo_room_status_t status) {
    switch (status) {
        case TURBO_ROOM_STATUS_OPEN: return "open";
        case TURBO_ROOM_STATUS_ACTIVE: return "active";
        case TURBO_ROOM_STATUS_CLOSING: return "closing";
        case TURBO_ROOM_STATUS_CLOSED: return "closed";
        default: return "unknown";
    }
}

static const char *recording_state_name(turbo_room_recording_state_t state) {
    switch (state) {
        case TURBO_ROOM_RECORDING_STOPPED: return "stopped";
        case TURBO_ROOM_RECORDING_STARTING: return "starting";
        case TURBO_ROOM_RECORDING_ACTIVE: return "active";
        case TURBO_ROOM_RECORDING_STOPPING: return "stopping";
        case TURBO_ROOM_RECORDING_FAILED: return "failed";
        default: return "unknown";
    }
}

static const char *participant_role_name(turbo_participant_role_t role) {
    switch (role) {
        case TURBO_PARTICIPANT_ROLE_HOST: return "host";
        case TURBO_PARTICIPANT_ROLE_COHOST: return "cohost";
        case TURBO_PARTICIPANT_ROLE_GUEST: return "guest";
        case TURBO_PARTICIPANT_ROLE_AUDIENCE: return "audience";
        case TURBO_PARTICIPANT_ROLE_CUSTOMER: return "customer";
        case TURBO_PARTICIPANT_ROLE_AGENT: return "agent";
        case TURBO_PARTICIPANT_ROLE_SUPERVISOR: return "supervisor";
        case TURBO_PARTICIPANT_ROLE_QA_OBSERVER: return "qa_observer";
        case TURBO_PARTICIPANT_ROLE_BOT: return "bot";
        default: return "unknown";
    }
}

static const char *participant_session_state_name(turbo_participant_session_state_t state) {
    switch (state) {
        case TURBO_PARTICIPANT_SESSION_NONE: return "none";
        case TURBO_PARTICIPANT_SESSION_NEGOTIATING: return "negotiating";
        case TURBO_PARTICIPANT_SESSION_CONNECTED: return "connected";
        case TURBO_PARTICIPANT_SESSION_RECONNECTING: return "reconnecting";
        case TURBO_PARTICIPANT_SESSION_FAILED: return "failed";
        case TURBO_PARTICIPANT_SESSION_CLOSED: return "closed";
        default: return "unknown";
    }
}

static const char *call_center_queue_side_name(turbo_call_center_queue_side_t side) {
    switch (side) {
        case TURBO_CALL_CENTER_QUEUE_CALLER: return "caller";
        case TURBO_CALL_CENTER_QUEUE_CALLEE: return "callee";
        default: return "unknown";
    }
}

static const char *call_center_agent_state_name(turbo_call_center_agent_state_t state) {
    switch (state) {
        case TURBO_CALL_CENTER_AGENT_AVAILABLE: return "available";
        case TURBO_CALL_CENTER_AGENT_RESERVED: return "reserved";
        case TURBO_CALL_CENTER_AGENT_BUSY: return "busy";
        case TURBO_CALL_CENTER_AGENT_OFFLINE: return "offline";
        case TURBO_CALL_CENTER_AGENT_WRAP_UP: return "wrap_up";
        default: return "unknown";
    }
}

static const char *call_center_room_state_name(turbo_call_center_room_state_t state) {
    switch (state) {
        case TURBO_CALL_CENTER_ROOM_ACTIVE: return "active";
        case TURBO_CALL_CENTER_ROOM_WRAP_UP: return "wrap_up";
        case TURBO_CALL_CENTER_ROOM_COMPLETED: return "completed";
        default: return "unknown";
    }
}

static const char *track_kind_name(turbo_room_track_kind_t kind) {
    switch (kind) {
        case TURBO_ROOM_TRACK_AUDIO: return "audio";
        case TURBO_ROOM_TRACK_VIDEO: return "video";
        default: return "unknown";
    }
}

static const char *track_source_name(turbo_room_track_source_t source) {
    switch (source) {
        case TURBO_ROOM_SOURCE_MIC: return "mic";
        case TURBO_ROOM_SOURCE_CAMERA: return "camera";
        case TURBO_ROOM_SOURCE_SCREEN: return "screen";
        default: return "unknown";
    }
}

static const char *video_layer_name(turbo_room_video_layer_t layer) {
    switch (layer) {
        case TURBO_ROOM_VIDEO_LAYER_NONE: return "none";
        case TURBO_ROOM_VIDEO_LAYER_LOW: return "low";
        case TURBO_ROOM_VIDEO_LAYER_MEDIUM: return "medium";
        case TURBO_ROOM_VIDEO_LAYER_HIGH: return "high";
        default: return "unknown";
    }
}

static turbo_room_video_layer_t resolve_subscription_max_layer(
    const turbo_room_subscription_summary_t *summary) {
    if (!summary || !summary->enabled || summary->muted) {
        return TURBO_ROOM_VIDEO_LAYER_NONE;
    }
    if (summary->target_layer != TURBO_ROOM_VIDEO_LAYER_NONE) {
        return summary->target_layer;
    }
    if (summary->preferred_layer != TURBO_ROOM_VIDEO_LAYER_NONE) {
        return summary->preferred_layer;
    }
    return TURBO_ROOM_VIDEO_LAYER_HIGH;
}

static char *conference_policy_json(room_service_app_server_t *server,
                                    const char *room_id) {
    room_service_conference_policy_t policy;
    char *json;

    if (!server || !room_id ||
        room_service_app_server_get_conference_policy(server, room_id, &policy) != 0 ||
        !policy.available) {
        return NULL;
    }

    json = (char *)malloc(512);
    if (!json) {
        return NULL;
    }

    snprintf(json, 512,
             "{"
             "\"room_id\":\"%s\","
             "\"layout_mode\":\"%s\","
             "\"active_speaker_participant_id\":\"%s\","
             "\"pinned_participant_id\":\"%s\","
             "\"supervisor_mode\":\"%s\","
             "\"version\":%lld"
             "}",
             policy.room_id,
             policy.layout_mode,
             policy.active_speaker_participant_id,
             policy.pinned_participant_id,
             call_center_supervisor_mode_name(policy.supervisor_mode),
             (long long)policy.version);
    return json;
}

static int current_call_center_supervisor_mode(
    room_service_app_server_t *server, const char *room_id,
    turbo_call_center_supervisor_mode_t *mode) {
    room_service_conference_policy_t policy;

    if (mode) {
        *mode = TURBO_CALL_CENTER_SUPERVISOR_NONE;
    }
    if (!server || !room_id || !mode) {
        return -1;
    }
    if (room_service_app_server_get_conference_policy(server, room_id, &policy) == 0 &&
        policy.available) {
        *mode = policy.supervisor_mode;
    }
    return 0;
}

static int reconcile_call_center_policy_for_room(
    room_service_app_server_t *server, turbo_room_service_t *service,
    const char *room_id, room_service_conference_policy_apply_result_t *result) {
    turbo_call_center_room_summary_t call_center_room;
    turbo_call_center_supervisor_mode_t supervisor_mode =
        TURBO_CALL_CENTER_SUPERVISOR_NONE;

    if (result) {
        memset(result, 0, sizeof(*result));
    }
    if (!server || !service || !room_id) {
        return -1;
    }
    if (turbo_room_service_get_call_center_room_summary(service, room_id,
                                                        &call_center_room) != 0 ||
        !call_center_room.available) {
        return 0;
    }
    if (current_call_center_supervisor_mode(server, room_id, &supervisor_mode) != 0) {
        return -1;
    }
    return room_service_app_server_apply_call_center_policy(server, room_id,
                                                            supervisor_mode, result);
}

static int is_call_center_observer_role(turbo_participant_role_t role) {
    return role == TURBO_PARTICIPANT_ROLE_SUPERVISOR ||
           role == TURBO_PARTICIPANT_ROLE_QA_OBSERVER ||
           role == TURBO_PARTICIPANT_ROLE_BOT;
}

static void record_call_center_event_if_room(
    room_service_app_server_t *server, turbo_room_service_t *service,
    const char *room_id, const char *event_type, const char *participant_id,
    const char *peer_participant_id, const char *state, const char *detail) {
    turbo_call_center_room_summary_t summary;

    if (!server || !service || !room_id || !event_type) {
        return;
    }
    if (turbo_room_service_get_call_center_room_summary(service, room_id, &summary) != 0 ||
        !summary.available) {
        return;
    }
    (void)room_service_app_server_record_call_center_event(
        server, room_id, event_type, participant_id, peer_participant_id, state, detail);
}

static char *room_summary_json(turbo_room_service_t *service, const char *room_id) {
    turbo_room_summary_t summary;
    char *json;

    if (!service || !room_id ||
        turbo_room_service_get_room_summary(service, room_id, &summary) != 0) {
        return NULL;
    }

    json = (char *)malloc(1024);
    if (!json) {
        return NULL;
    }

    snprintf(
        json, 1024,
        "{"
        "\"room_id\":\"%s\","
        "\"room_type\":%d,"
        "\"status\":\"%s\","
        "\"assigned_sfu_node\":\"%s\","
        "\"recording_state\":\"%s\","
        "\"recording_id\":\"%s\","
        "\"recording_mode\":\"%s\","
        "\"participant_count\":%d,"
        "\"published_track_count\":%d,"
        "\"subscription_count\":%d,"
        "\"version\":%lld"
        "}",
        summary.room_id,
        (int)summary.room_type,
        room_status_name(summary.status),
        summary.assigned_sfu_node,
        recording_state_name(summary.recording_state),
        summary.recording_id,
        summary.recording_mode,
        summary.participant_count,
        summary.published_track_count,
        summary.subscription_count,
        (long long)summary.version);

    return json;
}

static char *call_center_queue_entry_summary_json(
    const turbo_call_center_queue_entry_summary_t *summary) {
    char *json;

    if (!summary) {
        return NULL;
    }

    json = (char *)malloc(384);
    if (!json) {
        return NULL;
    }

    snprintf(json, 384,
             "{"
             "\"queue_id\":\"%s\","
             "\"side\":\"%s\","
             "\"entry_id\":\"%s\","
             "\"endpoint_id\":\"%s\","
             "\"priority\":%d,"
             "\"sequence\":%lld,"
             "\"version\":%lld"
             "}",
             summary->queue_id,
             call_center_queue_side_name(summary->side),
             summary->entry_id,
             summary->endpoint_id,
             summary->priority,
             (long long)summary->sequence,
             (long long)summary->version);

    return json;
}

static char *call_center_queue_match_summary_json(
    const turbo_call_center_queue_match_summary_t *summary) {
    char *caller_json = NULL;
    char *callee_json = NULL;
    char *json;
    size_t len;

    if (!summary) {
        return NULL;
    }

    if (summary->matched) {
        caller_json = call_center_queue_entry_summary_json(&summary->caller);
        callee_json = call_center_queue_entry_summary_json(&summary->callee);
        if (!caller_json || !callee_json) {
            free(caller_json);
            free(callee_json);
            return NULL;
        }
    }

    len = (caller_json ? strlen(caller_json) : 4) +
          (callee_json ? strlen(callee_json) : 4) + 64;
    json = (char *)malloc(len);
    if (!json) {
        free(caller_json);
        free(callee_json);
        return NULL;
    }

    snprintf(json, len,
             "{"
             "\"matched\":%s,"
             "\"caller\":%s,"
             "\"callee\":%s"
             "}",
             summary->matched ? "true" : "false",
             caller_json ? caller_json : "null",
             callee_json ? callee_json : "null");

    free(caller_json);
    free(callee_json);
    return json;
}

static char *call_center_agent_state_summary_json(
    const turbo_call_center_agent_state_summary_t *summary) {
    char *json;

    if (!summary) {
        return NULL;
    }

    json = (char *)malloc(256);
    if (!json) {
        return NULL;
    }

    snprintf(json, 256,
             "{"
             "\"endpoint_id\":\"%s\","
             "\"state\":\"%s\","
             "\"explicit_state\":%s,"
             "\"version\":%lld"
             "}",
             summary->endpoint_id,
             call_center_agent_state_name(summary->state),
             summary->explicit_state ? "true" : "false",
             (long long)summary->version);
    return json;
}

static char *call_center_room_summary_json(
    const turbo_call_center_room_summary_t *summary) {
    char *json;

    if (!summary) {
        return NULL;
    }

    json = (char *)malloc(448);
    if (!json) {
        return NULL;
    }

    snprintf(json, 448,
             "{"
             "\"room_id\":\"%s\","
             "\"state\":\"%s\","
             "\"customer_participant_id\":\"%s\","
             "\"agent_participant_id\":\"%s\","
             "\"consult_agent_participant_id\":\"%s\","
             "\"disposition_code\":\"%s\","
             "\"version\":%lld"
             "}",
             summary->room_id,
             call_center_room_state_name(summary->state),
             summary->customer_participant_id,
             summary->agent_participant_id,
             summary->consult_agent_participant_id,
             summary->disposition_code,
             (long long)summary->version);
    return json;
}

static char *call_center_route_result_json(
    const char *room_id,
    const turbo_call_center_queue_entry_summary_t *caller,
    const turbo_call_center_queue_entry_summary_t *callee) {
    turbo_call_center_queue_match_summary_t match;
    char *match_json;
    char *json;
    size_t len;

    if (!room_id || !caller || !callee) {
        return NULL;
    }

    memset(&match, 0, sizeof(match));
    match.matched = 1;
    match.caller = *caller;
    match.callee = *callee;

    match_json = call_center_queue_match_summary_json(&match);
    if (!match_json) {
        return NULL;
    }

    len = strlen(room_id) + strlen(match_json) + 64;
    json = (char *)malloc(len);
    if (!json) {
        free(match_json);
        return NULL;
    }

    snprintf(json, len,
             "{"
             "\"room_id\":\"%s\","
             "\"match\":%s"
             "}",
             room_id, match_json);

    free(match_json);
    return json;
}

static char *call_center_event_json(const room_service_call_center_event_t *event) {
    char *json;

    if (!event) {
        return NULL;
    }

    json = (char *)malloc(512);
    if (!json) {
        return NULL;
    }

    snprintf(json, 512,
             "{"
             "\"sequence\":%lld,"
             "\"room_id\":\"%s\","
             "\"event_type\":\"%s\","
             "\"participant_id\":\"%s\","
             "\"peer_participant_id\":\"%s\","
             "\"state\":\"%s\","
             "\"detail\":\"%s\""
             "}",
             (long long)event->sequence,
             event->room_id,
             event->event_type,
             event->participant_id,
             event->peer_participant_id,
             event->state,
             event->detail);
    return json;
}

static char *call_center_events_json(room_service_app_server_t *server, const char *room_id,
                                     int64_t after_sequence, int limit) {
    room_service_call_center_event_t events[64];
    char *events_json = NULL;
    char *result = NULL;
    size_t events_len = 0;
    size_t events_cap = 0;
    int count = 0;
    int64_t latest_sequence = 0;
    int i;

    if (!server || !room_id) {
        return NULL;
    }

    if (room_service_app_server_list_call_center_events(server, room_id, after_sequence,
                                                        limit, events,
                                                        (int)(sizeof(events) /
                                                              sizeof(events[0])),
                                                        &count, &latest_sequence) != 0) {
        return NULL;
    }

    if (append_json_fragment(&events_json, &events_len, &events_cap, "[") != 0) {
        goto cleanup;
    }

    for (i = 0; i < count; ++i) {
        char *event_json = call_center_event_json(&events[i]);

        if (!event_json) {
            goto cleanup;
        }
        if (i > 0 &&
            append_json_fragment(&events_json, &events_len, &events_cap, ",") != 0) {
            free(event_json);
            goto cleanup;
        }
        if (append_json_fragment(&events_json, &events_len, &events_cap, event_json) != 0) {
            free(event_json);
            goto cleanup;
        }
        free(event_json);
    }

    if (append_json_fragment(&events_json, &events_len, &events_cap, "]") != 0) {
        goto cleanup;
    }

    {
        size_t len = strlen(room_id) + strlen(events_json) + 96;
        result = (char *)malloc(len);
        if (!result) {
            goto cleanup;
        }
        snprintf(result, len,
                 "{"
                 "\"room_id\":\"%s\","
                 "\"latest_sequence\":%lld,"
                 "\"events\":%s"
                 "}",
                 room_id,
                 (long long)latest_sequence,
                 events_json);
    }

cleanup:
    free(events_json);
    return result;
}

static char *participant_summary_json(turbo_room_service_t *service, const char *room_id,
                                      const char *participant_id, const char *interaction_id) {
    turbo_room_participant_summary_t summary;
    int effective_bandwidth_bps = 0;
    int is_explicit_bandwidth = 0;
    char *json;

    if (!service || !room_id || !participant_id ||
        turbo_room_service_get_participant_summary(service, room_id, participant_id, &summary) != 0) {
        return NULL;
    }
    turbo_room_service_get_effective_receiver_bandwidth(service, room_id, participant_id,
                                                        &effective_bandwidth_bps,
                                                        &is_explicit_bandwidth);

    const size_t capacity = 768 + (interaction_id ? strlen(interaction_id) + sizeof("\"interaction_id\":\"\",") : 0);
    json = (char *)malloc(capacity);
    if (!json) {
        return NULL;
    }

    const int written = snprintf(json, capacity,
             "{"
             "\"participant_id\":\"%s\","
             "\"call_generation\":%llu,"
             "%s%s%s"
             "\"user_id\":\"%s\","
             "\"display_name\":\"%s\","
             "\"role\":\"%s\","
             "\"session_state\":\"%s\","
             "\"bandwidth_bps\":%d,"
             "\"effective_receiver_bandwidth_bps\":%d,"
             "\"bandwidth_source\":\"%s\","
             "\"version\":%lld"
             "}",
             summary.participant_id,
             (unsigned long long)summary.call_generation,
             interaction_id ? "\"interaction_id\":\"" : "",
             interaction_id ? interaction_id : "", interaction_id ? "\"," : "",
             summary.user_id,
             summary.display_name,
             participant_role_name(summary.role),
             participant_session_state_name(summary.session_state),
             summary.bandwidth_bps,
             effective_bandwidth_bps,
             is_explicit_bandwidth ? "explicit" : "subscription_derived",
             (long long)summary.version);
    if (written < 0 || (size_t)written >= capacity) {
        free(json);
        return NULL;
    }

    return json;
}

static char *participant_bandwidth_diagnostic_json(room_service_app_server_t *server,
                                                   turbo_room_service_t *service,
                                                   const char *room_id,
                                                   const char *participant_id,
                                                   int *out_in_sync) {
    turbo_room_summary_t room_summary;
    turbo_room_participant_summary_t participant_summary;
    room_service_sfu_participant_stats_t sfu_stats;
    int effective_bandwidth_bps = 0;
    int is_explicit_bandwidth = 0;
    const char *mirror_status = "ok";
    const char *bandwidth_source;
    int in_sync = 0;
    char *participant_json;
    char *json;
    char sfu_json[1024];
    size_t len;
    int fetch_rc;

    if (!server || !service || !room_id || !participant_id) {
        return NULL;
    }

    if (out_in_sync) {
        *out_in_sync = 0;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        turbo_room_service_get_participant_summary(service, room_id, participant_id,
                                                   &participant_summary) != 0 ||
        turbo_room_service_get_effective_receiver_bandwidth(service, room_id, participant_id,
                                                            &effective_bandwidth_bps,
                                                            &is_explicit_bandwidth) != 0) {
        return NULL;
    }

    participant_json = participant_summary_json(service, room_id, participant_id, NULL);
    if (!participant_json) {
        return NULL;
    }

    bandwidth_source = is_explicit_bandwidth ? "explicit" : "subscription_derived";
    memset(&sfu_stats, 0, sizeof(sfu_stats));
    if (room_summary.assigned_sfu_node[0] == '\0') {
        mirror_status = "unassigned";
        snprintf(sfu_json, sizeof(sfu_json), "null");
    } else {
        fetch_rc = room_service_app_server_fetch_participant_stats(
            server, room_id, participant_id, &sfu_stats);
        if (fetch_rc != 0) {
            mirror_status = "error";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else if (!sfu_stats.available) {
            mirror_status = "unavailable";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else if (!sfu_stats.found) {
            mirror_status = "not_found";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else {
            mirror_status = "ok";
            snprintf(sfu_json, sizeof(sfu_json),
                     "{"
                     "\"participant_id\":\"%s\","
                     "\"stream_count\":%d,"
                     "\"available_bandwidth\":%d,"
                     "\"packets_sent\":%lld,"
                     "\"bytes_sent\":%lld,"
                     "\"packets_received\":%lld,"
                     "\"bytes_received\":%lld"
                     "}",
                     sfu_stats.participant_id,
                     sfu_stats.stream_count,
                     sfu_stats.available_bandwidth,
                     (long long)sfu_stats.packets_sent,
                     (long long)sfu_stats.bytes_sent,
                     (long long)sfu_stats.packets_received,
                     (long long)sfu_stats.bytes_received);
            in_sync = strcmp(participant_id, sfu_stats.participant_id) == 0 &&
                      effective_bandwidth_bps == sfu_stats.available_bandwidth;
        }
    }

    len = strlen(participant_json) + strlen(sfu_json) + strlen(room_id) +
          strlen(participant_id) + strlen(mirror_status) + strlen(bandwidth_source) + 768;
    json = (char *)malloc(len);
    if (!json) {
        free(participant_json);
        return NULL;
    }

    snprintf(json, len,
             "{"
             "\"room_id\":\"%s\","
             "\"participant_id\":\"%s\","
             "\"local_participant\":%s,"
             "\"expected_bandwidth\":{"
             "\"effective_receiver_bandwidth_bps\":%d,"
             "\"bandwidth_source\":\"%s\""
             "},"
             "\"sfu_mirror_status\":\"%s\","
             "\"sfu_participant_stats\":%s,"
             "\"in_sync\":%s"
             "}",
             room_id,
             participant_id,
             participant_json,
             effective_bandwidth_bps,
             bandwidth_source,
             mirror_status,
             sfu_json,
             in_sync ? "true" : "false");

    if (out_in_sync) {
        *out_in_sync = in_sync;
    }

    free(participant_json);
    return json;
}

static char *track_summary_json(turbo_room_service_t *service, const char *room_id,
                                const char *track_id) {
    turbo_room_track_summary_t summary;
    char *json;
    char layer_json[96];
    int written;
    int i;

    if (!service || !room_id || !track_id ||
        turbo_room_service_get_track_summary(service, room_id, track_id, &summary) != 0) {
        return NULL;
    }

    json = (char *)malloc(768);
    if (!json) {
        return NULL;
    }

    written = snprintf(layer_json, sizeof(layer_json), "[");
    if (written < 0 || written >= (int)sizeof(layer_json)) {
        free(json);
        return NULL;
    }

    for (i = 0; i < summary.layer_count && i < 3; ++i) {
        int rc = snprintf(layer_json + written, sizeof(layer_json) - (size_t)written,
                          "%s%u", i == 0 ? "" : ",",
                          (unsigned)summary.layer_ssrcs[i]);
        if (rc < 0 || rc >= (int)(sizeof(layer_json) - (size_t)written)) {
            free(json);
            return NULL;
        }
        written += rc;
    }

    if (snprintf(layer_json + written, sizeof(layer_json) - (size_t)written, "]")
        >= (int)(sizeof(layer_json) - (size_t)written)) {
        free(json);
        return NULL;
    }

    snprintf(json, 768,
             "{"
             "\"track_id\":\"%s\","
             "\"owner_participant_id\":\"%s\","
             "\"kind\":\"%s\","
             "\"source\":\"%s\","
             "\"codec_name\":\"%s\","
             "\"simulcast_enabled\":%s,"
             "\"muted\":%s,"
             "\"main_ssrc\":%u,"
             "\"layer_ssrcs\":%s,"
             "\"layer_count\":%d,"
             "\"version\":%lld"
             "}",
             summary.track_id,
             summary.owner_participant_id,
             track_kind_name(summary.kind),
             track_source_name(summary.source),
             summary.codec_name,
             summary.simulcast_enabled ? "true" : "false",
             summary.muted ? "true" : "false",
             (unsigned)summary.main_ssrc,
             layer_json,
             summary.layer_count,
             (long long)summary.version);

    return json;
}

static char *subscription_summary_json(turbo_room_service_t *service, const char *room_id,
                                       const char *subscriber_participant_id,
                                       const char *track_id) {
    turbo_room_subscription_summary_t summary;
    char *json;

    if (!service || !room_id || !subscriber_participant_id || !track_id ||
        turbo_room_service_get_subscription_summary(service, room_id, subscriber_participant_id,
                                                    track_id, &summary) != 0) {
        return NULL;
    }

    json = (char *)malloc(768);
    if (!json) {
        return NULL;
    }

    snprintf(json, 768,
             "{"
             "\"subscriber_participant_id\":\"%s\","
             "\"track_id\":\"%s\","
             "\"enabled\":%s,"
             "\"priority\":%d,"
             "\"preferred_layer\":\"%s\","
             "\"target_layer\":\"%s\","
             "\"muted\":%s,"
             "\"policy_source\":\"%s\","
             "\"version\":%lld"
             "}",
             summary.subscriber_participant_id,
             summary.track_id,
             summary.enabled ? "true" : "false",
             summary.priority,
             video_layer_name(summary.preferred_layer),
             video_layer_name(summary.target_layer),
             summary.muted ? "true" : "false",
             summary.policy_source,
             (long long)summary.version);

    return json;
}

static char *subscription_diagnostic_json(room_service_app_server_t *server,
                                          turbo_room_service_t *service,
                                          const char *room_id,
                                          const char *subscriber_participant_id,
                                          const char *track_id,
                                          int *out_in_sync) {
    turbo_room_summary_t room_summary;
    turbo_room_subscription_summary_t subscription_summary;
    turbo_room_track_summary_t track_summary;
    room_service_sfu_track_subscription_t sfu_subscription;
    turbo_room_video_layer_t expected_max_layer;
    const char *mirror_status = "ok";
    int expected_enabled;
    int in_sync = 0;
    char *subscription_json;
    char *track_json;
    char *json;
    char sfu_json[512];
    size_t len;
    int fetch_rc;

    if (!server || !service || !room_id || !subscriber_participant_id || !track_id) {
        return NULL;
    }

    if (out_in_sync) {
        *out_in_sync = 0;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        turbo_room_service_get_subscription_summary(service, room_id,
                                                    subscriber_participant_id, track_id,
                                                    &subscription_summary) != 0 ||
        turbo_room_service_get_track_summary(service, room_id, track_id, &track_summary) != 0) {
        return NULL;
    }

    subscription_json = subscription_summary_json(service, room_id,
                                                  subscriber_participant_id, track_id);
    track_json = track_summary_json(service, room_id, track_id);
    if (!subscription_json || !track_json) {
        free(subscription_json);
        free(track_json);
        return NULL;
    }

    const int effective_muted = subscription_summary.muted || track_summary.muted;
    turbo_room_subscription_summary_t effective_subscription = subscription_summary;
    effective_subscription.muted = effective_muted;
    expected_enabled = subscription_summary.enabled && !effective_muted;
    expected_max_layer = resolve_subscription_max_layer(&effective_subscription);

    memset(&sfu_subscription, 0, sizeof(sfu_subscription));
    if (room_summary.assigned_sfu_node[0] == '\0') {
        mirror_status = "unassigned";
        snprintf(sfu_json, sizeof(sfu_json), "null");
    } else {
        fetch_rc = room_service_app_server_fetch_track_subscription(
            server, room_id, subscriber_participant_id, track_id, &sfu_subscription);
        if (fetch_rc != 0) {
            mirror_status = "error";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else if (!sfu_subscription.available) {
            mirror_status = "unavailable";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else if (!sfu_subscription.found) {
            mirror_status = "not_found";
            snprintf(sfu_json, sizeof(sfu_json), "null");
        } else {
            mirror_status = "ok";
            snprintf(sfu_json, sizeof(sfu_json),
                     "{"
                     "\"receiver_participant_id\":\"%s\","
                     "\"sender_participant_id\":\"%s\","
                     "\"track_id\":\"%s\","
                     "\"enabled\":%s,"
                     "\"priority\":%d,"
                     "\"preferred_layer\":\"%s\","
                     "\"target_layer\":\"%s\","
                     "\"muted\":%s,"
                     "\"policy_source\":\"%s\","
                     "\"max_layer\":\"%s\""
                     "}",
                     sfu_subscription.receiver_participant_id,
                     sfu_subscription.sender_participant_id,
                     sfu_subscription.track_id,
                     sfu_subscription.enabled ? "true" : "false",
                     sfu_subscription.priority,
                     video_layer_name(sfu_subscription.preferred_layer),
                     video_layer_name(sfu_subscription.target_layer),
                     sfu_subscription.muted ? "true" : "false",
                     sfu_subscription.policy_source,
                     video_layer_name(sfu_subscription.max_layer));
            in_sync = expected_enabled == sfu_subscription.enabled &&
                      subscription_summary.priority == sfu_subscription.priority &&
                      subscription_summary.preferred_layer ==
                          sfu_subscription.preferred_layer &&
                      subscription_summary.target_layer == sfu_subscription.target_layer &&
                      effective_muted == sfu_subscription.muted &&
                      strcmp(subscription_summary.policy_source,
                             sfu_subscription.policy_source) == 0 &&
                      expected_max_layer == sfu_subscription.max_layer &&
                      strcmp(subscriber_participant_id,
                             sfu_subscription.receiver_participant_id) == 0 &&
                      strcmp(track_id, sfu_subscription.track_id) == 0 &&
                      strcmp(track_summary.owner_participant_id,
                             sfu_subscription.sender_participant_id) == 0;
        }
    }

    len = strlen(subscription_json) + strlen(track_json) + strlen(sfu_json) +
          strlen(room_id) + strlen(subscriber_participant_id) + strlen(track_id) +
          strlen(track_summary.owner_participant_id) + strlen(mirror_status) + 1024;
    json = (char *)malloc(len);
    if (!json) {
        free(subscription_json);
        free(track_json);
        return NULL;
    }

    snprintf(json, len,
             "{"
             "\"room_id\":\"%s\","
             "\"subscriber_participant_id\":\"%s\","
             "\"track_id\":\"%s\","
             "\"local_subscription\":%s,"
             "\"local_track\":%s,"
             "\"expected_execution\":{"
             "\"receiver_participant_id\":\"%s\","
             "\"sender_participant_id\":\"%s\","
             "\"track_id\":\"%s\","
             "\"enabled\":%s,"
             "\"priority\":%d,"
             "\"preferred_layer\":\"%s\","
             "\"target_layer\":\"%s\","
             "\"muted\":%s,"
             "\"policy_source\":\"%s\","
             "\"max_layer\":\"%s\""
             "},"
             "\"sfu_mirror_status\":\"%s\","
             "\"sfu_track_subscription\":%s,"
             "\"in_sync\":%s"
             "}",
             room_id,
             subscriber_participant_id,
             track_id,
             subscription_json,
             track_json,
             subscriber_participant_id,
             track_summary.owner_participant_id,
             track_id,
             expected_enabled ? "true" : "false",
             subscription_summary.priority,
             video_layer_name(subscription_summary.preferred_layer),
             video_layer_name(subscription_summary.target_layer),
             subscription_summary.muted ? "true" : "false",
             subscription_summary.policy_source,
             video_layer_name(expected_max_layer),
             mirror_status,
             sfu_json,
             in_sync ? "true" : "false");

    if (out_in_sync) {
        *out_in_sync = in_sync;
    }

    free(subscription_json);
    free(track_json);
    return json;
}

static char *room_diagnostic_json(room_service_app_server_t *server,
                                  turbo_room_service_t *service,
                                  const char *room_id) {
    turbo_room_summary_t room_summary;
    char *room_json = NULL;
    char *policy_json = NULL;
    char *last_sync_json = NULL;
    char *participants_json = NULL;
    char *subscriptions_json = NULL;
    char *result = NULL;
    size_t participants_len = 0;
    size_t participants_cap = 0;
    size_t subscriptions_len = 0;
    size_t subscriptions_cap = 0;
    int participant_mismatch_count = 0;
    int subscription_mismatch_count = 0;
    int i;

    if (!server || !service || !room_id ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0) {
        return NULL;
    }

    room_json = room_summary_json(service, room_id);
    if (!room_json) {
        return NULL;
    }
    policy_json = conference_policy_json(server, room_id);
    if (!policy_json) {
        goto cleanup;
    }
    last_sync_json = room_sync_diagnostic_json(server, room_id);
    if (!last_sync_json) {
        goto cleanup;
    }

    if (room_summary.status == TURBO_ROOM_STATUS_CLOSED) {
        size_t len = strlen(room_json) + strlen(policy_json) + strlen(last_sync_json) +
                     strlen(room_id) + 448;
        result = (char *)malloc(len);
        if (!result) {
            goto cleanup;
        }

        snprintf(result, len,
                 "{"
                 "\"room_id\":\"%s\","
                 "\"room\":%s,"
                 "\"conference_policy\":%s,"
                 "\"runtime_sync_expected\":false,"
                 "\"last_sfu_sync\":%s,"
                 "\"participant_bandwidth_diagnostics\":[],"
                 "\"subscription_diagnostics\":[],"
                 "\"participant_mismatch_count\":0,"
                 "\"subscription_mismatch_count\":0,"
                 "\"in_sync\":true"
                 "}",
                 room_id, room_json, policy_json, last_sync_json);
        goto cleanup;
    }

    if (append_json_fragment(&participants_json, &participants_len, &participants_cap, "[") != 0 ||
        append_json_fragment(&subscriptions_json, &subscriptions_len, &subscriptions_cap, "[") != 0) {
        goto cleanup;
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        char *participant_json;
        int participant_in_sync = 0;

        if (turbo_room_service_get_participant_summary_at(service, room_id, i,
                                                          &participant_summary) != 0) {
            goto cleanup;
        }

        participant_json = participant_bandwidth_diagnostic_json(
            server, service, room_id, participant_summary.participant_id,
            &participant_in_sync);
        if (!participant_json) {
            goto cleanup;
        }

        if (i > 0 &&
            append_json_fragment(&participants_json, &participants_len, &participants_cap, ",") != 0) {
            free(participant_json);
            goto cleanup;
        }
        if (append_json_fragment(&participants_json, &participants_len, &participants_cap,
                                 participant_json) != 0) {
            free(participant_json);
            goto cleanup;
        }
        if (!participant_in_sync) {
            participant_mismatch_count++;
        }
        free(participant_json);
    }

    if (append_json_fragment(&participants_json, &participants_len, &participants_cap, "]") != 0) {
        goto cleanup;
    }

    for (i = 0; i < room_summary.subscription_count; ++i) {
        turbo_room_subscription_summary_t subscription_summary;
        char *subscription_json;
        int subscription_in_sync = 0;

        if (turbo_room_service_get_subscription_summary_at(service, room_id, i,
                                                           &subscription_summary) != 0) {
            goto cleanup;
        }

        subscription_json = subscription_diagnostic_json(
            server, service, room_id, subscription_summary.subscriber_participant_id,
            subscription_summary.track_id, &subscription_in_sync);
        if (!subscription_json) {
            goto cleanup;
        }

        if (i > 0 && append_json_fragment(&subscriptions_json, &subscriptions_len,
                                          &subscriptions_cap, ",") != 0) {
            free(subscription_json);
            goto cleanup;
        }
        if (append_json_fragment(&subscriptions_json, &subscriptions_len,
                                 &subscriptions_cap, subscription_json) != 0) {
            free(subscription_json);
            goto cleanup;
        }
        if (!subscription_in_sync) {
            subscription_mismatch_count++;
        }
        free(subscription_json);
    }

    if (append_json_fragment(&subscriptions_json, &subscriptions_len, &subscriptions_cap, "]") != 0) {
        goto cleanup;
    }

    {
        size_t len = strlen(room_json) + strlen(policy_json) + strlen(last_sync_json) +
                     strlen(participants_json) + strlen(subscriptions_json) +
                     strlen(room_id) + 320;
        result = (char *)malloc(len);
        if (!result) {
            goto cleanup;
        }

        snprintf(result, len,
                 "{"
                 "\"room_id\":\"%s\","
                 "\"room\":%s,"
                 "\"conference_policy\":%s,"
                 "\"runtime_sync_expected\":true,"
                 "\"last_sfu_sync\":%s,"
                 "\"participant_bandwidth_diagnostics\":%s,"
                 "\"subscription_diagnostics\":%s,"
                 "\"participant_mismatch_count\":%d,"
                 "\"subscription_mismatch_count\":%d,"
                 "\"in_sync\":%s"
                 "}",
                 room_id,
                 room_json,
                 policy_json,
                 last_sync_json,
                 participants_json,
                 subscriptions_json,
                 participant_mismatch_count,
                 subscription_mismatch_count,
                 (participant_mismatch_count == 0 && subscription_mismatch_count == 0)
                     ? "true"
                     : "false");
    }

cleanup:
    free(room_json);
    free(policy_json);
    free(last_sync_json);
    free(participants_json);
    free(subscriptions_json);
    return result;
}

static char *room_state_json(room_service_app_server_t *server,
                             turbo_room_service_t *service,
                             const char *room_id) {
    turbo_room_summary_t room_summary;
    char *room_json = NULL;
    char *policy_json = NULL;
    char *participants_json = NULL;
    char *tracks_json = NULL;
    char *subscriptions_json = NULL;
    char *result = NULL;
    size_t participants_len = 0;
    size_t participants_cap = 0;
    size_t tracks_len = 0;
    size_t tracks_cap = 0;
    size_t subscriptions_len = 0;
    size_t subscriptions_cap = 0;
    int i;

    if (!server || !service || !room_id ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0) {
        return NULL;
    }

    room_json = room_summary_json(service, room_id);
    policy_json = conference_policy_json(server, room_id);
    if (!room_json || !policy_json) {
        goto cleanup;
    }

    if (append_json_fragment(&participants_json, &participants_len, &participants_cap, "[") != 0 ||
        append_json_fragment(&tracks_json, &tracks_len, &tracks_cap, "[") != 0 ||
        append_json_fragment(&subscriptions_json, &subscriptions_len, &subscriptions_cap, "[") != 0) {
        goto cleanup;
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        char *participant_json;

        if (turbo_room_service_get_participant_summary_at(service, room_id, i,
                                                          &participant_summary) != 0) {
            goto cleanup;
        }
        participant_json = participant_summary_json(service, room_id,
                                                    participant_summary.participant_id, NULL);
        if (!participant_json) {
            goto cleanup;
        }
        if (i > 0 &&
            append_json_fragment(&participants_json, &participants_len, &participants_cap, ",") != 0) {
            free(participant_json);
            goto cleanup;
        }
        if (append_json_fragment(&participants_json, &participants_len, &participants_cap,
                                 participant_json) != 0) {
            free(participant_json);
            goto cleanup;
        }
        free(participant_json);
    }

    for (i = 0; i < room_summary.published_track_count; ++i) {
        turbo_room_track_summary_t track_summary;
        char *track_json;

        if (turbo_room_service_get_track_summary_at(service, room_id, i, &track_summary) != 0) {
            goto cleanup;
        }
        track_json = track_summary_json(service, room_id, track_summary.track_id);
        if (!track_json) {
            goto cleanup;
        }
        if (i > 0 && append_json_fragment(&tracks_json, &tracks_len, &tracks_cap, ",") != 0) {
            free(track_json);
            goto cleanup;
        }
        if (append_json_fragment(&tracks_json, &tracks_len, &tracks_cap, track_json) != 0) {
            free(track_json);
            goto cleanup;
        }
        free(track_json);
    }

    for (i = 0; i < room_summary.subscription_count; ++i) {
        turbo_room_subscription_summary_t subscription_summary;
        char *subscription_json;

        if (turbo_room_service_get_subscription_summary_at(service, room_id, i,
                                                           &subscription_summary) != 0) {
            goto cleanup;
        }
        subscription_json = subscription_summary_json(
            service, room_id, subscription_summary.subscriber_participant_id,
            subscription_summary.track_id);
        if (!subscription_json) {
            goto cleanup;
        }
        if (i > 0 &&
            append_json_fragment(&subscriptions_json, &subscriptions_len,
                                 &subscriptions_cap, ",") != 0) {
            free(subscription_json);
            goto cleanup;
        }
        if (append_json_fragment(&subscriptions_json, &subscriptions_len,
                                 &subscriptions_cap, subscription_json) != 0) {
            free(subscription_json);
            goto cleanup;
        }
        free(subscription_json);
    }

    if (append_json_fragment(&participants_json, &participants_len, &participants_cap, "]") != 0 ||
        append_json_fragment(&tracks_json, &tracks_len, &tracks_cap, "]") != 0 ||
        append_json_fragment(&subscriptions_json, &subscriptions_len,
                             &subscriptions_cap, "]") != 0) {
        goto cleanup;
    }

    {
        size_t len = strlen(room_json) + strlen(policy_json) + strlen(participants_json) +
                     strlen(tracks_json) + strlen(subscriptions_json) + 128;
        result = (char *)malloc(len);
        if (!result) {
            goto cleanup;
        }

        snprintf(result, len,
                 "{"
                 "\"room\":%s,"
                 "\"conference_policy\":%s,"
                 "\"participants\":%s,"
                 "\"published_tracks\":%s,"
                 "\"subscriptions\":%s"
                 "}",
                 room_json,
                 policy_json,
                 participants_json,
                 tracks_json,
                 subscriptions_json);
    }

cleanup:
    free(room_json);
    free(policy_json);
    free(participants_json);
    free(tracks_json);
    free(subscriptions_json);
    return result;
}

static void send_error_json(Res *res, int status, const char *code, const char *message) {
    char json[512];
    snprintf(json, sizeof(json),
             "{\"ok\":false,\"code\":\"%s\",\"message\":\"%s\"}",
             code ? code : "INTERNAL_ERROR",
             message ? message : "internal error");
    send_json(res, status, json);
}


static void send_room_ok_json(Res *res, turbo_room_service_t *service, const char *room_id) {
    char *room_json = room_summary_json(service, room_id);
    char *payload;
    size_t len;

    if (!room_json) {
        send_json(res, 200, "{\"ok\":true}");
        return;
    }

    len = strlen(room_json) + 32;
    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        send_json(res, 200, "{\"ok\":true}");
        return;
    }

    snprintf(payload, len, "{\"ok\":true,\"room\":%s}", room_json);
    send_json(res, 200, payload);
    free(payload);
    free(room_json);
}

static void send_room_warning_json(Res *res, turbo_room_service_t *service,
                                   const char *room_id, const char *warning_code,
                                   const char *warning_message) {
    char *room_json = room_summary_json(service, room_id);
    char *payload;
    size_t len;

    if (!warning_code || !warning_message) {
        send_room_ok_json(res, service, room_id);
        return;
    }

    if (!room_json) {
        send_error_json(res, 500, "INTERNAL_ERROR", "room summary unavailable");
        return;
    }

    len = strlen(room_json) + strlen(warning_code) + strlen(warning_message) + 80;
    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        send_room_ok_json(res, service, room_id);
        return;
    }

    snprintf(payload, len,
             "{"
             "\"ok\":true,"
             "\"room\":%s,"
             "\"warning_code\":\"%s\","
             "\"warning\":\"%s\""
             "}",
             room_json, warning_code, warning_message);
    send_json(res, 200, payload);
    free(payload);
    free(room_json);
}

static int sync_derived_receiver_bandwidth_if_needed(
    turbo_room_service_t *service, const char *room_id, const char *participant_id,
    const char **warning_code, const char **warning_message) {
    turbo_room_summary_t room_summary;
    int effective_bandwidth_bps = 0;
    int is_explicit_bandwidth = 0;

    if (!service || !room_id || !participant_id) {
        return -1;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        room_summary.assigned_sfu_node[0] == '\0') {
        return 0;
    }

    if (turbo_room_service_get_effective_receiver_bandwidth(service, room_id, participant_id,
                                                            &effective_bandwidth_bps,
                                                            &is_explicit_bandwidth) != 0 ||
        is_explicit_bandwidth) {
        return 0;
    }

    if (room_service_app_server_sync_set_receiver_bandwidth(g_room_service_server, room_id,
                                                            participant_id,
                                                            effective_bandwidth_bps) != 0) {
        if (warning_code) {
            *warning_code = "SFU_SYNC_FAILED";
        }
        if (warning_message) {
            *warning_message =
                "subscription state committed locally; derived receiver bandwidth was not forwarded to sfu node";
        }
        return -1;
    }

    return 0;
}

static int sync_track_subscription_if_needed(
    turbo_room_service_t *service, const char *room_id, const char *participant_id,
    const char *track_id, const char **warning_code, const char **warning_message) {
    turbo_room_summary_t room_summary;
    turbo_room_track_summary_t track_summary;
    turbo_room_subscription_summary_t subscription_summary;

    if (!service || !room_id || !participant_id || !track_id) {
        return -1;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        room_summary.assigned_sfu_node[0] == '\0') {
        return 0;
    }

    if (turbo_room_service_get_track_summary(service, room_id, track_id, &track_summary) != 0 ||
        track_summary.main_ssrc == 0) {
        if (warning_code) {
            *warning_code = "SFU_SYNC_SKIPPED";
        }
        if (warning_message) {
            *warning_message =
                "subscription state committed locally; track lacks SSRC metadata for sfu sync";
        }
        return -1;
    }

    if (turbo_room_service_get_subscription_summary(service, room_id, participant_id, track_id,
                                                    &subscription_summary) == 0) {
        if (track_summary.muted) {
            subscription_summary.muted = 1;
        }
        if (room_service_app_server_sync_apply_track_subscription(
                g_room_service_server, room_id, &subscription_summary) != 0) {
            if (warning_code) {
                *warning_code = "SFU_SYNC_FAILED";
            }
            if (warning_message) {
                *warning_message =
                    "subscription state committed locally; set_track_subscription was not forwarded to sfu node";
            }
            return -1;
        }
        return 0;
    }

    {
        turbo_room_subscription_summary_t disabled_summary;
        memset(&disabled_summary, 0, sizeof(disabled_summary));
        strncpy(disabled_summary.subscriber_participant_id, participant_id,
                sizeof(disabled_summary.subscriber_participant_id) - 1);
        strncpy(disabled_summary.track_id, track_id, sizeof(disabled_summary.track_id) - 1);
        disabled_summary.enabled = 0;
        disabled_summary.muted = 1;
        if (room_service_app_server_sync_apply_track_subscription(
                g_room_service_server, room_id, &disabled_summary) != 0) {
            if (warning_code) {
                *warning_code = "SFU_SYNC_FAILED";
            }
            if (warning_message) {
                *warning_message =
                    "subscription state committed locally; track unsubscribe was not forwarded to sfu node";
            }
            return -1;
        }
    }

    return 0;
}

static void send_entity_ok_json(Res *res, const char *field_name, char *entity_json) {
    char *payload;
    size_t len;

    if (!field_name || !entity_json) {
        send_json(res, 200, "{\"ok\":true}");
        return;
    }

    len = strlen(field_name) + strlen(entity_json) + 32;
    payload = (char *)malloc(len);
    if (!payload) {
        free(entity_json);
        send_json(res, 200, "{\"ok\":true}");
        return;
    }

    snprintf(payload, len, "{\"ok\":true,\"%s\":%s}", field_name, entity_json);
    send_json(res, 200, payload);
    free(payload);
    free(entity_json);
}

static char *sfu_replay_stats_json(const room_service_sfu_replay_stats_t *stats) {
    char *json;

    if (!stats) {
        return NULL;
    }

    json = (char *)malloc(256);
    if (!json) {
        return NULL;
    }

    snprintf(json, 256,
             "{"
             "\"participants_replayed\":%d,"
             "\"receiver_bandwidths_replayed\":%d,"
             "\"tracks_replayed\":%d,"
             "\"subscriptions_replayed\":%d,"
             "\"recordings_replayed\":%d,"
             "\"skipped_items\":%d"
             "}",
             stats->participants_replayed,
             stats->receiver_bandwidths_replayed,
             stats->tracks_replayed,
             stats->subscriptions_replayed,
             stats->recordings_replayed,
             stats->skipped_items);
    return json;
}

static char *room_sync_diagnostic_json(room_service_app_server_t *server,
                                       const char *room_id) {
    room_service_room_sync_diagnostic_t diagnostic;
    char *stats_json;
    char *json;
    size_t len;

    if (!server || !room_id) {
        return NULL;
    }

    if (room_service_app_server_get_room_sync_diagnostic(server, room_id, &diagnostic) != 0 ||
        !diagnostic.available) {
        json = (char *)malloc(5);
        if (!json) {
            return NULL;
        }
        memcpy(json, "null", 5);
        return json;
    }

    stats_json = sfu_replay_stats_json(&diagnostic.replay_stats);
    if (!stats_json) {
        return NULL;
    }

    len = strlen(diagnostic.room_id) + strlen(diagnostic.operation) + strlen(stats_json) + 192;
    if (diagnostic.had_warning) {
        len += strlen(diagnostic.warning_code) + strlen(diagnostic.warning_message) + 8;
    }

    json = (char *)malloc(len);
    if (!json) {
        free(stats_json);
        return NULL;
    }

    if (diagnostic.had_warning) {
        snprintf(json, len,
                 "{"
                 "\"room_id\":\"%s\","
                 "\"operation\":\"%s\","
                 "\"sequence\":%lld,"
                 "\"had_warning\":true,"
                 "\"warning_code\":\"%s\","
                 "\"warning_message\":\"%s\","
                 "\"sfu_replay_stats\":%s"
                 "}",
                 diagnostic.room_id,
                 diagnostic.operation,
                 (long long)diagnostic.sequence,
                 diagnostic.warning_code,
                 diagnostic.warning_message,
                 stats_json);
    } else {
        snprintf(json, len,
                 "{"
                 "\"room_id\":\"%s\","
                 "\"operation\":\"%s\","
                 "\"sequence\":%lld,"
                 "\"had_warning\":false,"
                 "\"warning_code\":null,"
                 "\"warning_message\":null,"
                 "\"sfu_replay_stats\":%s"
                 "}",
                 diagnostic.room_id,
                 diagnostic.operation,
                 (long long)diagnostic.sequence,
                 stats_json);
    }

    free(stats_json);
    return json;
}

static char *room_sync_view_json(room_service_app_server_t *server,
                                 turbo_room_service_t *service,
                                 const char *room_id) {
    char *room_json;
    char *last_sync_json;
    char *json;
    int has_last_sync;
    size_t len;

    if (!server || !service || !room_id) {
        return NULL;
    }

    room_json = room_summary_json(service, room_id);
    if (!room_json) {
        return NULL;
    }

    last_sync_json = room_sync_diagnostic_json(server, room_id);
    if (!last_sync_json) {
        free(room_json);
        return NULL;
    }

    has_last_sync = strcmp(last_sync_json, "null") != 0;
    len = strlen(room_id) + strlen(room_json) + strlen(last_sync_json) + 96;
    json = (char *)malloc(len);
    if (!json) {
        free(room_json);
        free(last_sync_json);
        return NULL;
    }

    snprintf(json, len,
             "{"
             "\"room_id\":\"%s\","
             "\"room\":%s,"
             "\"has_last_sfu_sync\":%s,"
             "\"last_sfu_sync\":%s"
             "}",
             room_id, room_json, has_last_sync ? "true" : "false", last_sync_json);

    free(room_json);
    free(last_sync_json);
    return json;
}

static void send_room_sync_result_json(Res *res, turbo_room_service_t *service,
                                       const char *room_id, const char *result_field_name,
                                       const room_service_sfu_replay_stats_t *stats,
                                       const char *warning_code,
                                       const char *warning_message) {
    char *room_json;
    char *stats_json;
    char *payload;
    size_t len;

    if (!res || !service || !room_id || !result_field_name || !stats) {
        send_error_json(res, 500, "INTERNAL_ERROR", "room sync result unavailable");
        return;
    }

    room_json = room_summary_json(service, room_id);
    stats_json = sfu_replay_stats_json(stats);
    if (!room_json || !stats_json) {
        free(room_json);
        free(stats_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "room sync result unavailable");
        return;
    }

    len = strlen(room_json) + strlen(result_field_name) + strlen(stats_json) + 64;
    if (warning_code && warning_message) {
        len += strlen(warning_code) + strlen(warning_message) + 48;
    }

    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        free(stats_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "room sync result unavailable");
        return;
    }

    if (warning_code && warning_message) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"%s\":%s,"
                 "\"warning_code\":\"%s\","
                 "\"warning\":\"%s\""
                 "}",
                 room_json, result_field_name, stats_json, warning_code, warning_message);
    } else {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"%s\":%s"
                 "}",
                 room_json, result_field_name, stats_json);
    }

    send_json(res, 200, payload);
    free(payload);
    free(room_json);
    free(stats_json);
}

static char *conference_policy_apply_result_json(
    const room_service_conference_policy_apply_result_t *result) {
    char *json;

    if (!result) {
        return NULL;
    }

    json = (char *)malloc(256);
    if (!json) {
        return NULL;
    }

    snprintf(json, 256,
             "{"
             "\"subscriptions_applied\":%d,"
             "\"subscriptions_removed\":%d,"
             "\"receiver_bandwidths_reconciled\":%d"
             "}",
             result->subscriptions_applied,
             result->subscriptions_removed,
             result->receiver_bandwidths_reconciled);
    return json;
}

static void send_conference_policy_result_json(
    Res *res, room_service_app_server_t *server, turbo_room_service_t *service,
    const char *room_id,
    const room_service_conference_policy_apply_result_t *apply_result) {
    char *room_json;
    char *policy_json;
    char *apply_json = NULL;
    char *payload;
    size_t len;
    const char *warning_code = NULL;
    const char *warning_message = NULL;

    if (!res || !server || !service || !room_id) {
        send_error_json(res, 500, "INTERNAL_ERROR", "conference policy unavailable");
        return;
    }

    room_json = room_summary_json(service, room_id);
    policy_json = conference_policy_json(server, room_id);
    if (apply_result) {
        apply_json = conference_policy_apply_result_json(apply_result);
        if (apply_result->had_warning) {
            warning_code = apply_result->warning_code;
            warning_message = apply_result->warning_message;
        }
    }

    if (!room_json || !policy_json || (apply_result && !apply_json)) {
        free(room_json);
        free(policy_json);
        free(apply_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "conference policy unavailable");
        return;
    }

    len = strlen(room_json) + strlen(policy_json) + 64;
    if (apply_json) {
        len += strlen(apply_json) + 32;
    }
    if (warning_code && warning_message) {
        len += strlen(warning_code) + strlen(warning_message) + 48;
    }

    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        free(policy_json);
        free(apply_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "conference policy unavailable");
        return;
    }

    if (apply_json && warning_code && warning_message) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"conference_policy\":%s,"
                 "\"policy_apply_result\":%s,"
                 "\"warning_code\":\"%s\","
                 "\"warning\":\"%s\""
                 "}",
                 room_json, policy_json, apply_json, warning_code, warning_message);
    } else if (apply_json) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"conference_policy\":%s,"
                 "\"policy_apply_result\":%s"
                 "}",
                 room_json, policy_json, apply_json);
    } else {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"conference_policy\":%s"
                 "}",
                 room_json, policy_json);
    }

    send_json(res, 200, payload);
    free(payload);
    free(apply_json);
    free(policy_json);
    free(room_json);
}

static void send_call_center_policy_result_json(
    Res *res, turbo_room_service_t *service, const char *room_id,
    const char *supervisor_mode,
    const room_service_conference_policy_apply_result_t *apply_result) {
    char *room_json;
    char *apply_json = NULL;
    char *payload;
    size_t len;
    const char *warning_code = NULL;
    const char *warning_message = NULL;

    if (!res || !service || !room_id || !supervisor_mode) {
        send_error_json(res, 500, "INTERNAL_ERROR", "call-center policy unavailable");
        return;
    }

    room_json = room_summary_json(service, room_id);
    if (apply_result) {
        apply_json = conference_policy_apply_result_json(apply_result);
        if (apply_result->had_warning) {
            warning_code = apply_result->warning_code;
            warning_message = apply_result->warning_message;
        }
    }

    if (!room_json || (apply_result && !apply_json)) {
        free(room_json);
        free(apply_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "call-center policy unavailable");
        return;
    }

    len = strlen(room_json) + strlen(supervisor_mode) + 96;
    if (apply_json) {
        len += strlen(apply_json) + 32;
    }
    if (warning_code && warning_message) {
        len += strlen(warning_code) + strlen(warning_message) + 48;
    }

    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        free(apply_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "call-center policy unavailable");
        return;
    }

    if (apply_json && warning_code && warning_message) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"call_center_policy\":{\"supervisor_mode\":\"%s\"},"
                 "\"policy_apply_result\":%s,"
                 "\"warning_code\":\"%s\","
                 "\"warning\":\"%s\""
                 "}",
                 room_json, supervisor_mode, apply_json, warning_code, warning_message);
    } else if (apply_json) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"call_center_policy\":{\"supervisor_mode\":\"%s\"},"
                 "\"policy_apply_result\":%s"
                 "}",
                 room_json, supervisor_mode, apply_json);
    } else {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"call_center_policy\":{\"supervisor_mode\":\"%s\"}"
                 "}",
                 room_json, supervisor_mode);
    }

    send_json(res, 200, payload);
    free(payload);
    free(apply_json);
    free(room_json);
}

static json_value_t *parse_request_object(Req *req, Res *res) {
    json_value_t *root = NULL;

    if (!req->body || req->body_len == 0) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing request body");
        return NULL;
    }

    if (((root = json_parse((const char *)((const uint8_t *)req->body), req->body_len)) ? 0 : -1) != 0 ||
        !root || json_type(root) != JSON_OBJECT) {
        send_error_json(res, 400, "INVALID_JSON", "request body must be a JSON object");
        json_free(root);
        root = NULL;
        return NULL;
    }

    return root;
}

static const json_value_t *object_field_or_self(const json_value_t *root,
                                                const char *field_name) {
    json_value_t *field;

    if (!root || !field_name) {
        return root;
    }

    field = json_object_get(root, field_name);
    if (field && json_type(field) == JSON_OBJECT) {
        return field;
    }

    return root;
}

static int ensure_room_exists(turbo_room_service_t *service, const char *room_id,
                              turbo_room_type_t room_type, const char *created_by) {
    turbo_room_summary_t summary;
    turbo_room_config_t config;

    if (!service || !room_id || room_type == 0) {
        return -1;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &summary) == 0) {
        return 0;
    }

    memset(&config, 0, sizeof(config));
    config.room_id = room_id;
    config.room_type = room_type;
    config.created_by = created_by;
    return turbo_room_service_create_room(service, &config);
}

static int ensure_participant_joined(turbo_room_service_t *service, const char *room_id,
                                     const json_value_t *participant_obj,
                                     uint32_t call_generation,
                                     const char **out_participant_id,
                                     const char **warning_code,
                                     const char **warning_message) {
    turbo_room_participant_summary_t summary;
    turbo_room_participant_config_t config;
    room_service_conference_policy_apply_result_t apply_result;

    if (out_participant_id) {
        *out_participant_id = NULL;
    }
    if (!service || !room_id || !participant_obj) {
        return -1;
    }

    memset(&config, 0, sizeof(config));
    config.participant_id = json_string_field(participant_obj, "participant_id");
    config.call_generation = call_generation;
    config.user_id = json_string_field(participant_obj, "user_id");
    config.display_name = json_string_field(participant_obj, "display_name");
    config.role = parse_role(json_string_field(participant_obj, "role"));
    if (!config.participant_id || config.role == 0) {
        return -1;
    }
    if (out_participant_id) {
        *out_participant_id = config.participant_id;
    }

    if (turbo_room_service_get_participant_summary(service, room_id,
                                                   config.participant_id,
                                                   &summary) == 0) {
        return call_generation && summary.call_generation != call_generation ? -1 : 0;
    }

    if (turbo_room_service_add_participant(service, room_id, &config) != 0) {
        return -1;
    }

    /* A CCXML call opens its SFU transport through WHIP/WHEP. */
    if (!call_generation) {
        if (room_service_app_server_sync_add_session(g_room_service_server, room_id,
                                                     config.participant_id) != 0) {
            if (warning_code && !*warning_code) {
                *warning_code = "SFU_SYNC_FAILED";
            }
            if (warning_message && !*warning_message) {
                *warning_message =
                    "participant state committed locally; add_session was not forwarded to sfu node";
            }
        } else {
            sync_derived_receiver_bandwidth_if_needed(service, room_id, config.participant_id,
                                                       warning_code, warning_message);
        }
    }

    memset(&apply_result, 0, sizeof(apply_result));
    if (reconcile_call_center_policy_for_room(g_room_service_server, service, room_id,
                                              &apply_result) != 0) {
        if (warning_code && !*warning_code) {
            *warning_code = "POLICY_RECONCILE_FAILED";
        }
        if (warning_message && !*warning_message) {
            *warning_message =
                "participant state committed locally; call-center subscriptions were not reconciled";
        }
    } else if (apply_result.had_warning) {
        if (warning_code && !*warning_code) {
            *warning_code = apply_result.warning_code;
        }
        if (warning_message && !*warning_message) {
            *warning_message = apply_result.warning_message;
        }
    }

    if (is_call_center_observer_role(config.role)) {
        record_call_center_event_if_room(g_room_service_server, service, room_id,
                                         "observer_joined", config.participant_id, "",
                                         participant_role_name(config.role), "join");
    }

    return 0;
}

static int publish_track_from_request(turbo_room_service_t *service, const char *room_id,
                                      const json_value_t *track_obj,
                                      const char **out_track_id,
                                      const char **warning_code,
                                      const char **warning_message) {
    turbo_room_track_config_t config;
    turbo_room_summary_t room_summary;
    turbo_room_track_summary_t track_summary;
    room_service_conference_policy_apply_result_t apply_result;
    uint32_t layer_ssrcs[3] = {0};

    if (out_track_id) {
        *out_track_id = NULL;
    }
    if (!service || !room_id || !track_obj) {
        return -1;
    }

    memset(&config, 0, sizeof(config));
    config.track_id = json_string_field(track_obj, "track_id");
    config.owner_participant_id = json_string_field(track_obj, "owner_participant_id");
    if (!config.owner_participant_id) {
        config.owner_participant_id = json_string_field(track_obj, "participant_id");
    }
    config.kind = parse_track_kind(json_string_field(track_obj, "kind"));
    config.source = parse_track_source(json_string_field(track_obj, "source"));
    config.codec_name = json_string_field(track_obj, "codec_name");
    config.simulcast_enabled = json_bool_field(track_obj, "simulcast_enabled", 0);
    (void)json_uint32_field(track_obj, "main_ssrc", &config.main_ssrc);
    if (json_uint32_array_field(track_obj, "layer_ssrcs", layer_ssrcs, 3,
                                &config.layer_count) != 0) {
        return -1;
    }
    config.layer_ssrcs = layer_ssrcs;
    if (!config.track_id || !config.owner_participant_id || config.kind == 0 ||
        config.source == 0 || !config.codec_name) {
        return -1;
    }
    if (out_track_id) {
        *out_track_id = config.track_id;
    }

    if (turbo_room_service_get_track_summary(service, room_id, config.track_id,
                                             &track_summary) != 0 &&
        turbo_room_service_publish_track(service, room_id, &config) != 0) {
        return -1;
    }

    if (turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
        room_summary.assigned_sfu_node[0] != '\0') {
        if (turbo_room_service_get_track_summary(service, room_id, config.track_id,
                                                 &track_summary) != 0 ||
            track_summary.main_ssrc == 0) {
            if (warning_code && !*warning_code) {
                *warning_code = "SFU_SYNC_SKIPPED";
            }
            if (warning_message && !*warning_message) {
                *warning_message =
                    "track state committed locally; publish_track lacks SSRC metadata for sfu sync";
            }
        } else if (room_service_app_server_sync_register_track(g_room_service_server, room_id,
                                                               &track_summary) != 0) {
            if (warning_code && !*warning_code) {
                *warning_code = "SFU_SYNC_FAILED";
            }
            if (warning_message && !*warning_message) {
                *warning_message =
                    "track state committed locally; register_published_track was not forwarded to sfu node";
            }
        }
    }

    memset(&apply_result, 0, sizeof(apply_result));
    if (reconcile_call_center_policy_for_room(g_room_service_server, service, room_id,
                                              &apply_result) != 0) {
        if (warning_code && !*warning_code) {
            *warning_code = "POLICY_RECONCILE_FAILED";
        }
        if (warning_message && !*warning_message) {
            *warning_message =
                "track state committed locally; call-center subscriptions were not reconciled";
        }
    } else if (apply_result.had_warning) {
        if (warning_code && !*warning_code) {
            *warning_code = apply_result.warning_code;
        }
        if (warning_message && !*warning_message) {
            *warning_message = apply_result.warning_message;
        }
    }

    return 0;
}

static int subscribe_track_from_request(turbo_room_service_t *service, const char *room_id,
                                        const json_value_t *subscription_obj,
                                        const char **out_subscriber_id,
                                        const char **out_track_id,
                                        const char **warning_code,
                                        const char **warning_message) {
    turbo_room_subscription_config_t config;

    if (out_subscriber_id) {
        *out_subscriber_id = NULL;
    }
    if (out_track_id) {
        *out_track_id = NULL;
    }
    if (!service || !room_id || !subscription_obj) {
        return -1;
    }

    memset(&config, 0, sizeof(config));
    config.subscriber_participant_id =
        json_string_field(subscription_obj, "subscriber_participant_id");
    if (!config.subscriber_participant_id) {
        config.subscriber_participant_id =
            json_string_field(subscription_obj, "participant_id");
    }
    config.track_id = json_string_field(subscription_obj, "track_id");
    config.enabled = json_bool_field(subscription_obj, "enabled", 1);
    config.priority = json_get_int(subscription_obj, "priority", 0);
    config.preferred_layer =
        parse_video_layer(json_string_field(subscription_obj, "preferred_layer"));
    config.target_layer =
        parse_video_layer(json_string_field(subscription_obj, "target_layer"));
    config.muted = json_bool_field(subscription_obj, "muted", 0);
    config.policy_source = json_string_field(subscription_obj, "policy_source");
    if (!config.subscriber_participant_id || !config.track_id) {
        return -1;
    }
    if (out_subscriber_id) {
        *out_subscriber_id = config.subscriber_participant_id;
    }
    if (out_track_id) {
        *out_track_id = config.track_id;
    }

    if (turbo_room_service_set_subscription(service, room_id, &config) != 0) {
        return -1;
    }

    sync_track_subscription_if_needed(service, room_id, config.subscriber_participant_id,
                                      config.track_id, warning_code, warning_message);
    sync_derived_receiver_bandwidth_if_needed(service, room_id,
                                              config.subscriber_participant_id,
                                              warning_code, warning_message);
    return 0;
}

static void send_facade_entity_json(Res *res, const char *field_name, char *entity_json,
                                    turbo_room_service_t *service, const char *room_id,
                                    const char *warning_code,
                                    const char *warning_message) {
    char *room_json = NULL;
    char *payload;
    size_t len;

    if (!field_name || !entity_json || !service || !room_id) {
        free(entity_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "facade result unavailable");
        return;
    }

    room_json = room_summary_json(service, room_id);
    if (!room_json) {
        free(entity_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "room summary unavailable");
        return;
    }

    len = strlen(room_json) + strlen(field_name) + strlen(entity_json) + 48;
    if (warning_code && warning_message) {
        len += strlen(warning_code) + strlen(warning_message) + 48;
    }

    payload = (char *)malloc(len);
    if (!payload) {
        free(room_json);
        free(entity_json);
        send_error_json(res, 500, "INTERNAL_ERROR", "facade result unavailable");
        return;
    }

    if (warning_code && warning_message) {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"%s\":%s,"
                 "\"warning_code\":\"%s\","
                 "\"warning\":\"%s\""
                 "}",
                 room_json, field_name, entity_json, warning_code, warning_message);
    } else {
        snprintf(payload, len,
                 "{"
                 "\"ok\":true,"
                 "\"room\":%s,"
                 "\"%s\":%s"
                 "}",
                 room_json, field_name, entity_json);
    }

    send_json(res, 200, payload);
    free(payload);
    free(room_json);
    free(entity_json);
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
static void send_call_close_pending(Res *res) {
    set_header(res, "Retry-After", "1");
    send_error_json(res, 503, "CALL_MEDIA_CLOSE_PENDING", "Waiting for call cleanup to complete");
}

/* The participant leaves before the final journal flush. Its closing
   generation pins the slot until the single writer commits or fails. */
static bool finish_detached_call(Res *res, ccxml_admission_call_t *call, bool remove) {
    begin_ccxml_call_end(call, NULL, monotonic_ms());
    int rc = revoke_ccxml_call_media(res->api, call);
    if (!rc) rc = end_ccxml_call(res->api, call);
    if (rc > 0) {
        if (remove) send_call_close_pending(res);
        else send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
        return false;
    }
    if (rc < 0) {
        send_error_json(res, 503, "CCXML_CALL_FAILED", "Previous CCXML call cleanup failed");
        return false;
    }
    return true;
}

static ccxml_admission_call_t *admit_ccxml_call(Res *res, const char *participant_id,
                                                int *created) {
    room_service_http_api_t *api = res->api;
    ccxml_admission_call_t *call;
    if (!turbo_media_path_id_valid(participant_id, TURBO_PARTICIPANT_ID_MAX)) {
        send_error_json(res, 400, "INVALID_REQUEST", "invalid participant ID");
        return NULL;
    }
    call = find_ccxml_call(api, participant_id);
    const char *room_id = room_service_app_server_get_config(api->server)->ccxml_room_id;
    turbo_room_participant_summary_t participant;
    const int has_participant = turbo_room_service_get_participant_summary(
        room_service_app_server_get_service(api->server), room_id,
        participant_id, &participant) == 0;
    if (call && (!has_participant || participant.call_generation != call->generation)) {
        if (!finish_detached_call(res, call, false)) return NULL;
        call = NULL;
    }
    if (call) {
        expire_unclaimed_prompt(call, monotonic_ms());
        if (call->phase == CCXML_CALL_ENDING || call->phase == CCXML_CALL_ENDED) {
            send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
            return NULL;
        }
        return call;
    }
    if (has_participant) {
        send_error_json(res, 409, "CCXML_PARTICIPANT_IN_USE",
                        "Participant already belongs to another room call");
        return NULL;
    }
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        if (!api->ccxml_calls[i].session.impl) {
            call = &api->ccxml_calls[i];
            break;
        }
    }
    if (!call || api->last_ccxml_generation == UINT32_MAX) {
        send_error_json(res, 503, "CCXML_CALL_CAPACITY", "Call capacity exhausted");
        return NULL;
    }

    *call = (ccxml_admission_call_t){0};
    memcpy(call->participant_id, participant_id, strlen(participant_id) + 1);
    ccxml_status status = initialize_ccxml_call(call, &api->ccxml_admission, api->voice_store);
    if (status != CCXML_OK) {
        send_error_json(res, 503, "CCXML_ADMISSION_FAILED", "Call admission failed");
        return NULL;
    }
    status = dispatch_ccxml_call(call, "connection.alerting");
    if (status != CCXML_OK || call->decision != CCXML_ADMISSION_ACCEPT ||
        ccxml_session_is_terminated(&call->session)) {
        const ccxml_status close_status = destroy_ccxml_call(call);
        if (status != CCXML_OK || close_status != CCXML_OK) {
            send_error_json(res, 503, "CCXML_ADMISSION_FAILED", "Call admission failed");
        } else {
            send_error_json(res, 403, "CCXML_ADMISSION_DENIED", "Call admission denied");
        }
        return NULL;
    }

    call->phase = CCXML_CALL_ACCEPTED;
    if (room_service_app_server_get_config(api->server)->ccxml_prompt_worker_tenant)
        call->prompt.deadline_ms = monotonic_ms() + ROOM_SERVICE_PROMPT_OPEN_MS;
    call->generation = ++api->last_ccxml_generation;
    *created = 1;
    return call;
}
#endif

static void handle_join(Req *req, Res *res) {
    turbo_room_service_t *service;
    json_value_t *root;
    const json_value_t *participant_obj;
    const char *room_id;
    const char *participant_id = NULL;
    const char *warning_code = NULL;
    const char *warning_message = NULL;
    char *participant_json;
    uint32_t call_generation = 0;
    const char *interaction_id = NULL;
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    ccxml_admission_call_t *call = NULL;
    int created_call = 0;
#endif

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }
    service = room_service_app_server_get_service(g_room_service_server);
    root = parse_request_object(req, res);
    if (!service || !root) {
        json_free(root);
        root = NULL;
        return;
    }

    room_id = json_string_field(root, "room_id");
    participant_obj = object_field_or_self(root, "participant");
    participant_id = json_string_field(participant_obj, "participant_id");
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    const bool call_control = request_has_call_scope(req, res->api, room_id, participant_id,
                                                     ROOM_SERVICE_SCOPE_CALL_CONTROL);
    const json_value_t *caller = json_object_get(root, "sip_caller");
    const bool sip = call_control && request_has_call_scope(req, res->api, room_id, participant_id,
                                                            "room.call.sip");
    if ((caller && (!sip || !res->api->customers)) || (sip && !caller)) {
        send_error_json(res, 403, "CALL_IDENTITY_FORBIDDEN", "SIP lookup requires a configured gateway and room");
        json_free(root);
        return;
    }
    const char *number = caller && json_type(caller) == JSON_STRING ? json_string(caller) : NULL;
    if (caller && (!number || (json_string_len(caller) &&
        !turbo_caller_number_valid(number, json_string_len(caller))))) {
        send_error_json(res, 400, "INVALID_REQUEST", "Invalid SIP caller");
        json_free(root);
        return;
    }
    if (call_control) {
        char route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
        if (parse_role(json_string_field(participant_obj, "role")) != TURBO_PARTICIPANT_ROLE_GUEST ||
            json_string_field(participant_obj, "user_id")) {
            send_error_json(res, 403, "CALL_JOIN_FORBIDDEN", "Call control admits a guest participant");
            json_free(root);
            return;
        }
        if (room_service_resolve_call_media_route(res->api->server, room_id, route) != 0) {
            send_error_json(res, 409, "CALL_MEDIA_ROUTE_UNAVAILABLE", "Assign a signed SFU node before admitting this call");
            json_free(root);
            return;
        }
    } else
#endif
    if (require_control_auth(req, res, ROOM_SERVICE_SCOPE_CONTROL_WRITE,
                             room_id, participant_id) != 0) {
        json_free(root);
        root = NULL;
        return;
    }
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    const bool ccxml_room = has_ccxml_admission(res->api, room_id) != 0;
    if (ccxml_room) {
        sync_mutex_lock(&res->api->ccxml_mutex);
        call = admit_ccxml_call(res, participant_id, &created_call);
        if (!call) {
            sync_mutex_unlock(&res->api->ccxml_mutex);
            json_free(root);
            return;
        }
        if (res->api->customers) {
            /* A fresh INVITE must never attach to an unclosed slot. An RTC
               rejoin keeps its original binding, even for control admins. */
            if (!created_call && (sip || !strcmp(call->interaction.channel, "sip"))) {
                send_error_json(res, 409, "CALL_SLOT_BUSY", "The SIP slot is already in use");
                sync_mutex_unlock(&res->api->ccxml_mutex);
                json_free(root);
                return;
            }
        }
        if (created_call && room_customer_begin(res->api->customers, &call->interaction,
                number, call_control ? participant_id : NULL) != 0) {
            (void)destroy_ccxml_call(call);
            send_error_json(res, 503, "CALL_RECORD_UNAVAILABLE", "Cannot initialize the call identity or record");
            sync_mutex_unlock(&res->api->ccxml_mutex);
            json_free(root);
            return;
        }
        interaction_id = call->interaction.id;
        call_generation = call->generation;
    }
#endif
    if (!room_id ||
        ensure_room_exists(service, room_id, parse_room_type(json_string_field(root, "room_type")),
                           json_string_field(root, "created_by")) != 0 ||
        ensure_participant_joined(service, room_id, participant_obj, call_generation, &participant_id,
                                  &warning_code, &warning_message) != 0) {
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
        if (created_call) {
            if (res->api->customers) room_customer_cancel(res->api->customers, &call->interaction);
            (void)destroy_ccxml_call(call);
        }
        if (ccxml_room) {
            sync_mutex_unlock(&res->api->ccxml_mutex);
        }
#endif
        send_error_json(res, 400, "INVALID_REQUEST", "invalid join payload");
        json_free(root);
        root = NULL;
        return;
    }
    /* Snapshot the identity and participant generation under the same lock.
       Only the join reply carries this field, never public diagnostics. */
    participant_json = participant_summary_json(service, room_id, participant_id, interaction_id);
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (ccxml_room) {
        set_header(res, "Cache-Control", "no-store");
        sync_mutex_unlock(&res->api->ccxml_mutex);
    }
#endif
    if (!participant_json) {
        send_error_json(res, 500, "INTERNAL_ERROR", "participant summary unavailable");
        json_free(root);
        root = NULL;
        return;
    }

    send_facade_entity_json(res, "participant", participant_json, service, room_id,
                            warning_code, warning_message);
    json_free(root);
    root = NULL;
}

static void handle_publish(Req *req, Res *res) {
    turbo_room_service_t *service;
    json_value_t *root;
    const json_value_t *track_obj;
    const char *room_id;
    const char *track_id = NULL;
    const char *warning_code = NULL;
    const char *warning_message = NULL;
    char *track_json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }
    service = room_service_app_server_get_service(g_room_service_server);
    root = parse_request_object(req, res);
    if (!service || !root) {
        json_free(root);
        root = NULL;
        return;
    }

    room_id = json_string_field(root, "room_id");
    track_obj = object_field_or_self(root, "track");
    if (require_control_auth(
            req, res, ROOM_SERVICE_SCOPE_CONTROL_WRITE, room_id,
            json_string_field(track_obj, "owner_participant_id")) != 0) {
        json_free(root);
        root = NULL;
        return;
    }
    if (!room_id ||
        publish_track_from_request(service, room_id, track_obj, &track_id,
                                   &warning_code, &warning_message) != 0) {
        send_error_json(res, 400, "INVALID_REQUEST", "invalid publish payload");
        json_free(root);
        root = NULL;
        return;
    }

    track_json = track_summary_json(service, room_id, track_id);
    if (!track_json) {
        send_error_json(res, 500, "INTERNAL_ERROR", "track summary unavailable");
        json_free(root);
        root = NULL;
        return;
    }

    send_facade_entity_json(res, "track", track_json, service, room_id,
                            warning_code, warning_message);
    json_free(root);
    root = NULL;
}

static void handle_subscribe(Req *req, Res *res) {
    turbo_room_service_t *service;
    json_value_t *root;
    const json_value_t *subscription_obj;
    const char *room_id;
    const char *subscriber_participant_id = NULL;
    const char *track_id = NULL;
    const char *warning_code = NULL;
    const char *warning_message = NULL;
    char *subscription_json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }
    service = room_service_app_server_get_service(g_room_service_server);
    root = parse_request_object(req, res);
    if (!service || !root) {
        json_free(root);
        root = NULL;
        return;
    }

    room_id = json_string_field(root, "room_id");
    subscription_obj = object_field_or_self(root, "subscription");
    if (require_control_auth(
            req, res, ROOM_SERVICE_SCOPE_CONTROL_WRITE, room_id,
            json_string_field(subscription_obj,
                              "subscriber_participant_id")) != 0) {
        json_free(root);
        root = NULL;
        return;
    }
    if (!room_id ||
        subscribe_track_from_request(service, room_id, subscription_obj,
                                     &subscriber_participant_id, &track_id,
                                     &warning_code, &warning_message) != 0) {
        send_error_json(res, 400, "INVALID_REQUEST", "invalid subscribe payload");
        json_free(root);
        root = NULL;
        return;
    }

    subscription_json = subscription_summary_json(service, room_id,
                                                  subscriber_participant_id, track_id);
    if (!subscription_json) {
        send_error_json(res, 500, "INTERNAL_ERROR", "subscription summary unavailable");
        json_free(root);
        root = NULL;
        return;
    }

    send_facade_entity_json(res, "subscription", subscription_json, service, room_id,
                            warning_code, warning_message);
    json_free(root);
    root = NULL;
}

static void handle_health(Req *req, Res *res) {
    (void)req;
    send_text(res, 200, "OK");
}

static void handle_metrics(Req *req, Res *res) {
    room_service_app_stats_t stats;
    room_service_ivr_metrics_t ivr;
    const room_service_app_config_t *config;
    enum { ROOM_SERVICE_METRICS_CAPACITY = 16384 };
    char text[ROOM_SERVICE_METRICS_CAPACITY];
    int written;

    (void)req;

    if (!g_room_service_server) {
        send_text(res, 500, "room service not initialized\n");
        return;
    }

    memset(&stats, 0, sizeof(stats));
    if (room_service_app_server_get_stats(g_room_service_server, &stats) != 0) {
        send_text(res, 500, "room service unavailable\n");
        return;
    }
    if (room_service_app_server_get_ivr_metrics(g_room_service_server, &ivr) !=
        0) {
        send_text(res, 500, "room service IVR metrics unavailable\n");
        return;
    }

    config = room_service_app_server_get_config(g_room_service_server);
    written = snprintf(text, sizeof(text),
             "# TYPE turbo_room_service_up gauge\n"
             "turbo_room_service_up %d\n"
             "# TYPE turbo_room_service_control_auth_enabled gauge\n"
             "turbo_room_service_control_auth_enabled %d\n"
             "# TYPE turbo_room_service_sfu_control_configured gauge\n"
             "turbo_room_service_sfu_control_configured %d\n"
             "# TYPE turbo_room_service_room_sync_diagnostics gauge\n"
             "turbo_room_service_room_sync_diagnostics %d\n"
             "# TYPE turbo_room_service_call_center_events gauge\n"
             "turbo_room_service_call_center_events %d\n"
             "# TYPE turbo_room_service_conference_policies gauge\n"
             "turbo_room_service_conference_policies %d\n"
             "# TYPE turbo_room_service_sfu_nodes gauge\n"
             "turbo_room_service_sfu_nodes %d\n"
             "# TYPE turbo_room_service_ivr_enabled gauge\n"
             "turbo_room_service_ivr_enabled %d\n"
             "# TYPE turbo_room_service_ivr_workers gauge\n"
             "turbo_room_service_ivr_workers %u\n"
             "# TYPE turbo_room_service_ivr_worker_capacity gauge\n"
             "turbo_room_service_ivr_worker_capacity %u\n"
             "# TYPE turbo_room_service_ivr_worker_high_water gauge\n"
             "turbo_room_service_ivr_worker_high_water %u\n"
             "# TYPE turbo_room_service_ivr_assignments gauge\n"
             "turbo_room_service_ivr_assignments %u\n"
             "# TYPE turbo_room_service_ivr_assignment_capacity gauge\n"
             "turbo_room_service_ivr_assignment_capacity %u\n"
             "# TYPE turbo_room_service_ivr_assignment_high_water gauge\n"
             "turbo_room_service_ivr_assignment_high_water %u\n"
             "# TYPE turbo_room_service_ivr_dialogs gauge\n"
             "turbo_room_service_ivr_dialogs %u\n"
             "# TYPE turbo_room_service_ivr_dialog_capacity gauge\n"
             "turbo_room_service_ivr_dialog_capacity %u\n"
             "# TYPE turbo_room_service_ivr_dialog_high_water gauge\n"
             "turbo_room_service_ivr_dialog_high_water %u\n"
             "# TYPE turbo_room_service_ivr_lease_expired_total counter\n"
             "turbo_room_service_ivr_lease_expired_total %llu\n"
             "# TYPE turbo_room_service_ivr_dispatch_timeout_total counter\n"
             "turbo_room_service_ivr_dispatch_timeout_total %llu\n"
             "# TYPE turbo_room_service_ivr_release_timeout_total counter\n"
             "turbo_room_service_ivr_release_timeout_total %llu\n"
             "# TYPE turbo_room_service_ivr_request_queue_items gauge\n"
             "turbo_room_service_ivr_request_queue_items %u\n"
             "# TYPE turbo_room_service_ivr_request_queue_capacity gauge\n"
             "turbo_room_service_ivr_request_queue_capacity %u\n"
             "# TYPE turbo_room_service_ivr_request_queue_high_water gauge\n"
             "turbo_room_service_ivr_request_queue_high_water %u\n"
             "# TYPE turbo_room_service_ivr_request_queue_drops_total counter\n"
             "turbo_room_service_ivr_request_queue_drops_total %llu\n"
             "# TYPE turbo_room_service_ivr_peer_event_queue_items gauge\n"
             "turbo_room_service_ivr_peer_event_queue_items %u\n"
             "# TYPE turbo_room_service_ivr_peer_event_queue_capacity gauge\n"
             "turbo_room_service_ivr_peer_event_queue_capacity %u\n"
             "# TYPE turbo_room_service_ivr_peer_event_queue_high_water gauge\n"
             "turbo_room_service_ivr_peer_event_queue_high_water %u\n"
             "# TYPE turbo_room_service_ivr_peer_event_queue_drops_total counter\n"
             "turbo_room_service_ivr_peer_event_queue_drops_total %llu\n"
             "# TYPE turbo_room_service_ivr_peer_event_queue_overflowed gauge\n"
             "turbo_room_service_ivr_peer_event_queue_overflowed %d\n",
             stats.running ? 1 : 0,
             control_auth_enabled(config) ? 1 : 0,
             (config && config->sfu_control_token && config->sfu_control_token[0] != '\0') ? 1 : 0,
             stats.room_sync_diagnostic_count,
             stats.call_center_event_count,
             stats.conference_policy_count,
             stats.sfu_node_count,
             ivr.enabled,
             ivr.workers,
             ivr.worker_capacity,
             ivr.worker_high_water,
             ivr.assignments,
             ivr.assignment_capacity,
             ivr.assignment_high_water,
             ivr.dialogs,
             ivr.dialog_capacity,
             ivr.dialog_high_water,
             (unsigned long long)ivr.lease_expired_total,
             (unsigned long long)ivr.dispatch_timeout_total,
             (unsigned long long)ivr.release_timeout_total,
             ivr.request_queue_items,
             ivr.request_queue_capacity,
             ivr.request_queue_high_water,
             (unsigned long long)ivr.request_queue_drops_total,
             ivr.peer_event_queue_items,
             ivr.peer_event_queue_capacity,
             ivr.peer_event_queue_high_water,
             (unsigned long long)ivr.peer_event_queue_drops_total,
             ivr.peer_event_queue_overflowed);

    if (written < 0 || (size_t)written >= sizeof(text)) {
        send_text(res, 500, "room service metrics overflow\n");
        return;
    }

    send_text(res, 200, text);
}

static void handle_get_room(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!room_id) {
        room_id = path_tail(req->path);
    }
    if (!service || !room_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room id");
        return;
    }

    json = room_summary_json(service, room_id);
    if (!json) {
        send_error_json(res, 404, "ROOM_NOT_FOUND", "room not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_participant(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *participant_id = get_params(req, "participant_id");
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!participant_id) {
        participant_id = get_query(req, "participant_id");
    }
    if (!service || !room_id || !participant_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room or participant id");
        return;
    }

    json = participant_summary_json(service, room_id, participant_id, NULL);
    if (!json) {
        send_error_json(res, 404, "PARTICIPANT_NOT_FOUND", "participant not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static int parse_participant_bandwidth_diagnostic_path(const char *path, char *room_id,
                                                       size_t room_id_size,
                                                       char *participant_id,
                                                       size_t participant_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    const char *participant_start;
    size_t len;

    if (!path || !room_id || !participant_id) {
        return -1;
    }

    room_id[0] = '\0';
    participant_id[0] = '\0';

    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strncmp(room_end, "/participant_bandwidth_diagnostic/", 34) != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }
    memcpy(room_id, room_start, len);
    room_id[len] = '\0';

    participant_start = room_end + 34;
    if (!*participant_start) {
        return -1;
    }

    len = strlen(participant_start);
    if (len >= participant_id_size) {
        return -1;
    }
    memcpy(participant_id, participant_start, len + 1);
    return 0;
}

static int parse_room_diagnostic_path(const char *path, char *room_id,
                                      size_t room_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    size_t len;

    if (!path || !room_id) {
        return -1;
    }

    room_id[0] = '\0';
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strcmp(room_end, "/room_diagnostic") != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }

    memcpy(room_id, room_start, len);
    room_id[len] = '\0';
    return 0;
}

static int parse_room_sync_diagnostic_path(const char *path, char *room_id,
                                           size_t room_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    size_t len;

    if (!path || !room_id) {
        return -1;
    }

    room_id[0] = '\0';
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strcmp(room_end, "/room_sync_diagnostic") != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }

    memcpy(room_id, room_start, len);
    room_id[len] = '\0';
    return 0;
}

static int parse_room_state_path(const char *path, char *room_id,
                                 size_t room_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    size_t len;

    if (!path || !room_id) {
        return -1;
    }

    room_id[0] = '\0';
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strcmp(room_end, "/state") != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }

    memcpy(room_id, room_start, len);
    room_id[len] = '\0';
    return 0;
}

static int parse_call_center_events_path(const char *path, char *room_id,
                                         size_t room_id_size) {
    const char *prefix = "/api/v1/rooms/";
    const char *room_start;
    const char *room_end;
    size_t len;

    if (!path || !room_id) {
        return -1;
    }

    room_id[0] = '\0';
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return -1;
    }

    room_start = path + strlen(prefix);
    room_end = strchr(room_start, '/');
    if (!room_end || strcmp(room_end, "/call_center_events") != 0) {
        return -1;
    }

    len = (size_t)(room_end - room_start);
    if (len == 0 || len >= room_id_size) {
        return -1;
    }

    memcpy(room_id, room_start, len);
    room_id[len] = '\0';
    return 0;
}

static void handle_get_room_diagnostic(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!room_id &&
        parse_room_diagnostic_path(req->path, room_id_buf, sizeof(room_id_buf)) == 0) {
        room_id = room_id_buf;
    }
    if (!service || !room_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room_id");
        return;
    }

    json = room_diagnostic_json(g_room_service_server, service, room_id);
    if (!json) {
        send_error_json(res, 404, "ROOM_NOT_FOUND", "room diagnostic not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_room_sync_diagnostic(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!room_id &&
        parse_room_sync_diagnostic_path(req->path, room_id_buf, sizeof(room_id_buf)) == 0) {
        room_id = room_id_buf;
    }
    if (!service || !room_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room_id");
        return;
    }

    json = room_sync_view_json(g_room_service_server, service, room_id);
    if (!json) {
        send_error_json(res, 404, "ROOM_NOT_FOUND", "room sync diagnostic not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_room_state(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!room_id &&
        parse_room_state_path(req->path, room_id_buf, sizeof(room_id_buf)) == 0) {
        room_id = room_id_buf;
    }
    if (!service || !room_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room_id");
        return;
    }

    json = room_state_json(g_room_service_server, service, room_id);
    if (!json) {
        send_error_json(res, 404, "ROOM_NOT_FOUND", "room state not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_call_center_events(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *after_sequence_text = get_query(req, "after_sequence");
    const char *limit_text = get_query(req, "limit");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char *json;
    int64_t after_sequence = 0;
    int limit = 32;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!room_id &&
        parse_call_center_events_path(req->path, room_id_buf, sizeof(room_id_buf)) == 0) {
        room_id = room_id_buf;
    }
    if (after_sequence_text && after_sequence_text[0]) {
        after_sequence = strtoll(after_sequence_text, NULL, 10);
    }
    if (limit_text && limit_text[0]) {
        limit = atoi(limit_text);
    }
    if (limit <= 0) {
        limit = 32;
    }
    if (limit > 64) {
        limit = 64;
    }
    if (!service || !room_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room_id");
        return;
    }

    json = call_center_events_json(g_room_service_server, room_id, after_sequence, limit);
    if (!json) {
        send_error_json(res, 500, "INTERNAL_ERROR", "call-center events unavailable");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_participant_bandwidth_diagnostic(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *participant_id = get_params(req, "participant_id");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char participant_id_buf[TURBO_PARTICIPANT_ID_MAX];
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!participant_id) {
        participant_id = get_query(req, "participant_id");
    }
    if ((!room_id || !participant_id) &&
        parse_participant_bandwidth_diagnostic_path(req->path, room_id_buf,
                                                    sizeof(room_id_buf),
                                                    participant_id_buf,
                                                    sizeof(participant_id_buf)) == 0) {
        if (!room_id) {
            room_id = room_id_buf;
        }
        if (!participant_id) {
            participant_id = participant_id_buf;
        }
    }
    if (!service || !room_id || !participant_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room_id or participant_id");
        return;
    }

    json = participant_bandwidth_diagnostic_json(g_room_service_server, service,
                                                 room_id, participant_id, NULL);
    if (!json) {
        send_error_json(res, 404, "PARTICIPANT_NOT_FOUND",
                        "participant bandwidth diagnostic not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_track(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *track_id = get_params(req, "track_id");
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!track_id) {
        track_id = get_query(req, "track_id");
    }
    if (!service || !room_id || !track_id) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing room or track id");
        return;
    }

    json = track_summary_json(service, room_id, track_id);
    if (!json) {
        send_error_json(res, 404, "TRACK_NOT_FOUND", "track not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_subscription(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *subscriber_participant_id = get_query(req, "subscriber_participant_id");
    const char *track_id = get_query(req, "track_id");
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!service || !room_id || !subscriber_participant_id || !track_id) {
        send_error_json(res, 400, "INVALID_REQUEST",
                        "missing room_id, subscriber_participant_id, or track_id");
        return;
    }

    json = subscription_summary_json(service, room_id, subscriber_participant_id, track_id);
    if (!json) {
        send_error_json(res, 404, "SUBSCRIPTION_NOT_FOUND", "subscription not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

static void handle_get_subscription_diagnostic(Req *req, Res *res) {
    turbo_room_service_t *service;
    const char *room_id = get_params(req, "id");
    const char *subscriber_participant_id = get_params(req, "subscriber_participant_id");
    const char *track_id = get_params(req, "track_id");
    char room_id_buf[TURBO_ROOM_ID_MAX];
    char subscriber_id_buf[TURBO_PARTICIPANT_ID_MAX];
    char track_id_buf[TURBO_TRACK_ID_MAX];
    char *json;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!room_id) {
        room_id = get_query(req, "room_id");
    }
    if (!subscriber_participant_id) {
        subscriber_participant_id = get_params(req, "subscriber_id");
    }
    if (!subscriber_participant_id) {
        subscriber_participant_id = get_query(req, "subscriber_participant_id");
    }
    if (!track_id) {
        track_id = get_params(req, "track");
    }
    if (!track_id) {
        track_id = get_query(req, "track_id");
    }
    if ((!room_id || !subscriber_participant_id || !track_id) &&
        parse_subscription_diagnostic_path(req->path, room_id_buf, sizeof(room_id_buf),
                                           subscriber_id_buf, sizeof(subscriber_id_buf),
                                           track_id_buf, sizeof(track_id_buf)) == 0) {
        if (!room_id) {
            room_id = room_id_buf;
        }
        if (!subscriber_participant_id) {
            subscriber_participant_id = subscriber_id_buf;
        }
        if (!track_id) {
            track_id = track_id_buf;
        }
    }
    if (!service || !room_id || !subscriber_participant_id || !track_id) {
        send_error_json(res, 400, "INVALID_REQUEST",
                        "missing room_id, subscriber_participant_id, or track_id");
        return;
    }

    json = subscription_diagnostic_json(g_room_service_server, service, room_id,
                                        subscriber_participant_id, track_id, NULL);
    if (!json) {
        send_error_json(res, 404, "SUBSCRIPTION_NOT_FOUND",
                        "subscription diagnostic not found");
        return;
    }

    send_json(res, 200, json);
    free(json);
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
static void issue_ccxml_call_media_grant(Res *res, const char *room_id,
                                       ccxml_admission_call_t *call) {
    room_service_app_server_t *server = res->api->server;
    const room_service_app_config_t *config = room_service_app_server_get_config(server);
    if (call->phase != CCXML_CALL_ACCEPTED && call->phase != CCXML_CALL_CONNECTED) {
        send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
        return;
    }
    if (call->sfu_busy) {
        set_header(res, "Retry-After", "1");
        send_error_json(res, 503, "CALL_MEDIA_GRANT_BUSY", "Call media grant update in progress");
        return;
    }
    const int first_bind = !call->media_route[0];
    char new_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    if (first_bind) {
        if (room_service_resolve_call_media_route(server, room_id, new_route) != 0) {
            send_error_json(res, 409, "CALL_MEDIA_ROUTE_UNAVAILABLE", "Assign a signed SFU node before requesting media");
            return;
        }
        if (turbo_media_generate_id(call->media_subject) != 0) {
            send_error_json(res, 503, "CALL_MEDIA_GRANT_FAILED", "Call media grant identifier unavailable");
            return;
        }
    }
    if (config->ccxml_prompt_worker_tenant && !call->caller_grant_issued) {
        if (first_bind) memcpy(call->media_route, new_route, strlen(new_route) + 1u);
        room_prompt_leg_t *leg = &call->prompt;
        if (leg->failed) {
            send_error_json(res, 503, "CALL_PROMPT_FAILED", "IVR prompt publisher failed");
            return;
        }
        if (!leg->opened && !leg->pending) (void)open_prompt_leg(res->api, call);
        if (call->phase >= CCXML_CALL_ENDING) {
            send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
            return;
        }
        if (!leg->opened || !leg->ready || leg->pending) {
            set_header(res, "Retry-After", "1");
            send_error_json(res, 503, "CALL_PROMPT_PENDING", "Waiting for the IVR prompt publisher");
            return;
        }
    }
    char target_route[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char participant_id[TURBO_PARTICIPANT_ID_MAX];
    char media_subject[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char prompt_grant_id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    const uint32_t saved_generation = call->generation;
    const bool has_prompt_grant = config->ccxml_prompt_worker_tenant != NULL;
    const char *src_route = first_bind ? new_route : call->media_route;
    memcpy(target_route, src_route, strlen(src_route) + 1u);
    memcpy(participant_id, call->participant_id, sizeof(participant_id));
    memcpy(media_subject, call->media_subject, sizeof(media_subject));
    if (has_prompt_grant) {
        memcpy(prompt_grant_id, call->prompt.grant_id, sizeof(prompt_grant_id));
    } else {
        prompt_grant_id[0] = '\0';
    }
    call->sfu_busy = true;
    sync_mutex_unlock(&res->api->ccxml_mutex);
    const int rc = room_service_update_call_media_grant(
        server, target_route, room_id, participant_id, media_subject, 1,
        has_prompt_grant ? prompt_grant_id : NULL);
    sync_mutex_lock(&res->api->ccxml_mutex);
    call->sfu_busy = false;
    if (!call->session.impl || call->generation != saved_generation) {
        send_error_json(res, 409, "CCXML_CALL_STALE", "Call generation is no longer active");
        return;
    }
    /* A lost response may mean the bind committed. Revoke at the same URL. */
    if (rc != ROOM_SERVICE_CALL_MEDIA_REJECTED) {
        call->caller_grant_bound = true;
        if (first_bind) memcpy(call->media_route, target_route, strlen(target_route) + 1u);
    }
    if (call->phase >= CCXML_CALL_ENDING) {
        send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
        return;
    }
    if (call->handoff.state != HANDOFF_NONE) {
        send_error_json(res, 409, "CALL_INPUT_STALE", "The IVR leg has ended");
        return;
    }
    if (rc != 0) {
        send_error_json(res, 503, "CALL_MEDIA_GRANT_FAILED", "SFU call media grant unavailable");
        return;
    }
    char *token = issue_sfu_media_token(config, room_id, call->participant_id, call->media_subject,
        config->ccxml_prompt_worker_tenant ? "sfu.media.subscribe sfu.media.trickle sfu.media.delete" :
        "sfu.media.publish sfu.media.subscribe sfu.media.trickle sfu.media.delete");
    tstr json = token ? tstr_format("{{\"ok\":true,\"call_generation\":{},"
                                   "\"media_token\":\"{}\",\"expires_in\":{}}}",
                                   call->generation, token, config->sfu_auth_ttl_seconds) : NULL;
    free(token);
    if (!json) {
        send_error_json(res, 503, "CALL_MEDIA_GRANT_FAILED", "Call media token issuance failed");
        return;
    }
    if (config->ccxml_prompt_worker_tenant && !call->caller_grant_issued)
        call->prompt.deadline_ms = monotonic_ms() + ROOM_SERVICE_PROMPT_OPEN_MS;
    call->caller_grant_issued = true;
    set_header(res, "Cache-Control", "no-store");
    send_json(res, 200, json);
    tstr_free(json);
}

static int finish_owned_ccxml_call(room_service_http_api_t *api, turbo_room_service_t *service,
                                   const char *room_id, ccxml_admission_call_t *call) {
    const int revoke = revoke_ccxml_call_media(api, call);
    if (revoke != 0) return revoke;
    turbo_room_participant_summary_t participant;
    if (turbo_room_service_get_participant_summary(service, room_id, call->participant_id,
                                                   &participant) == 0 &&
        participant.call_generation == call->generation &&
        room_service_remove_participant_for_call(service, room_id, call->participant_id,
                                                  call->generation) != 0) return -1;
    return end_ccxml_call(api, call);
}

static int finish_ccxml_room_call(Res *res, turbo_room_service_t *service,
                                  const char *room_id, ccxml_admission_call_t *call,
                                  ccxml_status dispatch_status) {
    begin_ccxml_call_end(call, NULL, monotonic_ms());
    if (dispatch_status != CCXML_OK) call->end_reason = dispatch_status;
    const int status = finish_owned_ccxml_call(res->api, service, room_id, call);
    if (status > 0) {
        send_call_close_pending(res);
    } else if (status < 0) {
        send_error_json(res, 503, "CCXML_CALL_FAILED", "CCXML call transition failed");
    } else {
        send_room_ok_json(res, service, room_id);
    }
    return 1;
}

static void apply_prompt_fact(room_prompt_leg_t *leg, const room_prompt_fact_t *fact) {
    switch (fact->kind) {
    case ROOM_PROMPT_RESULT:
        if (!leg->pending || fact->operation_generation != leg->operation_generation) return;
        if (leg->pending == IVR_MEDIA_COMMAND_SESSION_OPEN) {
            leg->opened = fact->status == IVR_OK;
            leg->failed = !leg->opened;
        } else if (leg->pending == IVR_MEDIA_COMMAND_SESSION_CLOSE) {
            if (fact->status == IVR_OK || fact->status == IVR_EDETACH_UNCONFIRMED)
                leg->opened = false;
        } else if (fact->status != IVR_OK) {
            leg->ended = true;
            leg->played = false;
        }
        leg->pending = 0;
        break;
    case ROOM_PROMPT_READY:
        leg->ready = true;
        break;
    case ROOM_PROMPT_DISCONNECTED:
        leg->ready = false;
        break;
    case ROOM_PROMPT_WORKER_LOST:
        leg->opened = false;
        leg->pending = 0;
        leg->failed = true;
        break;
    case ROOM_PROMPT_MEDIA_FAILED:
        leg->failed = true;
        break;
    case ROOM_PROMPT_PLAYED:
    case ROOM_PROMPT_NOT_PLAYED:
        if (!leg->ended && leg->play_operation_generation &&
            fact->operation_generation == leg->play_operation_generation) {
            leg->ended = true;
            leg->played = fact->kind == ROOM_PROMPT_PLAYED;
        }
        break;
    }
}

static void drain_prompt_facts(room_service_http_api_t *api) {
    disruptor_cursor_t cursor;
    for (size_t n = 0; n < ROOM_SERVICE_PROMPT_FACT_CAPACITY &&
         disruptor_worker_try_claim(api->prompt_facts, &cursor); ++n) {
        const room_prompt_fact_t *fact = disruptor_show_entry(api->prompt_facts, &cursor);
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            ccxml_admission_call_t *call = &api->ccxml_calls[i];
            if (call->generation == fact->call_generation &&
                strcmp(call->prompt.publisher_id, fact->publisher_id) == 0) {
                apply_prompt_fact(&call->prompt, fact);
                break;
            }
        }
        disruptor_worker_release_entry(api->prompt_facts, &cursor);
    }
}

static ccxml_status advance_call_prompt(room_service_http_api_t *api, ccxml_admission_call_t *call,
                                        uint64_t now) {
    room_prompt_leg_t *leg = &call->prompt;
    const bool waiting = call->handoff.state != HANDOFF_NONE;
    uint64_t generation = 0;
    const char *resource = waiting ? api->queue_resource :
        room_voice_dialog_pending_prompt(call->voice, &generation);
    if (!resource) return leg->failed ? CCXML_ADAPTER_ERROR : CCXML_OK;
    if (!leg->deadline_ms) leg->deadline_ms = now + ROOM_SERVICE_PROMPT_PLAY_MS;
    if (!leg->ended && now >= leg->deadline_ms) leg->failed = true;
    if ((leg->ended && !leg->pending) || leg->failed) {
        const bool played = leg->ended && leg->played && !leg->failed;
        leg->deadline_ms = 0;
        leg->play_operation_generation = 0u;
        leg->ended = false;
        leg->played = false;
        if (waiting) {
            if (!played) {
                /* The call failed, but its disconnect transition and journal
                   commit still have independent results. */
                TLOG_ERRORF("Queue prompt failed in room {} for generation {}: {}",
                            room_service_app_server_get_config(api->server)->ccxml_room_id,
                            call->generation, leg->failed ? "media unavailable or timed out" :
                                                           "Worker did not finish playback");
                begin_ccxml_call_end(call, "failed", now);
            }
            return CCXML_OK;
        }
        if (room_voice_dialog_complete_prompt(call->voice, generation, played) != VXML_OK)
            return CCXML_ADAPTER_ERROR;
        return progress_ccxml_voice_dialog(api, call);
    }
    if (leg->ready && !leg->play_operation_generation) {
        const ivr_status_t status = send_prompt_command(api, call, IVR_MEDIA_COMMAND_PLAY,
                                                        resource, leg->deadline_ms - now);
        if (status == IVR_OK) leg->play_operation_generation = leg->operation_generation;
        else if (status != IVR_EBUSY) leg->failed = true;
    }
    return CCXML_OK;
}

/* Both the prompt owner and HTTP commands apply the same cutoffs while
   holding ccxml_mutex. A delayed sweep must never renew an expired call. */
/* A definitive refusal leaves the old routing intact. Undo a failed
   transfer through the same private-to-original switch as cancellation.
   If a reply was lost, the route is unknowable: close all legs. */
static int consult_io(room_service_http_api_t *api, ccxml_admission_call_t *call, int action) {
    room_handoff_t *h = &call->handoff;
    call->sfu_busy = true;
    sync_mutex_unlock(&api->ccxml_mutex);
    int rc = room_consult_media(h, api->server, call->media_route, action);
    const bool rejected = rc == ROOM_SERVICE_CALL_MEDIA_REJECTED;
    if (rejected && (action == CALL_SWITCH_CONSULT || !action))
        rc = room_consult_media(h, api->server, call->media_route, ROOM_CONSULT_RESUME);
    sync_mutex_lock(&api->ccxml_mutex);
    call->sfu_busy = false;
    if (call->phase != CCXML_CALL_CONNECTED) return -1;
    const uint64_t now = monotonic_ms();
    if (rc || room_handoff_expiry(h, now) == HANDOFF_CALL_EXPIRED) {
        begin_ccxml_call_end(call, rc ? "failed" : "timeout", now);
        return -1;
    }
    if (action == CALL_SWITCH_REJOIN) {
        h->rejoining = false;
    } else if (rejected || action == ROOM_CONSULT_RESUME || action == ROOM_CONSULT_TRANSFER) {
        h->rejoining = h->consult.state == CONSULT_PRIVATE;
        if (h->rejoining) h->accepted_at = now;
        const bool transfer = !rejected && action == ROOM_CONSULT_TRANSFER;
        if (room_consult_finish(h, api->server, transfer)) {
            begin_ccxml_call_end(call, "failed", now);
            return -1;
        }
        if (transfer && call->interaction.id[0])
            memcpy(call->interaction.agent, h->agent, strlen(h->agent) + 1u);
    } else {
        h->consult.state = action == CALL_SWITCH_CONSULT ? CONSULT_PRIVATE : CONSULT_CONNECTING;
        h->consult.since = h->consult.last_seen = now;
    }
    return rejected ? 1 : 0;
}

static int expire_handoff(room_service_http_api_t *api, ccxml_admission_call_t *call, uint64_t now) {
    if (call->phase != CCXML_CALL_CONNECTED) return 0;
    const room_handoff_expiry_t expiry = room_handoff_expiry(&call->handoff, now);
    if (expiry == HANDOFF_CALL_EXPIRED) {
        begin_ccxml_call_end(call, "timeout", now);
    } else if (!call->sfu_busy && room_consult_expired(&call->handoff.consult, now)) {
        return consult_io(api, call, ROOM_CONSULT_RESUME);
    } else if (expiry == HANDOFF_OFFER_EXPIRED && room_handoff_decline(&call->handoff, api->server) != 0) {
        begin_ccxml_call_end(call, "failed", now);
        return -1;
    }
    return 0;
}

/* The final listener is bound last. Never inspect grants during unlocked SFU I/O. */
static bool handoff_media_bound(const ccxml_admission_call_t *call) {
    return !call->sfu_busy && call->handoff.grants[HANDOFF_GRANTS - 1].bound;
}

static int bind_handoff_media(room_service_http_api_t *api, ccxml_admission_call_t *call) {
    room_handoff_t *h = &call->handoff;
    call->sfu_busy = true;
    sync_mutex_unlock(&api->ccxml_mutex);
    const int rc = room_handoff_media(h, api->server, call->media_route, true);
    sync_mutex_lock(&api->ccxml_mutex);
    call->sfu_busy = false;
    /* A concurrent hangup owns the terminal reason. Leave any committed
       grants on the pinned call for the prompt owner's reverse revoke. */
    const uint64_t completed = monotonic_ms();
    if (call->phase != CCXML_CALL_CONNECTED) return 1;
    if (rc != 0 || room_handoff_expiry(h, completed) == HANDOFF_CALL_EXPIRED) {
        begin_ccxml_call_end(call, rc ? "failed" : "timeout", completed);
        return -1;
    }
    return 0;
}

static ccxml_status advance_connected_call(room_service_http_api_t *api,
                                            ccxml_admission_call_t *call, uint64_t now) {
    room_handoff_t *h = &call->handoff;
    if (h->state == HANDOFF_NONE) return advance_call_prompt(api, call, now);
    const bool queue_audio = api->queue_resource[0] != '\0';
    if (h->state == HANDOFF_DRAINING) {
        if (!queue_audio) {
            const int rc = revoke_ccxml_call_media(api, call);
            if (rc < 0) return CCXML_ADAPTER_ERROR;
            if (rc || call->phase != CCXML_CALL_CONNECTED) return CCXML_OK;
        }
        if (room_handoff_enqueue(h, api->server, call->route->queue, call->route->priority,
                                 call->participant_id, monotonic_ms()) != 0)
            return CCXML_ADAPTER_ERROR;
        call->interaction.queued_ms = h->queued_at;
        return CCXML_OK;
    }
    if (expire_handoff(api, call, now) != 0) return CCXML_ADAPTER_ERROR;
    if (!queue_audio || call->phase != CCXML_CALL_CONNECTED) return CCXML_OK;
    if (h->state == HANDOFF_QUEUED || h->state == HANDOFF_OFFERED)
        return advance_call_prompt(api, call, now);
    if (h->state == HANDOFF_CONNECTING && !handoff_media_bound(call)) {
        const int rc = revoke_ccxml_call_media(api, call);
        if (rc < 0) return CCXML_ADAPTER_ERROR;
        if (rc) return CCXML_OK;
        /* Revocation may have released the mutex or consumed the connection
           deadline. Binding owns any terminal transition after this check. */
        if (expire_handoff(api, call, monotonic_ms()) != 0) return CCXML_ADAPTER_ERROR;
        if (call->phase == CCXML_CALL_CONNECTED) bind_handoff_media(api, call);
    }
    return CCXML_OK;
}

static ccxml_admission_call_t *agent_call_locked(room_service_http_api_t *api, const char *agent) {
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        ccxml_admission_call_t *call = &api->ccxml_calls[i];
        if ((call->handoff.agent[0] && !strcmp(call->handoff.agent, agent)) ||
            (call->handoff.consult.state && !strcmp(call->handoff.consult.agent, agent))) return call;
    }
    return NULL;
}

/* Only an unassigned shift may expire independently. While the seat owns
   an offer or call, the handoff deadlines and media cleanup pin its owner. */
static void expire_shifts_locked(room_service_http_api_t *api, turbo_room_service_t *service,
                                 uint64_t now) {
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        room_agent_shift_t *shift = &api->shifts[i];
        if (!room_shift_expired(shift, now) || agent_call_locked(api, shift->agent)) continue;
        /* An expired page must lose its capability even on an ACD error. */
        if (room_service_shift_transition(service, shift->agent, ROOM_SHIFT_SIGN_OUT, NULL) != 0)
            TLOG_ERROR("Cannot mark expired desk shift offline: inconsistent ACD state");
        *shift = (room_agent_shift_t){0};
    }
}

static void run_room_prompts(void *user) {
    room_service_http_api_t *api = user;
    const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
    turbo_room_service_t *service = room_service_app_server_get_service(api->server);
    while (atomic_load_explicit(&api->prompt_running, memory_order_acquire)) {
        sync_mutex_lock(&api->ccxml_mutex);
        drain_prompt_facts(api);
        if (config->ccxml_route_count) expire_shifts_locked(api, service, monotonic_ms());
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            ccxml_admission_call_t *call = &api->ccxml_calls[i];
            if (!call->session.impl || call->sfu_busy) continue;
            const uint64_t now = monotonic_ms();
            ccxml_status status = CCXML_OK;
            if (call->phase == CCXML_CALL_CONNECTED) {
                status = advance_connected_call(api, call, now);
            }
            if (call->phase == CCXML_CALL_ACCEPTED && call->prompt.publisher_id[0] &&
                (call->prompt.failed || now >= call->prompt.deadline_ms))
                status = CCXML_ADAPTER_ERROR;
            expire_unclaimed_prompt(call, now);
            if (status != CCXML_OK || call->decision == CCXML_CALL_DISCONNECT ||
                ccxml_session_is_terminated(&call->session)) {
                begin_ccxml_call_end(call, NULL, monotonic_ms());
                if (status != CCXML_OK) call->end_reason = status;
            }
            if (call->phase >= CCXML_CALL_ENDING) {
                const int finished = call->phase == CCXML_CALL_ENDED ? end_ccxml_call(api, call) :
                    finish_owned_ccxml_call(api, service, config->ccxml_room_id, call);
                if (finished < 0 && !call->session.impl) {
                    if (api->prompt_drain == PROMPT_DRAIN_ACTIVE)
                        api->prompt_drain = PROMPT_DRAIN_FAILED;
                    if (!api->failed_records[i].generation)
                        TLOG_ERRORF("CCXML prompt call in {} ended with a transition error", config->ccxml_room_id);
                }
            }
        }
        sync_mutex_unlock(&api->ccxml_mutex);
        sleep_ms(ROOM_SERVICE_PROMPT_POLL_MS);
    }
}

static tstr desk_tokens(Res *res, ccxml_admission_call_t *call, const char *offer,
                        const room_handoff_grant_t *tx, const room_handoff_grant_t *rx) {
    tstr json = NULL;
    const room_service_app_config_t *config = room_service_app_server_get_config(res->api->server);
    char *publish = issue_sfu_media_token(config, config->ccxml_room_id, tx->participant,
        tx->id, "sfu.media.publish sfu.media.delete sfu.media.trickle");
    char *subscribe = publish ? issue_sfu_media_token(config, config->ccxml_room_id,
        rx->participant, rx->id, "sfu.media.subscribe sfu.media.delete sfu.media.trickle") : NULL;
    if (subscribe) {
        json = tstr_format("{{\"ok\":true,\"input_generation\":0,\"agent_state\":\"connecting\","
                           "\"call_generation\":{},\"offer_id\":\"{}\","
                           "\"publish_id\":\"{}\",\"publish_token\":\"{}\","
                           "\"subscribe_id\":\"{}\",\"subscribe_token\":\"{}\"{}}}",
                           call->generation, offer, tx->participant, publish, rx->participant, subscribe,
                           call->handoff.rejoining ? ",\"resume_required\":true" : "");
    }
    free(publish);
    free(subscribe);
    return json;
}

static void send_handoff_status(Res *res, ccxml_admission_call_t *call, bool agent,
                                bool with_customer, bool with_ticket) {
    static const char *const states[] = {"none", "draining", "queued", "offered", "connecting", "active"};
    room_handoff_t *h = &call->handoff;
    set_header(res, "Cache-Control", "no-store");
    tstr json = NULL;
    if (((h->state == HANDOFF_CONNECTING && !h->published[agent]) ||
         (agent && h->rejoining)) && handoff_media_bound(call)) {
        json = desk_tokens(res, call, h->offer, &h->grants[agent ? AGENT_TX : CUSTOMER_TX],
                           &h->grants[agent ? AGENT_RX : CUSTOMER_RX]);
    } else {
        char *summary = NULL;
        if (agent && with_customer && h->state == HANDOFF_ACTIVE) {
            summary = room_customer_summary(res->api->customers, &call->interaction);
            if (!summary) {
                send_error_json(res, 503, "CUSTOMER_UNAVAILABLE", "Customer information unavailable");
                return;
            }
        }
        const char *offer = !agent && h->customer_offer[0] ? h->customer_offer : h->offer;
        char consult[160] = "";
        if (!agent && (h->consult.state == CONSULT_PRIVATE || h->rejoining)) {
            strcpy(consult, ",\"on_hold\":true");
        } else if (agent && h->consult.state) {
            const char *phase = h->consult.state == CONSULT_OFFERED ? "offered" :
                                h->consult.state == CONSULT_CONNECTING ? "connecting" : "private";
            const int n = fmt(consult, sizeof(consult), ",\"consult_id\":\"{}\",\"consult_state\":\"{}\"",
                              h->consult.offer, phase);
            if (n <= 0 || (size_t)n >= sizeof(consult)) {
                json_serialize_free(summary);
                send_error_json(res, 500, "INTERNAL_ERROR", "Cannot encode consultation");
                return;
            }
        }
        const bool show_ticket = agent && with_ticket && h->state == HANDOFF_ACTIVE;
        char *ticket = NULL;
        if (show_ticket && call->interaction.ticket.revision) {
            ticket = room_ticket_json(&call->interaction.ticket);
            if (!ticket) {
                json_serialize_free(summary);
                send_error_json(res, 503, "TICKET_UNAVAILABLE", "Cannot encode ticket");
                return;
            }
        }
        json = tstr_format("{{\"ok\":true,\"input_generation\":0,\"agent_state\":\"{}\","
                           "\"call_generation\":{},\"offer_id\":\"{}\",\"both_published\":{}{}{}{}{}{}{}}}",
                           states[h->state], call->generation, offer,
                           h->published[0] && h->published[1] ? "true" : "false",
                           !agent && res->api->queue_resource[0] && h->state <= HANDOFF_OFFERED
                               ? ",\"queue_audio\":true" : "",
                           consult, summary ? ",\"customer\":" : "", summary ? summary : "",
                           show_ticket ? ",\"ticket\":" : "", ticket ? ticket : show_ticket ? "null" : "");
        json_serialize_free(ticket);
        json_serialize_free(summary);
    }
    if (!json) {
        begin_ccxml_call_end(call, "failed", monotonic_ms());
        send_error_json(res, 503, "CALL_MEDIA_GRANT_FAILED", "Could not issue handoff state");
        return;
    }
    h->last_seen[agent] = monotonic_ms();
    send_json(res, 200, json);
    tstr_free(json);
}

static bool matches_handoff(const ccxml_admission_call_t *call, const json_value_t *root) {
    const char *offer = json_string_field(root, "offer_id");
    return call && call->phase == CCXML_CALL_CONNECTED && call->handoff.offer[0] &&
           offer && strcmp(offer, call->handoff.offer) == 0 &&
           json_number(json_object_get(root, "call_generation")) == (double)call->generation;
}

static void acknowledge_handoff(Res *res, ccxml_admission_call_t *call, bool agent, bool ready) {
    room_handoff_t *h = &call->handoff;
    if (h->state != HANDOFF_CONNECTING || !handoff_media_bound(call) ||
        (ready && (!h->published[0] || !h->published[1]))) {
        send_error_json(res, 409, "CALL_MEDIA_NOT_READY", "Both publishers must connect before listening");
        return;
    }
    if (!ready) {
        h->published[agent] = true;
    } else if (room_handoff_confirm(h, res->api->server, agent) != 0) {
        begin_ccxml_call_end(call, "failed", monotonic_ms());
        send_error_json(res, 503, "AGENT_COMMIT_FAILED", "Could not commit the seat reservation");
        return;
    }
    if (h->state == HANDOFF_ACTIVE && call->interaction.id[0]) {
        call->interaction.answered_ms = monotonic_ms();
        memcpy(call->interaction.agent, h->agent, strlen(h->agent) + 1);
    }
    send_handoff_status(res, call, agent, false, false);
}

typedef struct {
    const char *queues[ROOM_SERVICE_MAX_CCXML_ROUTES];
    int count;
    uint32_t routes;
} agent_queues_t;
_Static_assert(ROOM_SERVICE_MAX_CCXML_ROUTES <= 32, "shift route mask too small");

static bool queue_allowed(const agent_queues_t *eligible, const char *queue) {
    for (int i = 0; i < eligible->count; ++i)
        if (!strcmp(eligible->queues[i], queue)) return true;
    return false;
}

static bool managed_queue(const room_service_app_config_t *config, const char *queue) {
    for (int i = 0; i < config->ccxml_route_count; ++i)
        if (!strcmp(config->ccxml_routes[i].queue, queue)) return true;
    return false;
}

static void offer_waiting_call(Res *res, turbo_room_service_t *service,
                               const char *agent, uint64_t now, const agent_queues_t *eligible) {
    room_service_http_api_t *api = res->api;
    turbo_call_center_queue_entry_summary_t head;
    if (room_service_peek_queues(service, eligible->queues, eligible->count,
                                 TURBO_CALL_CENTER_QUEUE_CALLER, &head) != 0) {
        send_json(res, 200, "{\"ok\":true,\"agent_state\":\"idle\"}");
        return;
    }
    ccxml_admission_call_t *call = find_ccxml_call(api, head.endpoint_id);
    if (!call || call->phase != CCXML_CALL_CONNECTED ||
        call->handoff.state != HANDOFF_QUEUED ||
        strcmp(call->handoff.queue, head.queue_id) != 0 ||
        strcmp(call->handoff.customer_entry, head.entry_id) != 0 ||
        room_handoff_expiry(&call->handoff, now) != HANDOFF_CURRENT ||
        room_handoff_offer(&call->handoff, api->server, agent, now) != 0) {
        send_error_json(res, 409, "AGENT_OFFER_UNAVAILABLE", "Queue head is no longer available");
        return;
    }
    send_handoff_status(res, call, true, false, false);
}

static const char *shift_state_name(turbo_call_center_agent_state_t state) {
    switch (state) {
    case TURBO_CALL_CENTER_AGENT_AVAILABLE: return "idle";
    case TURBO_CALL_CENTER_AGENT_OFFLINE: return "paused";
    case TURBO_CALL_CENTER_AGENT_WRAP_UP: return "wrap_up";
    default: return "busy";
    }
}

static void send_shift(Res *res, const char *state, const char *id) {
    char body[160];
    const int n = fmt(body, sizeof(body), "{{\"ok\":true,\"agent_state\":\"{}\"{}{}{}}}",
                      state, id ? ",\"shift_id\":\"" : "", id ? id : "", id ? "\"" : "");
    if (n <= 0 || (size_t)n >= sizeof(body))
        send_error_json(res, 500, "INTERNAL_ERROR", "Cannot encode shift");
    else send_json(res, 200, body);
}

/* Returns true if the command was handled here. Only the current signed-in
   page can reach the offer and media handlers below. */
static bool handle_shift_locked(Res *res, turbo_room_service_t *service, const char *agent,
                                const char *type, const json_value_t *root,
                                const ccxml_admission_call_t *call, uint64_t now, uint32_t routes) {
    room_service_http_api_t *api = res->api;
    room_agent_shift_t *slot = NULL, *shift = NULL;
    expire_shifts_locked(api, service, now);
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        room_agent_shift_t *candidate = &api->shifts[i];
        if (!candidate->id[0]) slot = candidate;
        else if (!strcmp(candidate->agent, agent)) shift = candidate;
    }
    const json_value_t *id = json_object_get(root, "shift_id");
    if (!strcmp(type, "agent_sign_in")) {
        if (id || !turbo_media_path_id_valid(agent, TURBO_CALL_CENTER_ENDPOINT_ID_MAX)) {
            send_error_json(res, 400, "INVALID_REQUEST", "Sign in with a valid seat and no shift_id");
            return true;
        }
        if (shift || call) {
            send_error_json(res, 409, "AGENT_SIGNED_IN", "A shift already owns this seat");
            return true;
        }
        room_agent_shift_t pending = {.last_seen = now, .routes = routes};
        if (!slot || turbo_media_generate_id(pending.id) != 0) {
            send_error_json(res, 503, "AGENT_SHIFT_UNAVAILABLE", "Cannot allocate a shift");
            return true;
        }
        turbo_call_center_agent_state_t state;
        const int rc = room_service_shift_transition(service, agent, ROOM_SHIFT_SIGN_IN, &state);
        if (rc != 0) {
            send_error_json(res, rc > 0 ? 409 : 503, "AGENT_UNAVAILABLE", "Cannot activate this seat");
            return true;
        }
        memcpy(pending.agent, agent, strlen(agent) + 1u);
        *slot = pending;
        send_shift(res, shift_state_name(state), slot->id);
        return true;
    }
    if (!shift || !id || json_type(id) != JSON_STRING ||
        !turbo_media_interaction_id_valid(json_string(id), json_string_len(id)) ||
        strcmp(shift->id, json_string(id))) {
        send_error_json(res, 409, "AGENT_SHIFT_STALE", "Sign in to own this seat");
        return true;
    }

    shift->routes = routes;
    if (!strcmp(type, "agent_shift_status") || (!call && !strcmp(type, "agent_poll"))) {
        turbo_call_center_agent_state_summary_t summary;
        if (turbo_room_service_get_call_center_agent_state(service, agent, &summary) != 0) {
            send_error_json(res, 503, "AGENT_UNAVAILABLE", "Cannot read this seat");
            return true;
        }
        shift->last_seen = now;
        if (!call && summary.state == TURBO_CALL_CENTER_AGENT_AVAILABLE && !strcmp(type, "agent_poll"))
            return false;
        send_shift(res, call ? (call->phase >= CCXML_CALL_ENDING ? "ending" : "busy") :
                   shift_state_name(summary.state), NULL);
        return true;
    }

    room_shift_action_t action;
    if (!strcmp(type, "agent_pause")) action = ROOM_SHIFT_PAUSE;
    else if (!strcmp(type, "agent_resume")) action = ROOM_SHIFT_RESUME;
    else if (!strcmp(type, "agent_finish_wrap_up")) action = ROOM_SHIFT_FINISH;
    else if (!strcmp(type, "agent_sign_out")) action = ROOM_SHIFT_SIGN_OUT;
    else {
        const char *offer = json_string_field(root, "offer_id");
        if (call && (matches_handoff(call, root) || !strcmp(type, "agent_poll") ||
                     (!strcmp(call->handoff.consult.agent, agent) && offer &&
                      !strcmp(offer, call->handoff.consult.offer))))
            shift->last_seen = now;
        return false;
    }
    if (call) {
        send_error_json(res, 409, "AGENT_BUSY", "Finish the assigned call first");
        return true;
    }
    turbo_call_center_agent_state_t state;
    const int rc = room_service_shift_transition(service, agent, action, &state);
    if (rc != 0) {
        send_error_json(res, rc > 0 ? 409 : 503, "AGENT_STATE_CONFLICT", "Cannot change shift state");
    } else if (action == ROOM_SHIFT_SIGN_OUT) {
        *shift = (room_agent_shift_t){0};
        send_shift(res, "offline", NULL);
    } else {
        shift->last_seen = now;
        send_shift(res, shift_state_name(state), NULL);
    }
    return true;
}

static void consult_primary_command(Res *res, turbo_room_service_t *service,
                                    ccxml_admission_call_t *call, const char *type,
                                    const json_value_t *root, uint64_t now) {
    room_handoff_t *h = &call->handoff;
    room_consult_t *c = &h->consult;
    room_service_http_api_t *api = res->api;
    const char *id = json_string_field(root, "consult_id");
    if (h->state != HANDOFF_ACTIVE || h->rejoining || call->sfu_busy) goto unavailable;
    if (!strcmp(type, "agent_consult")) {
        const char *target = json_string_field(root, "consult_agent_id");
        if (!turbo_media_path_id_valid(target, sizeof(c->agent)) || !strcmp(target, h->agent)) {
            send_error_json(res, 400, "INVALID_REQUEST", "Choose a different seat");
            return;
        }
        if (c->state || agent_call_locked(api, target)) goto unavailable;
        const room_service_app_config_t *config = room_service_app_server_get_config(api->server);
        const uint32_t route = UINT32_C(1) << (call->route - config->ccxml_routes);
        for (int i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            const room_agent_shift_t *shift = &api->shifts[i];
            if (!shift->id[0] || strcmp(shift->agent, target) || !(shift->routes & route)) continue;
            room_consult_t pending = {.state = CONSULT_OFFERED, .since = now};
            if (turbo_media_generate_id(pending.offer)) {
                send_error_json(res, 503, "AGENT_OFFER_FAILED", "Cannot create consultation");
                return;
            }
            if (room_service_consult_transition(service, h->agent, target, ROOM_CONSULT_RESERVE))
                goto unavailable;
            memcpy(pending.agent, target, strlen(target) + 1u);
            *c = pending;
            send_handoff_status(res, call, true, false, false);
            return;
        }
    } else if (c->state && id && !strcmp(c->offer, id)) {
        const bool transfer = !strcmp(type, "agent_transfer");
        if (transfer && c->state != CONSULT_PRIVATE) goto unavailable;
        const int rc = consult_io(api, call, transfer ? ROOM_CONSULT_TRANSFER : ROOM_CONSULT_RESUME);
        if (rc < 0) send_error_json(res, 503, "CONSULT_MEDIA_FAILED", "Cannot confirm media switch");
        else if (rc > 0) send_error_json(res, 409, "CONSULT_REJECTED", "Original call restored");
        else if (transfer) send_shift(res, "wrap_up", NULL);
        else send_handoff_status(res, call, true, false, false);
        return;
    }
unavailable:
    send_error_json(res, 409, "CONSULT_UNAVAILABLE", "No matching consultation or available seat");
}

static void consult_target_command(Res *res, ccxml_admission_call_t *call, const char *type,
                                   const json_value_t *root) {
    room_consult_t *c = &call->handoff.consult;
    const char *offer = json_string_field(root, "offer_id");
    const bool poll = !strcmp(type, "agent_poll");
    if (call->phase != CCXML_CALL_CONNECTED ||
        (poll ? c->state != CONSULT_OFFERED :
         (!offer || strcmp(c->offer, offer) ||
          json_number(json_object_get(root, "call_generation")) != (double)call->generation))) {
        send_error_json(res, 409, "AGENT_OFFER_STALE", "No matching consultation");
        return;
    }
    int rc = 0;
    if (!strcmp(type, "agent_accept") && c->state == CONSULT_OFFERED) {
        rc = consult_io(res->api, call, 0);
    } else if (!strcmp(type, "agent_media_published") && c->state == CONSULT_CONNECTING) {
        c->published = true;
    } else if (!strcmp(type, "agent_media_ready") && c->state == CONSULT_CONNECTING && c->published) {
        rc = consult_io(res->api, call, CALL_SWITCH_CONSULT);
    } else if ((!strcmp(type, "agent_decline") && c->state == CONSULT_OFFERED) ||
               (!strcmp(type, "agent_leave_consult") && c->state != CONSULT_OFFERED)) {
        rc = consult_io(res->api, call, ROOM_CONSULT_RESUME);
        if (!rc) {
            send_shift(res, "idle", NULL);
            return;
        }
    } else if (!poll && strcmp(type, "agent_status")) {
        send_error_json(res, 409, "CONSULT_UNAVAILABLE", "Unexpected consultation command");
        return;
    }
    if (rc) {
        send_error_json(res, rc < 0 ? 503 : 409, "CONSULT_MEDIA_FAILED", "Consultation unavailable");
        return;
    }
    c->last_seen = monotonic_ms();
    tstr json;
    if (c->state == CONSULT_CONNECTING && !c->published) {
        json = desk_tokens(res, call, c->offer, c->grants, c->grants + 1);
    } else {
        json = tstr_format("{{\"ok\":true,\"consult\":true,\"agent_state\":\"{}\","
                           "\"call_generation\":{},\"offer_id\":\"{}\",\"both_published\":{}}}",
                           c->state == CONSULT_PRIVATE ? "active" :
                           c->state == CONSULT_CONNECTING ? "connecting" : "offered",
                           call->generation, c->offer, c->published ? "true" : "false");
    }
    if (!json) {
        const int cancelled = consult_io(res->api, call, ROOM_CONSULT_RESUME);
        send_error_json(res, 503, "CONSULT_MEDIA_FAILED",
                        cancelled ? "Cannot restore call" : "Could not issue consultation grants");
        return;
    }
    send_json(res, 200, json);
    tstr_free(json);
}

static void agent_command_locked(Res *res, turbo_room_service_t *service, const char *agent,
                                 const char *type, const json_value_t *root, bool with_customer,
                                 bool ticket_access, const agent_queues_t *eligible) {
    room_service_http_api_t *api = res->api;
    const uint64_t now = monotonic_ms();
    ccxml_admission_call_t *call = agent_call_locked(api, agent);
    if (call && expire_handoff(api, call, now) != 0) {
        send_error_json(res, 503, "AGENT_RELEASE_FAILED", "Could not release the seat");
        return;
    }
    if (call && strcmp(call->handoff.agent, agent) && strcmp(call->handoff.consult.agent, agent))
        call = NULL;
    if (call && !queue_allowed(eligible, call->handoff.queue)) {
        send_error_json(res, 403, "AGENT_SKILL_REQUIRED", "Signed skill required for this call");
        return;
    }
    if (handle_shift_locked(res, service, agent, type, root, call, now, eligible->routes)) return;
    if (call && (call->handoff.consult.state || call->handoff.rejoining) &&
        call->sfu_busy && call->phase == CCXML_CALL_CONNECTED) {
        send_error_json(res, 409, "CONSULT_PENDING", "Media switch pending");
        return;
    }
    if (call && call->handoff.consult.state && !strcmp(call->handoff.consult.agent, agent)) {
        consult_target_command(res, call, type, root);
        return;
    }
    if (strcmp(type, "agent_poll") == 0) {
        if (!call) offer_waiting_call(res, service, agent, now, eligible);
        else if (call->phase == CCXML_CALL_CONNECTED && call->handoff.state == HANDOFF_OFFERED)
            send_handoff_status(res, call, true, false, false);
        else send_error_json(res, 409, "AGENT_UNAVAILABLE", "An existing call owns this seat");
        return;
    }
    if (!matches_handoff(call, root)) {
        send_error_json(res, 409, "AGENT_OFFER_STALE", "No matching live offer");
        return;
    }
    room_handoff_t *h = &call->handoff;
    if (!strcmp(type, "agent_consult") || !strcmp(type, "agent_cancel_consult") ||
        !strcmp(type, "agent_transfer")) {
        consult_primary_command(res, service, call, type, root, now);
    } else if (strcmp(type, "agent_status") == 0) {
        send_handoff_status(res, call, true, with_customer, ticket_access);
    } else if (h->rejoining && !strcmp(type, "agent_media_ready")) {
        const char *publisher = json_string_field(root, "publish_id");
        if (!publisher || strcmp(publisher, h->grants[AGENT_TX].participant)) {
            send_error_json(res, 409, "CALL_MEDIA_NOT_READY", "Confirm the new publisher");
        } else if (consult_io(api, call, CALL_SWITCH_REJOIN)) {
            send_error_json(res, 503, "CONSULT_MEDIA_FAILED", "Cannot reconnect customer");
        } else send_handoff_status(res, call, true, with_customer, ticket_access);
    } else if (!strcmp(type, "agent_set_ticket")) {
        if (h->state != HANDOFF_ACTIVE || h->rejoining) {
            send_error_json(res, 409, "TICKET_NOT_ACTIVE", "Answer the call before editing its ticket");
            return;
        }
        const int rc = room_ticket_update(&call->interaction.ticket, json_object_get(root, "ticket"));
        if (rc < 0) send_error_json(res, 400, "INVALID_TICKET", "Invalid ticket");
        else if (rc > 0) send_error_json(res, 409, "TICKET_STALE", "Read the current ticket before editing");
        else send_handoff_status(res, call, true, false, true);
    } else if (strcmp(type, "agent_hangup") == 0 && h->state >= HANDOFF_CONNECTING) {
        begin_ccxml_call_end(call, NULL, now);
        send_json(res, 200, "{\"ok\":true,\"agent_state\":\"ending\"}");
    } else if (strcmp(type, "agent_media_published") == 0 || strcmp(type, "agent_media_ready") == 0) {
        acknowledge_handoff(res, call, true, strcmp(type, "agent_media_ready") == 0);
    } else if (h->state != HANDOFF_OFFERED) {
        send_error_json(res, 409, "AGENT_OFFER_STALE", "Offer is no longer ringing");
    } else if (strcmp(type, "agent_decline") == 0) {
        if (room_handoff_decline(h, api->server) != 0) {
            begin_ccxml_call_end(call, "failed", now);
            send_error_json(res, 503, "AGENT_RELEASE_FAILED", "Could not release the seat");
        } else send_json(res, 200, "{\"ok\":true,\"agent_state\":\"idle\"}");
    } else if (strcmp(type, "agent_accept") == 0) {
        h->state = HANDOFF_CONNECTING;
        h->accepted_at = now;
        if (!api->queue_resource[0]) {
            const int rc = bind_handoff_media(api, call);
            if (rc > 0) {
                send_error_json(res, 409, "AGENT_OFFER_STALE", "Call ended while binding media");
                return;
            }
            if (rc < 0) {
                send_error_json(res, 503, "AGENT_MEDIA_FAILED", "Could not bind both media directions");
                return;
            }
        }
        send_handoff_status(res, call, true, false, false);
    } else {
        send_error_json(res, 400, "INVALID_REQUEST", "Unknown agent command");
    }
}

static void send_speech_menu(Res *res, const room_voice_dialog_t *voice) {
    json_value_t *reply = json_create_object();
    json_value_t *choices = json_create_object();
    char *body = NULL;
    if (!reply || !choices || !json_object_set_bool(reply, "ok", true) ||
        !json_object_set_number(reply, "input_generation", room_voice_dialog_input_generation(voice)))
        goto done;
    for (size_t i = 0; ; ++i) {
        char key[2] = {0};
        const char *label = room_voice_dialog_choice(voice, i, key);
        if (!label) break;
        if (*label && !json_object_set_string(choices, key, label)) goto done;
    }
    if (json_object_size(choices)) {
        if (!json_object_add_checked(reply, "speech_choices", choices)) goto done;
        choices = NULL;
    }
    body = json_serialize(reply, NULL);
done:
    json_free(choices);
    json_free(reply);
    set_header(res, "Cache-Control", "no-store");
    if (body) send_json(res, 200, body);
    else send_error_json(res, 503, "CALL_INPUT_FAILED", "Cannot encode menu choices");
    json_serialize_free(body);
}

static int handle_ccxml_lifecycle_locked(Res *res, turbo_room_service_t *service,
                                         const char *room_id, const char *type,
                                         const json_value_t *root, bool speech) {
    const int issue_media = strcmp(type, "issue_call_media_grant") == 0;
    const int read_input = strcmp(type, "get_call_input") == 0;
    const int submit_input = strcmp(type, "submit_call_dtmf") == 0;
    const int publish = strcmp(type, "call_media_published") == 0;
    const int ready = strcmp(type, "call_media_ready") == 0;
    const int close_room = strcmp(type, "close_room") == 0;
    if (close_room || strcmp(type, "assign_sfu_node") == 0 || strcmp(type, "resync_room") == 0) {
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            const ccxml_admission_call_t *call = &res->api->ccxml_calls[i];
            if (call->session.impl && (close_room || call->media_route[0])) {
                send_error_json(res, 409, "CCXML_CALLS_ACTIVE",
                                "End active CCXML calls before changing room media routing");
                return 1;
            }
        }
        return 0;
    }
    const int remove = strcmp(type, "remove_participant") == 0;
    if (!issue_media && !read_input && !submit_input && !remove && !publish && !ready &&
        strcmp(type, "set_participant_session_state") != 0) {
        return 0;
    }
    const char *participant_id = json_string_field(root, "participant_id");
    uint32_t generation;
    if (!participant_id || !participant_id[0] ||
        json_uint32_field(root, "call_generation", &generation) != 0 ||
        generation == 0 ||
        json_number(json_object_get(root, "call_generation")) != (double)generation) {
        send_error_json(res, 400, "INVALID_REQUEST",
                        "participant_id and a positive integer call_generation are required");
        return 1;
    }
    const json_value_t *identity = json_object_get(root, "interaction_id");
    if (!identity || json_type(identity) != JSON_STRING ||
        !turbo_media_interaction_id_valid(json_string(identity), json_string_len(identity))) {
        send_error_json(res, 400, "INVALID_REQUEST", "A valid interaction_id is required");
        return 1;
    }
    ccxml_admission_call_t *call = find_ccxml_call(res->api, participant_id);
    turbo_room_participant_summary_t participant;
    if (!call || call->generation != generation ||
        strcmp(call->interaction.id, json_string(identity)) != 0) {
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            if (res->api->failed_records[i].generation == generation &&
                !strcmp(res->api->failed_records[i].participant, participant_id) &&
                !strcmp(res->api->failed_records[i].interaction, json_string(identity))) {
                send_error_json(res, 503, "CCXML_CALL_FAILED", "Call record persistence failed");
                return 1;
            }
        }
        send_error_json(res, 409, "CCXML_CALL_STALE", "Call generation is no longer active");
        return 1;
    }
    if (turbo_room_service_get_participant_summary(
            service, room_id, participant_id, &participant) != 0 ||
        participant.call_generation != generation) {
        if (finish_detached_call(res, call, remove)) {
            send_error_json(res, 409, "CCXML_CALL_STALE", "Call generation is no longer active");
        }
        return 1;
    }
    const uint64_t now = monotonic_ms();
    expire_unclaimed_prompt(call, now);
    if (expire_handoff(res->api, call, now) != 0) {
        send_error_json(res, 503, "AGENT_RELEASE_FAILED", "Could not release the seat");
        return 1;
    }
    if (publish || ready) {
        if (!matches_handoff(call, root))
            send_error_json(res, 409, "AGENT_OFFER_STALE", "No matching live offer");
        else acknowledge_handoff(res, call, false, ready);
        return 1;
    }
    if (call->handoff.state != HANDOFF_NONE && (read_input || issue_media || submit_input)) {
        if (call->phase != CCXML_CALL_CONNECTED)
            send_error_json(res, 409, "CCXML_CALL_ENDING", "Call is ending");
        else if (read_input) send_handoff_status(res, call, false, false, false);
        else send_error_json(res, 409, "CALL_INPUT_STALE", "The IVR leg has ended");
        return 1;
    }
    if (issue_media) {
        issue_ccxml_call_media_grant(res, room_id, call);
        return 1;
    }
    if (read_input || submit_input) {
        if (!call->voice || call->phase != CCXML_CALL_CONNECTED) {
            send_error_json(res, 409, "CALL_INPUT_UNAVAILABLE", "No connected VoiceXML dialog");
            return 1;
        }
        vxml_status input_status = VXML_OK;
        if (submit_input) {
            uint32_t input_generation;
            const char *digit = json_string_field(root, "digit");
            if (!digit || strlen(digit) != 1u || !strchr("0123456789*#", digit[0]) ||
                json_uint32_field(root, "input_generation", &input_generation) != 0 ||
                !input_generation || json_number(json_object_get(root, "input_generation")) !=
                                     (double)input_generation) {
                send_error_json(res, 400, "INVALID_REQUEST", "A DTMF digit and positive input_generation are required");
                return 1;
            }
            input_status = room_voice_dialog_submit_digit(call->voice, input_generation, digit[0]);
            if (input_status == VXML_INVALID_STATE) {
                send_error_json(res, 409, "CALL_INPUT_STALE", "Input generation is no longer active");
                return 1;
            }
        }
        const ccxml_status progress = progress_ccxml_voice_dialog(res->api, call);
        if (progress != CCXML_OK || call->decision == CCXML_CALL_DISCONNECT ||
            ccxml_session_is_terminated(&call->session)) {
            return finish_ccxml_room_call(res, service, room_id, call, progress);
        }
        if (input_status != VXML_OK) {
            send_error_json(res, 503, "CALL_INPUT_FAILED", "VoiceXML input processing failed");
            return 1;
        }
        if (call->handoff.state != HANDOFF_NONE) {
            send_handoff_status(res, call, false, false, false);
            return 1;
        }
        if (speech && (!call->interaction.channel || !strcmp(call->interaction.channel, "rtc")) &&
            room_voice_dialog_input_generation(call->voice)) {
            send_speech_menu(res, call->voice);
            return 1;
        }
        char response[96];
        const int length = fmt(response, sizeof(response), "{{\"ok\":true,\"input_generation\":{}}}",
                               room_voice_dialog_input_generation(call->voice));
        if (length <= 0 || (size_t)length >= sizeof(response)) {
            send_error_json(res, 500, "INTERNAL_ERROR", "Input state unavailable");
        } else {
            set_header(res, "Cache-Control", "no-store");
            send_json(res, 200, response);
        }
        return 1;
    }
    if (remove || call->phase == CCXML_CALL_ENDING) {
        return finish_ccxml_room_call(res, service, room_id, call, CCXML_OK);
    }
    const turbo_participant_session_state_t state =
        parse_session_state(json_string_field(root, "session_state"));
    if (state == TURBO_PARTICIPANT_SESSION_FAILED ||
        state == TURBO_PARTICIPANT_SESSION_CLOSED) {
        return finish_ccxml_room_call(res, service, room_id, call, CCXML_OK);
    }
    if (state == TURBO_PARTICIPANT_SESSION_CONNECTED &&
        room_service_app_server_get_config(res->api->server)->ccxml_prompt_worker_tenant &&
        !call->caller_grant_issued) {
        send_error_json(res, 409, "CALL_MEDIA_NOT_READY", "Issue the linked WHEP grant first");
        return 1;
    }
    if (room_service_set_session_state_for_call(
            service, room_id, participant_id, generation, state) != 0) {
        send_error_json(res, 400, "COMMAND_FAILED", "Invalid RoomService session state");
        return 1;
    }
    if (state == TURBO_PARTICIPANT_SESSION_CONNECTED &&
        call->phase == CCXML_CALL_ACCEPTED) {
        call->phase = CCXML_CALL_CONNECTED;
        call->prompt.deadline_ms = 0;
        ccxml_status status = dispatch_ccxml_call(call, "connection.connected");
        if (status == CCXML_OK && call->decision != CCXML_CALL_DISCONNECT &&
            !ccxml_session_is_terminated(&call->session)) {
            status = progress_ccxml_voice_dialog(res->api, call);
        }
        if (status != CCXML_OK || call->decision == CCXML_CALL_DISCONNECT ||
            ccxml_session_is_terminated(&call->session)) {
            return finish_ccxml_room_call(res, service, room_id, call, status);
        }
    }
    send_room_ok_json(res, service, room_id);
    return 1;
}

static int handle_ccxml_lifecycle(Res *res, turbo_room_service_t *service,
                                  const char *room_id, const char *type,
                                  const json_value_t *root, bool speech) {
    const int issue_media = strcmp(type, "issue_call_media_grant") == 0;
    const int read_input = strcmp(type, "get_call_input") == 0;
    const int submit_input = strcmp(type, "submit_call_dtmf") == 0;
    if (!has_ccxml_admission(res->api, room_id)) {
        if (issue_media || read_input || submit_input || strcmp(type, "call_media_published") == 0 ||
            strcmp(type, "call_media_ready") == 0) {
            send_error_json(res, 409, "CCXML_ADMISSION_REQUIRED", "Call command requires a managed room");
            return 1;
        }
        return 0;
    }
    sync_mutex_lock(&res->api->ccxml_mutex);
    const int handled = handle_ccxml_lifecycle_locked(res, service, room_id, type, root, speech);
    sync_mutex_unlock(&res->api->ccxml_mutex);
    return handled;
}
#endif

static void handle_command(Req *req, Res *res) {
    turbo_room_service_t *service;
    json_value_t *root = NULL;
    const char *type;
    const char *room_id;
    const char *auth_participant_id;
    const char *required_scope;
    const room_service_app_config_t *app_config;
    room_service_command_access_t access;
    int rc = -1;
    const char *warning_code = NULL;
    const char *warning_message = NULL;

    if (!g_room_service_server) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service not initialized");
        return;
    }
    if (!req->body || req->body_len == 0) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing request body");
        return;
    }

    service = room_service_app_server_get_service(g_room_service_server);
    if (!service) {
        send_error_json(res, 500, "SERVER_NOT_READY", "room service unavailable");
        return;
    }

    if (((root = json_parse((const char *)((const uint8_t *)req->body), req->body_len)) ? 0 : -1) != 0 ||
        !root || json_type(root) != JSON_OBJECT) {
        send_error_json(res, 400, "INVALID_JSON", "request body must be a JSON object");
        json_free(root);
        root = NULL;
        return;
    }

    type = json_string_field(root, "type");
    room_id = json_string_field(root, "room_id");
    auth_participant_id = json_string_field(root, "participant_id");
    if (!type) {
        send_error_json(res, 400, "INVALID_REQUEST", "missing command type");
        json_free(root);
        root = NULL;
        return;
    }
    app_config = room_service_app_server_get_config(g_room_service_server);
    access = command_access_for_type(type);
    required_scope =
        access == ROOM_SERVICE_COMMAND_ACCESS_DANGEROUS
            ? ROOM_SERVICE_SCOPE_CONTROL_DANGEROUS
            : ROOM_SERVICE_SCOPE_CONTROL_WRITE;
    bool call_control = false;
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (!strcmp(type, "get_call_operations")) {
        set_header(res, "Cache-Control", "no-store");
        room_customer_totals t;
        if (!request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.ops.read")) {
            send_error_json(res, 403, "OPERATIONS_FORBIDDEN", "Signed operations permission required");
        } else if (!res->api->customers || room_customers_totals(res->api->customers, &t)) {
            send_error_json(res, 503, "OPERATIONS_UNAVAILABLE", "No reliable journal totals available");
        } else {
            char body[512];
            const int n = fmt(body, sizeof(body),
                "{{\"ok\":true,\"calls\":{},\"rtc\":{},\"sip\":{},\"connected\":{},"
                "\"answered\":{},\"abandoned\":{},\"ivr\":{},\"timeout\":{},\"failed\":{},"
                "\"shutdown\":{},\"queue_ms\":{},\"talk_ms\":{},\"tickets_open\":{},\"tickets_resolved\":{}}}",
                t.calls, t.calls - t.sip, t.sip, t.connected, t.answered, t.abandoned,
                t.ivr, t.timeout, t.failed, t.shutdown, t.queue_ms, t.talk_ms, t.tickets_open, t.tickets_resolved);
            if (n <= 0 || (size_t)n >= sizeof(body))
                send_error_json(res, 500, "INTERNAL_ERROR", "Cannot encode operations totals");
            else send_json(res, 200, body);
        }
        json_free(root);
        return;
    }
    if (strncmp(type, "agent_", sizeof("agent_") - 1u) == 0) {
        set_header(res, "Cache-Control", "no-store");
        if (!app_config->ccxml_route_count ||
            !request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.call.agent")) {
            send_error_json(res, 401, "UNAUTHORIZED", "Signed seat token required");
        } else {
            agent_queues_t eligible = {0};
            for (int i = 0; i < app_config->ccxml_route_count; ++i) {
                const room_service_ccxml_route_t *route = &app_config->ccxml_routes[i];
                char scope[sizeof("room.skill.") + TURBO_CALL_CENTER_QUEUE_ID_MAX];
                const int n = fmt(scope, sizeof(scope), "room.skill.{}", route->skill);
                if (n <= 0 || (size_t)n >= sizeof(scope)) {
                    send_error_json(res, 500, "AGENT_SCOPE_FAILED", "Could not form skill scope");
                    json_free(root);
                    return;
                }
                if (request_has_call_scope(req, res->api, room_id, auth_participant_id, scope)) {
                    eligible.queues[eligible.count++] = route->queue;
                    eligible.routes |= UINT32_C(1) << i;
                }
            }
            if (!eligible.count) {
                send_error_json(res, 403, "AGENT_SKILL_REQUIRED", "Signed queue skill required");
                json_free(root);
                return;
            }
            const bool writing = !strcmp(type, "agent_set_ticket");
            const bool ticket_access = res->api->customers &&
                (writing || (!strcmp(type, "agent_status") && json_get_bool(root, "include_ticket", false))) &&
                request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.ticket.write");
            if (writing && !ticket_access) {
                send_error_json(res, 403, "TICKET_FORBIDDEN", "Ticket permission and call records required");
                json_free(root);
                return;
            }
            const bool with_customer = res->api->customers && !strcmp(type, "agent_status") &&
                json_get_bool(root, "include_customer", false) &&
                request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.customer.read");
            sync_mutex_lock(&res->api->ccxml_mutex);
            agent_command_locked(res, service, auth_participant_id, type, root, with_customer,
                                 ticket_access, &eligible);
            sync_mutex_unlock(&res->api->ccxml_mutex);
        }
        json_free(root);
        return;
    }
    call_control = is_call_control_command(type, root) &&
                   request_has_call_scope(req, res->api, room_id, auth_participant_id,
                                          ROOM_SERVICE_SCOPE_CALL_CONTROL);
#endif
    if (command_requires_control_auth(type) &&
        !call_control &&
        !request_has_control_auth(req, app_config, required_scope, room_id,
                                  auth_participant_id)) {
        set_header(res, "WWW-Authenticate", "Bearer");
        send_error_json(res, 401, "UNAUTHORIZED", "control token required");
        json_free(root);
        root = NULL;
        return;
    }
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (!strcmp(type, "start_recording") && room_service_call_room_protected(service, room_id)) {
        send_error_json(res, 403, "CALL_RECORDING_FORBIDDEN", "Whole-room recording is disabled for calls");
        json_free(root);
        return;
    }
    const char *queue = json_string_field(root, "queue_id");
    if (queue && managed_queue(app_config, queue)) {
        send_error_json(res, 403, "CCXML_ADMISSION_REQUIRED", "The IVR queue is managed by call control");
        json_free(root);
        return;
    }
    if ((strcmp(type, "add_participant") == 0 &&
         has_ccxml_admission(res->api, room_id)) ||
        (strcmp(type, "route_call_center_queue") == 0 &&
         has_ccxml_admission(res->api, json_string_field(root, "route_room_id")))) {
        send_error_json(res, 403, "CCXML_ADMISSION_REQUIRED",
                        "Use the authenticated join route for this room");
        json_free(root);
        return;
    }
    const bool speech = call_control && !strcmp(type, "get_call_input") &&
        json_get_bool(root, "include_speech", false) &&
        request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.call.speech") &&
        !request_has_call_scope(req, res->api, room_id, auth_participant_id, "room.call.sip");
    if (handle_ccxml_lifecycle(res, service, room_id, type, root, speech)) {
        json_free(root);
        return;
    }
#endif

    if (strcmp(type, "enqueue_call_center_queue") == 0) {
        turbo_call_center_queue_entry_config_t config;
        int depth = 0;
        char payload[128];

        memset(&config, 0, sizeof(config));
        config.queue_id = json_string_field(root, "queue_id");
        config.side = parse_call_center_queue_side(json_string_field(root, "side"));
        config.entry_id = json_string_field(root, "entry_id");
        config.endpoint_id = json_string_field(root, "endpoint_id");
        config.priority = json_get_int(root, "priority", 0);

        if (!config.queue_id || config.side == 0 || !config.entry_id ||
            !config.endpoint_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue entry payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = turbo_room_service_enqueue_call_center_queue_entry(service, &config);
        if (rc == 0) {
            (void)turbo_room_service_get_call_center_queue_depth(
                service, config.queue_id, config.side, &depth);
            snprintf(payload, sizeof(payload), "{\"ok\":true,\"queue_depth\":%d}",
                     depth);
            send_json(res, 200, payload);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "remove_call_center_queue_entry") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        turbo_call_center_queue_side_t side =
            parse_call_center_queue_side(json_string_field(root, "side"));
        const char *entry_id = json_string_field(root, "entry_id");

        if (!queue_id || side == 0 || !entry_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue remove payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = turbo_room_service_remove_call_center_queue_entry(service, queue_id, side,
                                                               entry_id);
        if (rc == 0) {
            send_json(res, 200, "{\"ok\":true}");
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "peek_call_center_queue") == 0 ||
               strcmp(type, "pop_call_center_queue") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        turbo_call_center_queue_side_t side =
            parse_call_center_queue_side(json_string_field(root, "side"));
        turbo_call_center_queue_entry_summary_t summary;
        char *json = NULL;

        if (!queue_id || side == 0) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue lookup payload");
            json_free(root);
            root = NULL;
            return;
        }

        memset(&summary, 0, sizeof(summary));
        if (strcmp(type, "pop_call_center_queue") == 0) {
            rc = turbo_room_service_pop_call_center_queue_entry(service, queue_id, side,
                                                                &summary);
        } else {
            rc = turbo_room_service_peek_call_center_queue_entry(service, queue_id, side,
                                                                 &summary);
        }
        if (rc != 0) {
            send_error_json(res, 404, "QUEUE_ENTRY_NOT_FOUND",
                            "call-center queue entry not found");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_queue_entry_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center queue entry unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "queue_entry", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "match_call_center_queue") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        turbo_call_center_queue_match_summary_t summary;
        char *json;

        if (!queue_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue match payload");
            json_free(root);
            root = NULL;
            return;
        }

        memset(&summary, 0, sizeof(summary));
        rc = turbo_room_service_match_call_center_queue(service, queue_id, &summary);
        if (rc == 0) {
            json = call_center_queue_match_summary_json(&summary);
            if (!json) {
                send_error_json(res, 500, "INTERNAL_ERROR",
                                "call-center queue match unavailable");
                json_free(root);
                root = NULL;
                return;
            }
            send_entity_ok_json(res, "call_center_match", json);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "claim_call_center_queue") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        turbo_call_center_queue_match_summary_t summary;
        char *json;

        if (!queue_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue claim payload");
            json_free(root);
            root = NULL;
            return;
        }

        memset(&summary, 0, sizeof(summary));
        rc = turbo_room_service_claim_call_center_queue_match(service, queue_id,
                                                              &summary);
        if (rc == 0) {
            json = call_center_queue_match_summary_json(&summary);
            if (!json) {
                send_error_json(res, 500, "INTERNAL_ERROR",
                                "call-center queue claim unavailable");
                json_free(root);
                root = NULL;
                return;
            }
            send_entity_ok_json(res, "call_center_match", json);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "complete_call_center_queue_match") == 0 ||
               strcmp(type, "rollback_call_center_queue_match") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        const char *caller_entry_id = json_string_field(root, "caller_entry_id");
        const char *callee_entry_id = json_string_field(root, "callee_entry_id");

        if (!queue_id || !caller_entry_id || !callee_entry_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue claim state payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (strcmp(type, "complete_call_center_queue_match") == 0) {
            rc = turbo_room_service_complete_call_center_queue_match(
                service, queue_id, caller_entry_id, callee_entry_id);
        } else {
            rc = turbo_room_service_rollback_call_center_queue_match(
                service, queue_id, caller_entry_id, callee_entry_id);
        }
        if (rc == 0) {
            send_json(res, 200, "{\"ok\":true}");
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "recover_call_center_queue_claims") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        int lease_ms = json_get_int(root, "lease_ms", 30000);
        int recovered = 0;
        char payload[128];

        if (!queue_id || lease_ms < 0) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue recovery payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = turbo_room_service_recover_stale_call_center_queue_claims(
            service, queue_id, (uint64_t)lease_ms, &recovered);
        if (rc == 0) {
            snprintf(payload, sizeof(payload), "{\"ok\":true,\"recovered\":%d}",
                     recovered);
            send_json(res, 200, payload);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "set_call_center_agent_state") == 0) {
        const char *endpoint_id = json_string_field(root, "endpoint_id");
        turbo_call_center_agent_state_t state =
            parse_call_center_agent_state(json_string_field(root, "state"));
        turbo_call_center_agent_state_summary_t summary;
        char *json;

        if (!endpoint_id || !state) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center agent state payload");
            json_free(root);
            root = NULL;
            return;
        }

        const int update = turbo_room_service_set_call_center_agent_state(service, endpoint_id, state);
        if (update == TURBO_CALL_CENTER_AGENT_MANAGED) {
            send_error_json(res, 409, "AGENT_STATE_MANAGED", "The signed desk owns this seat");
            json_free(root);
            return;
        }
        if (update != 0 || turbo_room_service_get_call_center_agent_state(
                service, endpoint_id, &summary) != 0) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center agent state unavailable");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_agent_state_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center agent state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "call_center_agent_state", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_call_center_agent_state") == 0) {
        const char *endpoint_id = json_string_field(root, "endpoint_id");
        turbo_call_center_agent_state_summary_t summary;
        char *json;

        if (!endpoint_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center agent state lookup payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (turbo_room_service_get_call_center_agent_state(service, endpoint_id,
                                                           &summary) != 0) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center agent state unavailable");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_agent_state_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center agent state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "call_center_agent_state", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_call_center_room") == 0) {
        turbo_call_center_room_summary_t summary;
        char *json;

        if (!room_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center room lookup payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (turbo_room_service_get_call_center_room_summary(service, room_id,
                                                            &summary) != 0) {
            send_error_json(res, 404, "CALL_CENTER_ROOM_NOT_FOUND",
                            "call-center room state not found");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_room_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center room state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "call_center_room", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_call_center_events") == 0) {
        int64_t after_sequence = (int64_t)json_get_int(root, "after_sequence", 0);
        int limit = json_get_int(root, "limit", 32);
        char *json;

        if (!room_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center event lookup payload");
            json_free(root);
            root = NULL;
            return;
        }
        if (limit <= 0) {
            limit = 32;
        }
        if (limit > 64) {
            limit = 64;
        }

        json = call_center_events_json(g_room_service_server, room_id, after_sequence,
                                       limit);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center events unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "call_center_events", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "set_call_center_consult_agent") == 0) {
        const char *consult_agent_participant_id =
            json_string_field(root, "consult_agent_participant_id");
        turbo_call_center_supervisor_mode_t supervisor_mode =
            TURBO_CALL_CENTER_SUPERVISOR_NONE;
        turbo_call_center_room_summary_t summary;
        char *json;

        if (!room_id || !consult_agent_participant_id ||
            !consult_agent_participant_id[0]) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center consult payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (turbo_room_service_set_call_center_consult_agent(
                service, room_id, consult_agent_participant_id) != 0 ||
            current_call_center_supervisor_mode(g_room_service_server, room_id,
                                               &supervisor_mode) != 0 ||
            turbo_room_service_reconcile_call_center_subscriptions(
                service, room_id, supervisor_mode) != 0 ||
            turbo_room_service_get_call_center_room_summary(service, room_id,
                                                            &summary) != 0) {
            send_error_json(res, 400, "COMMAND_FAILED",
                            "call-center consult failed");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_room_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center room state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        record_call_center_event_if_room(g_room_service_server, service, room_id,
                                         "consult_started",
                                         consult_agent_participant_id,
                                         summary.agent_participant_id,
                                         summary.state == TURBO_CALL_CENTER_ROOM_ACTIVE
                                             ? "active"
                                             : call_center_room_state_name(summary.state),
                                         "consult");
        send_entity_ok_json(res, "call_center_room", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "complete_call_center_transfer") == 0) {
        turbo_call_center_agent_state_t released_agent_state =
            parse_call_center_agent_state(json_string_field(root, "released_agent_state"));
        turbo_call_center_supervisor_mode_t supervisor_mode =
            TURBO_CALL_CENTER_SUPERVISOR_NONE;
        turbo_call_center_room_summary_t summary;
        char *json;

        if (!room_id || !released_agent_state) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center transfer payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (turbo_room_service_complete_call_center_transfer(
                service, room_id, released_agent_state) != 0 ||
            current_call_center_supervisor_mode(g_room_service_server, room_id,
                                               &supervisor_mode) != 0 ||
            turbo_room_service_reconcile_call_center_subscriptions(
                service, room_id, supervisor_mode) != 0 ||
            turbo_room_service_get_call_center_room_summary(service, room_id,
                                                            &summary) != 0) {
            send_error_json(res, 400, "COMMAND_FAILED",
                            "call-center transfer failed");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_room_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center room state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        record_call_center_event_if_room(g_room_service_server, service, room_id,
                                         "transfer_completed",
                                         summary.agent_participant_id,
                                         "",
                                         call_center_room_state_name(summary.state),
                                         call_center_agent_state_name(released_agent_state));
        send_entity_ok_json(res, "call_center_room", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "finalize_call_center_room") == 0) {
        turbo_call_center_room_state_t state =
            parse_call_center_room_state(json_string_field(root, "state"));
        turbo_call_center_agent_state_t agent_state =
            parse_call_center_agent_state(json_string_field(root, "agent_state"));
        const char *disposition_code = json_string_field(root, "disposition_code");
        turbo_call_center_room_summary_t summary;
        char *json;

        if (!room_id || !state || !agent_state) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center room finalize payload");
            json_free(root);
            root = NULL;
            return;
        }

        if (turbo_room_service_finalize_call_center_room(
                service, room_id, state, disposition_code, agent_state) != 0 ||
            turbo_room_service_get_call_center_room_summary(service, room_id,
                                                            &summary) != 0) {
            send_error_json(res, 400, "COMMAND_FAILED",
                            "call-center room finalize failed");
            json_free(root);
            root = NULL;
            return;
        }

        json = call_center_room_summary_json(&summary);
        if (!json) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center room state unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        record_call_center_event_if_room(g_room_service_server, service, room_id,
                                         "room_finalized",
                                         summary.agent_participant_id,
                                         summary.customer_participant_id,
                                         call_center_room_state_name(state),
                                         disposition_code ? disposition_code : "");
        send_entity_ok_json(res, "call_center_room", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_call_center_queue_depth") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        const char *side_text = json_string_field(root, "side");
        turbo_call_center_queue_side_t side = parse_call_center_queue_side(side_text);
        int caller_depth = 0;
        int callee_depth = 0;
        char payload[160];

        if (!queue_id || (side_text && side == 0)) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center queue depth payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = 0;
        if (side == 0 || side == TURBO_CALL_CENTER_QUEUE_CALLER) {
            if (turbo_room_service_get_call_center_queue_depth(
                    service, queue_id, TURBO_CALL_CENTER_QUEUE_CALLER,
                    &caller_depth) != 0) {
                rc = -1;
            }
        }
        if (side == 0 || side == TURBO_CALL_CENTER_QUEUE_CALLEE) {
            if (turbo_room_service_get_call_center_queue_depth(
                    service, queue_id, TURBO_CALL_CENTER_QUEUE_CALLEE,
                    &callee_depth) != 0) {
                rc = -1;
            }
        }
        if (rc != -1) {
            snprintf(payload, sizeof(payload),
                     "{\"ok\":true,\"caller_depth\":%d,\"callee_depth\":%d}",
                     caller_depth, callee_depth);
            send_json(res, 200, payload);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "route_call_center_queue") == 0) {
        const char *queue_id = json_string_field(root, "queue_id");
        const char *route_room_id = json_string_field(root, "route_room_id");
        const char *created_by = json_string_field(root, "created_by");
        const char *recording_id = json_string_field(root, "recording_id");
        const char *recording_mode = json_string_field(root, "recording_mode");
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
        const char *test_failure_stage_name =
            json_string_field(root, "test_failure_stage");
        room_service_route_test_failure_stage_t test_failure_stage =
            ROOM_SERVICE_ROUTE_TEST_FAILURE_NONE;
#endif
        turbo_call_center_queue_match_summary_t match;
        turbo_room_summary_t existing_room;
        turbo_room_config_t room_config;
        turbo_room_participant_config_t caller_participant;
        turbo_room_participant_config_t callee_participant;
        char *json;
        int route_room_created = 0;

        if (!queue_id || !route_room_id) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center route payload");
            json_free(root);
            root = NULL;
            return;
        }
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
        if (parse_route_test_failure_stage(test_failure_stage_name,
                                           &test_failure_stage) != 0) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "invalid call-center route test failure stage");
            json_free(root);
            root = NULL;
            return;
        }
#endif

        memset(&existing_room, 0, sizeof(existing_room));
        if (turbo_room_service_get_room_summary(service, route_room_id,
                                                &existing_room) == 0) {
            send_error_json(res, 400, "INVALID_REQUEST",
                            "call-center route room already exists");
            json_free(root);
            root = NULL;
            return;
        }

        memset(&match, 0, sizeof(match));
        rc = turbo_room_service_claim_call_center_queue_match(service, queue_id,
                                                              &match);
        if (rc != 0) {
            send_error_json(res, 500, "INTERNAL_ERROR",
                            "call-center route unavailable");
            json_free(root);
            root = NULL;
            return;
        }
        if (!match.matched) {
            char *match_json;

            match_json = call_center_queue_match_summary_json(&match);
            if (!match_json) {
                send_error_json(res, 500, "INTERNAL_ERROR",
                                "call-center route unavailable");
                json_free(root);
                root = NULL;
                return;
            }
            send_entity_ok_json(res, "call_center_route", match_json);
            json_free(root);
            root = NULL;
            return;
        }
        if (strcmp(match.caller.endpoint_id, match.callee.endpoint_id) == 0) {
            (void)turbo_room_service_rollback_call_center_queue_match(
                service, queue_id, match.caller.entry_id, match.callee.entry_id);
            send_error_json(res, 400, "INVALID_REQUEST",
                            "call-center route endpoints must be distinct");
            json_free(root);
            root = NULL;
            return;
        }

        memset(&room_config, 0, sizeof(room_config));
        room_config.room_id = route_room_id;
        room_config.room_type = TURBO_ROOM_TYPE_CALL;
        room_config.created_by = created_by ? created_by : "call_center_router";
        rc = turbo_room_service_create_room(service, &room_config);
        if (rc == 0) {
            route_room_created = 1;
        }
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
        if (rc == 0 &&
            test_failure_stage == ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_ROOM_CREATE) {
            rc = -1;
        }
#endif

        memset(&caller_participant, 0, sizeof(caller_participant));
        caller_participant.participant_id = match.caller.endpoint_id;
        caller_participant.user_id = match.caller.endpoint_id;
        caller_participant.display_name = match.caller.entry_id;
        caller_participant.role = TURBO_PARTICIPANT_ROLE_CUSTOMER;
        if (rc == 0) {
            rc = turbo_room_service_add_participant(service, route_room_id,
                                                    &caller_participant);
        }
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
        if (rc == 0 &&
            test_failure_stage == ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLER_JOIN) {
            rc = -1;
        }
#endif

        memset(&callee_participant, 0, sizeof(callee_participant));
        callee_participant.participant_id = match.callee.endpoint_id;
        callee_participant.user_id = match.callee.endpoint_id;
        callee_participant.display_name = match.callee.entry_id;
        callee_participant.role = TURBO_PARTICIPANT_ROLE_AGENT;
        if (rc == 0) {
            rc = turbo_room_service_add_participant(service, route_room_id,
                                                    &callee_participant);
        }
        if (rc == 0) {
            rc = turbo_room_service_start_call_center_room(
                service, route_room_id, caller_participant.participant_id,
                callee_participant.participant_id);
        }
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
        if (rc == 0 &&
            test_failure_stage == ROOM_SERVICE_ROUTE_TEST_FAILURE_AFTER_CALLEE_JOIN) {
            rc = -1;
        }
#endif
        if (rc == 0 && recording_id && recording_id[0]) {
            rc = turbo_room_service_start_recording(
                service, route_room_id, recording_id,
                recording_mode && recording_mode[0] ? recording_mode : "compliance");
        }

        if (rc != 0) {
            (void)turbo_room_service_rollback_call_center_queue_match(
                service, queue_id, match.caller.entry_id, match.callee.entry_id);
            if (route_room_created) {
                if (turbo_room_service_discard_unassigned_room(service,
                                                               route_room_id) != 0) {
                    (void)turbo_room_service_close_room(service, route_room_id);
                }
            }
        } else {
            json = call_center_route_result_json(route_room_id, &match.caller,
                                                 &match.callee);
            if (!json) {
                (void)turbo_room_service_rollback_call_center_queue_match(
                    service, queue_id, match.caller.entry_id, match.callee.entry_id);
                if (turbo_room_service_discard_unassigned_room(service,
                                                               route_room_id) != 0) {
                    (void)turbo_room_service_close_room(service, route_room_id);
                }
                send_error_json(res, 500, "INTERNAL_ERROR",
                                "call-center route unavailable");
                json_free(root);
                root = NULL;
                return;
            }
            rc = turbo_room_service_complete_call_center_queue_match(
                service, queue_id, match.caller.entry_id, match.callee.entry_id);
            if (rc != 0) {
                free(json);
                (void)turbo_room_service_rollback_call_center_queue_match(
                    service, queue_id, match.caller.entry_id, match.callee.entry_id);
                if (turbo_room_service_discard_unassigned_room(service,
                                                               route_room_id) != 0) {
                    (void)turbo_room_service_close_room(service, route_room_id);
                }
            } else {
                record_call_center_event_if_room(g_room_service_server, service,
                                                 route_room_id, "room_routed",
                                                 match.caller.endpoint_id,
                                                 match.callee.endpoint_id, "active",
                                                 queue_id);
                send_entity_ok_json(res, "call_center_route", json);
                json_free(root);
                root = NULL;
                return;
            }
        }
    } else if (strcmp(type, "create_room") == 0) {
        turbo_room_config_t config;
        memset(&config, 0, sizeof(config));
        config.room_id = room_id;
        config.room_type = parse_room_type(json_string_field(root, "room_type"));
        config.created_by = json_string_field(root, "created_by");
        if (!config.room_id || config.room_type == 0) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid create_room payload");
            json_free(root);
            root = NULL;
            return;
        }
        rc = turbo_room_service_create_room(service, &config);
    } else if (strcmp(type, "assign_sfu_node") == 0) {
        room_service_sfu_replay_stats_t replay_stats;
        const char *node_id = json_string_field(root, "node_id");
        char selected_node_id[TURBO_NODE_ID_MAX];

        memset(&replay_stats, 0, sizeof(replay_stats));
        if (!room_id) {
            send_error_json(res, 400, "INVALID_REQUEST", "missing room_id");
            json_free(root);
            root = NULL;
            return;
        }
        if (!node_id) {
            const room_service_app_config_t *config =
                room_service_app_server_get_config(g_room_service_server);
            turbo_room_summary_t room_summary;
            room_service_app_stats_t app_stats;
            int max_attempts;
            int all_draining = 1;
            int chosen_attached = 0;

            memset(&app_stats, 0, sizeof(app_stats));
            (void)room_service_app_server_get_stats(g_room_service_server,
                                                    &app_stats);
            if (app_stats.sfu_node_count == 0 &&
                (!config || !config->sfu_control_url ||
                 config->sfu_control_url[0] == '\0')) {
                send_error_json(res, 409, "NO_SFU_NODE_AVAILABLE",
                                "no sfu node is registered or configured");
                json_free(root);
                root = NULL;
                return;
            }
            if (turbo_room_service_get_room_summary(service, room_id,
                                                    &room_summary) != 0 ||
                room_summary.status == TURBO_ROOM_STATUS_CLOSED) {
                send_error_json(res, 400, "COMMAND_FAILED",
                                "command execution failed");
                json_free(root);
                root = NULL;
                return;
            }
            max_attempts = app_stats.sfu_node_count > 0 ? app_stats.sfu_node_count : 1;
            for (int attempt = 0; attempt < max_attempts; ++attempt) {
                int attach_rc;
                if (room_service_app_server_choose_sfu_node(
                        g_room_service_server, selected_node_id,
                        sizeof(selected_node_id)) != 0) {
                    send_error_json(res, 409, "NO_SFU_NODE_AVAILABLE",
                                    "no sfu node is registered or configured");
                    json_free(root);
                    root = NULL;
                    return;
                }
                attach_rc = room_service_app_server_sync_attach_room_on_node(
                    g_room_service_server, selected_node_id, room_id);
                if (attach_rc == ROOM_SERVICE_SFU_SYNC_DRAINING) {
                    continue;
                }
                all_draining = 0;
                chosen_attached = (attach_rc == 0);
                node_id = selected_node_id;
                break;
            }
            if (all_draining || !node_id) {
                send_error_json(res, 409, "NO_SFU_NODE_AVAILABLE",
                                "all sfu nodes are draining");
                json_free(root);
                root = NULL;
                return;
            }
            rc = turbo_room_service_assign_sfu_node(service, room_id, node_id);
            if (rc != 0) {
                send_error_json(res, 400, "COMMAND_FAILED",
                                "command execution failed");
                json_free(root);
                root = NULL;
                return;
            }
            {
                int sync_rc = chosen_attached
                                  ? room_service_app_server_sync_replay_room_state_attached(
                                        g_room_service_server, room_id, &replay_stats)
                                  : -1;
                if (sync_rc != 0) {
                    warning_code = "SFU_SYNC_FAILED";
                    warning_message =
                        "room state committed locally; existing runtime was not fully replayed to sfu node";
                } else if (replay_stats.skipped_items > 0) {
                    warning_code = "SFU_SYNC_SKIPPED";
                    warning_message =
                        "room state committed locally; some tracks or subscriptions were skipped during sfu replay because SSRC metadata was incomplete";
                }
                room_service_app_server_record_room_sync(g_room_service_server, room_id, "assign",
                                                         &replay_stats, warning_code,
                                                         warning_message);
                send_room_sync_result_json(res, service, room_id, "sfu_replay_stats",
                                           &replay_stats, warning_code, warning_message);
                json_free(root);
                root = NULL;
                return;
            }
        } else if (!room_service_app_server_has_sfu_node(g_room_service_server, node_id)) {
            const room_service_app_config_t *config =
                room_service_app_server_get_config(g_room_service_server);
            room_service_app_stats_t app_stats;

            memset(&app_stats, 0, sizeof(app_stats));
            (void)room_service_app_server_get_stats(g_room_service_server, &app_stats);
            if (app_stats.sfu_node_count > 0 ||
                !config || !config->sfu_control_url || config->sfu_control_url[0] == '\0') {
                send_error_json(res, 404, "SFU_NODE_NOT_FOUND",
                                "sfu node is not registered");
                json_free(root);
                root = NULL;
                return;
            }
        }
        rc = turbo_room_service_assign_sfu_node(service, room_id, node_id);
        if (rc == 0) {
            int sync_rc = room_service_app_server_sync_replay_room_state(
                g_room_service_server, room_id, &replay_stats);
            if (sync_rc != 0) {
                warning_code = "SFU_SYNC_FAILED";
                warning_message =
                    "room state committed locally; existing runtime was not fully replayed to sfu node";
            } else if (replay_stats.skipped_items > 0) {
                warning_code = "SFU_SYNC_SKIPPED";
                warning_message =
                    "room state committed locally; some tracks or subscriptions were skipped during sfu replay because SSRC metadata was incomplete";
            }
            room_service_app_server_record_room_sync(g_room_service_server, room_id, "assign",
                                                     &replay_stats, warning_code,
                                                     warning_message);
        }
        if (rc == 0) {
            send_room_sync_result_json(res, service, room_id, "sfu_replay_stats",
                                       &replay_stats, warning_code, warning_message);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "resync_room") == 0) {
        turbo_room_summary_t room_summary;
        room_service_sfu_replay_stats_t replay_stats;
        memset(&replay_stats, 0, sizeof(replay_stats));

        if (!room_id ||
            turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0) {
            send_error_json(res, 404, "ROOM_NOT_FOUND", "room not found");
            json_free(root);
            root = NULL;
            return;
        }
        if (room_summary.assigned_sfu_node[0] == '\0') {
            send_error_json(res, 400, "ROOM_UNASSIGNED",
                            "room has no assigned sfu node");
            json_free(root);
            root = NULL;
            return;
        }

        rc = room_service_app_server_sync_resync_room(g_room_service_server, room_id,
                                                      &replay_stats);
        if (rc == 0 && replay_stats.skipped_items > 0) {
            warning_code = "SFU_SYNC_SKIPPED";
            warning_message =
                "room runtime resynced, but some tracks or subscriptions were skipped because SSRC metadata was incomplete";
        }
        if (rc == 0) {
            room_service_app_server_record_room_sync(g_room_service_server, room_id, "resync",
                                                     &replay_stats, warning_code,
                                                     warning_message);
        }
        if (rc == 0) {
            send_room_sync_result_json(res, service, room_id, "sfu_replay_stats",
                                       &replay_stats, warning_code, warning_message);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "add_participant") == 0) {
        json_value_t *participant = json_object_get(root, "participant");
        turbo_room_participant_config_t config;
        memset(&config, 0, sizeof(config));
        if (!participant || json_type(participant) != JSON_OBJECT) {
            send_error_json(res, 400, "INVALID_REQUEST", "missing participant object");
            json_free(root);
            root = NULL;
            return;
        }
        config.participant_id = json_string_field(participant, "participant_id");
        config.user_id = json_string_field(participant, "user_id");
        config.display_name = json_string_field(participant, "display_name");
        config.role = parse_role(json_string_field(participant, "role"));
        if (!room_id || !config.participant_id || config.role == 0) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid participant payload");
            json_free(root);
            root = NULL;
            return;
        }
        rc = turbo_room_service_add_participant(service, room_id, &config);
        if (rc == 0) {
            room_service_conference_policy_apply_result_t call_center_apply_result = {0};

            if (room_service_app_server_sync_add_session(g_room_service_server, room_id,
                                                         config.participant_id) != 0) {
                warning_code = "SFU_SYNC_FAILED";
                warning_message =
                    "participant state committed locally; add_session was not forwarded to sfu node";
            } else {
                sync_derived_receiver_bandwidth_if_needed(service, room_id,
                                                          config.participant_id,
                                                          &warning_code,
                                                          &warning_message);
            }

            if (reconcile_call_center_policy_for_room(g_room_service_server, service, room_id,
                                                      &call_center_apply_result) != 0) {
                if (!warning_code) {
                    warning_code = "POLICY_RECONCILE_FAILED";
                    warning_message =
                        "participant state committed locally; call-center subscriptions were not reconciled";
                }
            } else if (!warning_code && call_center_apply_result.had_warning) {
                warning_code = call_center_apply_result.warning_code;
                warning_message = call_center_apply_result.warning_message;
            }

            if (is_call_center_observer_role(config.role)) {
                record_call_center_event_if_room(g_room_service_server, service, room_id,
                                                 "observer_joined",
                                                 config.participant_id, "",
                                                 participant_role_name(config.role),
                                                 "join");
            }
        }
    } else if (strcmp(type, "remove_participant") == 0) {
        const char *participant_id = json_string_field(root, "participant_id");
        rc = turbo_room_service_remove_participant(service, room_id, participant_id);
        if (rc == 0 &&
            room_service_app_server_sync_remove_session(g_room_service_server, room_id,
                                                        participant_id) != 0) {
            warning_code = "SFU_SYNC_FAILED";
            warning_message =
                "participant state committed locally; remove_session was not forwarded to sfu node";
        }
        if (rc == 0) {
            room_service_conference_policy_apply_result_t call_center_apply_result = {0};

            if (reconcile_call_center_policy_for_room(g_room_service_server, service, room_id,
                                                      &call_center_apply_result) != 0) {
                if (!warning_code) {
                    warning_code = "POLICY_RECONCILE_FAILED";
                    warning_message =
                        "participant state committed locally; call-center subscriptions were not reconciled";
                }
            } else if (!warning_code && call_center_apply_result.had_warning) {
                warning_code = call_center_apply_result.warning_code;
                warning_message = call_center_apply_result.warning_message;
            }
        }
    } else if (strcmp(type, "set_participant_session_state") == 0) {
        rc = turbo_room_service_set_participant_session_state(
            service, room_id,
            json_string_field(root, "participant_id"),
            parse_session_state(json_string_field(root, "session_state")));
    } else if (strcmp(type, "set_participant_bandwidth") == 0) {
        const char *participant_id = json_string_field(root, "participant_id");
        int bandwidth_bps = json_get_int(root, "bandwidth_bps", -1);
        turbo_room_summary_t room_summary;

        rc = turbo_room_service_set_participant_bandwidth(service, room_id, participant_id,
                                                          bandwidth_bps);
        if (rc == 0 &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0' &&
            room_service_app_server_sync_set_receiver_bandwidth(
                g_room_service_server, room_id, participant_id, bandwidth_bps) != 0) {
            warning_code = "SFU_SYNC_FAILED";
            warning_message =
                "participant bandwidth committed locally; set_receiver_bandwidth was not forwarded to sfu node";
        }
    } else if (strcmp(type, "publish_track") == 0) {
        json_value_t *track = json_object_get(root, "track");
        turbo_room_track_config_t config;
        room_service_conference_policy_apply_result_t call_center_apply_result = {0};
        turbo_room_summary_t room_summary;
        turbo_room_track_summary_t track_summary;
        uint32_t layer_ssrcs[3] = {0};
        memset(&config, 0, sizeof(config));
        if (!track || json_type(track) != JSON_OBJECT) {
            send_error_json(res, 400, "INVALID_REQUEST", "missing track object");
            json_free(root);
            root = NULL;
            return;
        }
        config.track_id = json_string_field(track, "track_id");
        config.owner_participant_id = json_string_field(track, "owner_participant_id");
        config.kind = parse_track_kind(json_string_field(track, "kind"));
        config.source = parse_track_source(json_string_field(track, "source"));
        config.codec_name = json_string_field(track, "codec_name");
        config.simulcast_enabled = json_bool_field(track, "simulcast_enabled", 0);
        (void)json_uint32_field(track, "main_ssrc", &config.main_ssrc);
        if (json_uint32_array_field(track, "layer_ssrcs", layer_ssrcs, 3,
                                    &config.layer_count) != 0) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid layer_ssrcs payload");
            json_free(root);
            root = NULL;
            return;
        }
        config.layer_ssrcs = layer_ssrcs;
        if (!room_id || !config.track_id || !config.owner_participant_id ||
            config.kind == 0 || config.source == 0 || !config.codec_name) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid track payload");
            json_free(root);
            root = NULL;
            return;
        }
        rc = turbo_room_service_publish_track(service, room_id, &config);
        if (rc == 0 &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0') {
            if (turbo_room_service_get_track_summary(service, room_id, config.track_id,
                                                     &track_summary) != 0 ||
                track_summary.main_ssrc == 0) {
                warning_code = "SFU_SYNC_SKIPPED";
                warning_message =
                    "track state committed locally; publish_track lacks SSRC metadata for sfu sync";
            } else if (room_service_app_server_sync_register_track(g_room_service_server, room_id,
                                                                   &track_summary) != 0) {
                warning_code = "SFU_SYNC_FAILED";
                warning_message =
                    "track state committed locally; register_published_track was not forwarded to sfu node";
            } else if (room_summary.recording_state == TURBO_ROOM_RECORDING_ACTIVE &&
                       room_summary.recording_id[0] != '\0' &&
                       room_summary.recording_mode[0] != '\0') {
                int recording_started = 0;

                if (room_service_app_server_sync_ensure_recording(
                        g_room_service_server, room_id, room_summary.recording_id,
                        room_summary.recording_mode, &recording_started) != 0) {
                    warning_code = "SFU_SYNC_FAILED";
                    warning_message =
                        "track state committed locally; active recording intent was not reconciled to sfu node";
                }
            }
        }
        if (rc == 0 &&
            reconcile_call_center_policy_for_room(g_room_service_server, service, room_id,
                                                  &call_center_apply_result) != 0) {
            if (!warning_code) {
                warning_code = "POLICY_RECONCILE_FAILED";
                warning_message =
                    "track state committed locally; call-center subscriptions were not reconciled";
            }
        } else if (rc == 0 && !warning_code && call_center_apply_result.had_warning) {
            warning_code = call_center_apply_result.warning_code;
            warning_message = call_center_apply_result.warning_message;
        }
    } else if (strcmp(type, "unpublish_track") == 0) {
        const char *track_id = json_string_field(root, "track_id");
        turbo_room_summary_t room_summary;
        turbo_room_track_summary_t track_summary = {0};
        int have_track_summary = 0;

        if (room_id && track_id &&
            turbo_room_service_get_track_summary(service, room_id, track_id, &track_summary) == 0) {
            have_track_summary = 1;
        }

        rc = turbo_room_service_unpublish_track(service, room_id, track_id);
        if (rc == 0 &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0') {
            if (!have_track_summary || track_summary.main_ssrc == 0) {
                warning_code = "SFU_SYNC_SKIPPED";
                warning_message =
                    "track state committed locally; unpublish_track lacks SSRC metadata for sfu sync";
            } else if (room_service_app_server_sync_unregister_track(g_room_service_server, room_id,
                                                                     track_id) != 0) {
                warning_code = "SFU_SYNC_FAILED";
                warning_message =
                    "track state committed locally; unregister_published_track was not forwarded to sfu node";
            }
        }
    } else if (strcmp(type, "set_track_muted") == 0) {
        const char *track_id = json_string_field(root, "track_id");
        int muted = json_bool_field(root, "muted", 0);
        turbo_room_summary_t room_summary;
        turbo_room_track_summary_t track_summary;

        rc = turbo_room_service_set_track_muted(service, room_id, track_id, muted);
        if (rc == 0 && track_id &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0') {
            if (turbo_room_service_get_track_summary(service, room_id, track_id,
                                                     &track_summary) != 0 ||
                track_summary.main_ssrc == 0) {
                warning_code = "SFU_SYNC_SKIPPED";
                warning_message =
                    "track mute state committed locally; track lacks SSRC metadata for sfu sync";
            } else {
                for (int i = 0; i < room_summary.subscription_count; ++i) {
                    turbo_room_subscription_summary_t subscription_summary;
                    if (turbo_room_service_get_subscription_summary_at(
                            service, room_id, i, &subscription_summary) != 0 ||
                        strcmp(subscription_summary.track_id, track_id) != 0) {
                        continue;
                    }
                    if (muted) {
                        subscription_summary.muted = 1;
                    }
                    if (room_service_app_server_sync_apply_track_subscription(
                            g_room_service_server, room_id, &subscription_summary) != 0) {
                        warning_code = "SFU_SYNC_FAILED";
                        warning_message =
                            "track mute state committed locally; subscription mute was not forwarded to sfu node";
                    }
                }
            }
        }
    } else if (strcmp(type, "set_subscription") == 0) {
        json_value_t *subscription = json_object_get(root, "subscription");
        turbo_room_subscription_config_t config;
        memset(&config, 0, sizeof(config));
        if (!subscription || json_type(subscription) != JSON_OBJECT) {
            send_error_json(res, 400, "INVALID_REQUEST", "missing subscription object");
            json_free(root);
            root = NULL;
            return;
        }
        config.subscriber_participant_id =
            json_string_field(subscription, "subscriber_participant_id");
        config.track_id = json_string_field(subscription, "track_id");
        config.enabled = json_bool_field(subscription, "enabled", 1);
        config.priority = json_get_int(subscription, "priority", 0);
        config.preferred_layer =
            parse_video_layer(json_string_field(subscription, "preferred_layer"));
        config.target_layer =
            parse_video_layer(json_string_field(subscription, "target_layer"));
        config.muted = json_bool_field(subscription, "muted", 0);
        config.policy_source = json_string_field(subscription, "policy_source");
        if (!room_id || !config.subscriber_participant_id || !config.track_id) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid subscription payload");
            json_free(root);
            root = NULL;
            return;
        }
        rc = turbo_room_service_set_subscription(service, room_id, &config);
        if (rc == 0) {
            sync_track_subscription_if_needed(service, room_id,
                                              config.subscriber_participant_id,
                                              config.track_id, &warning_code,
                                              &warning_message);
            sync_derived_receiver_bandwidth_if_needed(service, room_id,
                                                      config.subscriber_participant_id,
                                                      &warning_code, &warning_message);
        }
    } else if (strcmp(type, "remove_subscription") == 0) {
        const char *subscriber_participant_id = json_string_field(root, "subscriber_participant_id");
        const char *track_id = json_string_field(root, "track_id");
        rc = turbo_room_service_remove_subscription(
            service, room_id, subscriber_participant_id, track_id);
        if (rc == 0 && subscriber_participant_id) {
            sync_track_subscription_if_needed(service, room_id, subscriber_participant_id,
                                              track_id, &warning_code, &warning_message);
            sync_derived_receiver_bandwidth_if_needed(service, room_id,
                                                      subscriber_participant_id,
                                                      &warning_code, &warning_message);
        }
    } else if (strcmp(type, "set_layout_mode") == 0) {
        const char *layout_mode = json_string_field(root, "layout_mode");
        room_service_conference_policy_apply_result_t apply_result;
        memset(&apply_result, 0, sizeof(apply_result));

        if (!room_id || !layout_mode) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid conference policy payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = room_service_app_server_set_conference_layout_mode(
            g_room_service_server, room_id, layout_mode);
        if (rc == 0) {
            rc = room_service_app_server_apply_conference_policy(
                g_room_service_server, room_id, &apply_result);
        }
        if (rc == 0) {
            send_conference_policy_result_json(res, g_room_service_server, service, room_id,
                                               &apply_result);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "set_active_speaker") == 0) {
        room_service_conference_policy_apply_result_t apply_result;
        memset(&apply_result, 0, sizeof(apply_result));

        rc = room_service_app_server_set_conference_active_speaker(
            g_room_service_server, room_id, json_string_field(root, "participant_id"));
        if (rc == 0) {
            rc = room_service_app_server_apply_conference_policy(
                g_room_service_server, room_id, &apply_result);
        }
        if (rc == 0) {
            send_conference_policy_result_json(res, g_room_service_server, service, room_id,
                                               &apply_result);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "set_pin") == 0 ||
               strcmp(type, "pin_participant") == 0 ||
               strcmp(type, "clear_pin") == 0) {
        room_service_conference_policy_apply_result_t apply_result;
        const char *participant_id = NULL;
        memset(&apply_result, 0, sizeof(apply_result));

        if (strcmp(type, "clear_pin") != 0) {
            participant_id = json_string_field(root, "participant_id");
        }
        rc = room_service_app_server_set_conference_pin(
            g_room_service_server, room_id, participant_id);
        if (rc == 0) {
            rc = room_service_app_server_apply_conference_policy(
                g_room_service_server, room_id, &apply_result);
        }
        if (rc == 0) {
            send_conference_policy_result_json(res, g_room_service_server, service, room_id,
                                               &apply_result);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "apply_conference_policy") == 0) {
        room_service_conference_policy_apply_result_t apply_result;
        memset(&apply_result, 0, sizeof(apply_result));

        rc = room_service_app_server_apply_conference_policy(g_room_service_server, room_id,
                                                             &apply_result);
        if (rc == 0) {
            send_conference_policy_result_json(res, g_room_service_server, service, room_id,
                                               &apply_result);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "apply_call_center_policy") == 0) {
        const char *supervisor_mode_text = json_string_field(root, "supervisor_mode");
        turbo_call_center_supervisor_mode_t supervisor_mode =
            parse_call_center_supervisor_mode(supervisor_mode_text);
        room_service_conference_policy_apply_result_t apply_result;
        memset(&apply_result, 0, sizeof(apply_result));

        if (!room_id || supervisor_mode < TURBO_CALL_CENTER_SUPERVISOR_NONE) {
            send_error_json(res, 400, "INVALID_REQUEST", "invalid call-center policy payload");
            json_free(root);
            root = NULL;
            return;
        }

        rc = room_service_app_server_apply_call_center_policy(
            g_room_service_server, room_id, supervisor_mode, &apply_result);
        if (rc == 0) {
            record_call_center_event_if_room(g_room_service_server, service, room_id,
                                             "policy_applied", "", "",
                                             supervisor_mode_text ? supervisor_mode_text
                                                                  : "none",
                                             "supervisor_mode");
            send_call_center_policy_result_json(
                res, service, room_id,
                supervisor_mode_text ? supervisor_mode_text : "none",
                &apply_result);
            json_free(root);
            root = NULL;
            return;
        }
    } else if (strcmp(type, "get_participant") == 0) {
        char *json = participant_summary_json(service, room_id,
                                              json_string_field(root, "participant_id"), NULL);
        if (!json) {
            send_error_json(res, 404, "PARTICIPANT_NOT_FOUND", "participant not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "participant", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_participant_bandwidth_diagnostic") == 0) {
        char *json = participant_bandwidth_diagnostic_json(
            g_room_service_server, service, room_id,
            json_string_field(root, "participant_id"), NULL);
        if (!json) {
            send_error_json(res, 404, "PARTICIPANT_NOT_FOUND",
                            "participant bandwidth diagnostic not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "participant_bandwidth_diagnostic", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_room_diagnostic") == 0) {
        char *json = room_diagnostic_json(g_room_service_server, service, room_id);
        if (!json) {
            send_error_json(res, 404, "ROOM_NOT_FOUND", "room diagnostic not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "room_diagnostic", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_room_state") == 0) {
        char *json = room_state_json(g_room_service_server, service, room_id);
        if (!json) {
            send_error_json(res, 404, "ROOM_NOT_FOUND", "room state not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "room_state", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_room_sync_diagnostic") == 0) {
        char *json = room_sync_view_json(g_room_service_server, service, room_id);
        if (!json) {
            send_error_json(res, 404, "ROOM_NOT_FOUND", "room sync diagnostic not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "room_sync_diagnostic", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_track") == 0) {
        char *json = track_summary_json(service, room_id,
                                        json_string_field(root, "track_id"));
        if (!json) {
            send_error_json(res, 404, "TRACK_NOT_FOUND", "track not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "track", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_subscription") == 0) {
        char *json = subscription_summary_json(
            service, room_id,
            json_string_field(root, "subscriber_participant_id"),
            json_string_field(root, "track_id"));
        if (!json) {
            send_error_json(res, 404, "SUBSCRIPTION_NOT_FOUND", "subscription not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "subscription", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_subscription_diagnostic") == 0) {
        char *json = subscription_diagnostic_json(
            g_room_service_server, service, room_id,
            json_string_field(root, "subscriber_participant_id"),
            json_string_field(root, "track_id"), NULL);
        if (!json) {
            send_error_json(res, 404, "SUBSCRIPTION_NOT_FOUND",
                            "subscription diagnostic not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "subscription_diagnostic", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "get_conference_policy") == 0) {
        char *json = conference_policy_json(g_room_service_server, room_id);
        if (!json) {
            send_error_json(res, 404, "ROOM_NOT_FOUND", "conference policy not found");
            json_free(root);
            root = NULL;
            return;
        }
        send_entity_ok_json(res, "conference_policy", json);
        json_free(root);
        root = NULL;
        return;
    } else if (strcmp(type, "start_recording") == 0) {
        turbo_room_summary_t room_summary;
        rc = turbo_room_service_start_recording(service, room_id,
                                                json_string_field(root, "recording_id"),
                                                json_string_field(root, "mode"));
        if (rc == 0 &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0' &&
            room_service_app_server_sync_start_recording(
                g_room_service_server, room_id, room_summary.recording_id,
                room_summary.recording_mode) != 0) {
            warning_code = "SFU_SYNC_FAILED";
            warning_message =
                "recording state committed locally; start_recording was not forwarded to sfu node";
        }
    } else if (strcmp(type, "stop_recording") == 0) {
        turbo_room_summary_t room_summary;
        rc = turbo_room_service_stop_recording(service, room_id);
        if (rc == 0 &&
            turbo_room_service_get_room_summary(service, room_id, &room_summary) == 0 &&
            room_summary.assigned_sfu_node[0] != '\0' &&
            room_service_app_server_sync_stop_recording(g_room_service_server, room_id) != 0) {
            warning_code = "SFU_SYNC_FAILED";
            warning_message =
                "recording state committed locally; stop_recording was not forwarded to sfu node";
        }
    } else if (strcmp(type, "close_room") == 0) {
        rc = turbo_room_service_close_room(service, room_id);
        if (rc == 0 &&
            room_service_app_server_sync_force_close_room(g_room_service_server, room_id) != 0) {
            warning_code = "SFU_SYNC_FAILED";
            warning_message =
                "room state committed locally; force_close_room was not forwarded to sfu node";
        }
    } else {
        send_error_json(res, 400, "UNKNOWN_COMMAND", "unsupported command type");
        json_free(root);
        root = NULL;
        return;
    }

    if (rc != 0) {
        send_error_json(res, 400, "COMMAND_FAILED", "command execution failed");
        json_free(root);
        root = NULL;
        return;
    }

    if (warning_code) {
        send_room_warning_json(res, service, room_id, warning_code, warning_message);
    } else {
        send_room_ok_json(res, service, room_id);
    }
    json_free(root);
    root = NULL;
}

typedef void (*room_service_http_handler_fn)(Req *req, Res *res);

static int room_service_route_allows_wildcard_cors(
    const room_service_http_api_t *api, const char *path) {
    const room_service_app_config_t *config =
        api && api->server ? room_service_app_server_get_config(api->server) : NULL;
    if (!path || !control_auth_enabled(config)) {
        return 1;
    }
    if (strcmp(path, "/api/v1/commands") == 0 ||
        strcmp(path, "/api/v1/join") == 0 ||
        strcmp(path, "/api/v1/publish") == 0 ||
        strcmp(path, "/api/v1/subscribe") == 0) {
        return 0;
    }
    return 1;
}

static int room_service_http_dispatch(
    void *user, const chttp_invocation *invocation,
    room_service_http_handler_fn handler) {
    const chttp_server_request_view *request = chttp_invocation_request(invocation);
    room_service_http_api_t *api = (room_service_http_api_t *)user;
    Req req = {.request = request,
               .path = request ? request->path : NULL,
               .body = request ? request->body : NULL,
               .body_len = request ? request->body_size : 0u};
    Res res = {.api = api,
               .invocation = invocation,
               .status = SALTS_OK,
               .allow_wildcard_origin =
                   room_service_route_allows_wildcard_cors(api, req.path)};

    if (!api || !request || !handler) {
        return SALTS_EINVAL;
    }
    if (room_service_http_parse_query(&req) != 0) {
        send_error_json(&res, 400, "INVALID_QUERY",
                        "query parameters exceed limits or are malformed");
        return res.status;
    }
    handler(&req, &res);
    return res.status;
}

#define ROOM_SERVICE_HTTP_ROUTE_ADAPTER(name)                                         \
    CHTTP_ACTION(room_service_##name##_route);                                       \
    int room_service_##name##_route(void *user, const chttp_invocation *invocation) { \
        return room_service_http_dispatch(user, invocation, name);                   \
    }

ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_health)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_metrics)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_join)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_publish)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_subscribe)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_room)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_room_state)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_call_center_events)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_participant)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_room_diagnostic)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_room_sync_diagnostic)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_participant_bandwidth_diagnostic)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_track)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_subscription)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_get_subscription_diagnostic)
ROOM_SERVICE_HTTP_ROUTE_ADAPTER(handle_command)

CHTTP_ACTION(room_service_handle_options_route);
int room_service_handle_options_route(void *user, const chttp_invocation *invocation) {
    room_service_http_api_t *api = (room_service_http_api_t *)user;
    const chttp_server_request_view *request = chttp_invocation_request(invocation);
    Res res = {.api = api,
               .invocation = invocation,
               .status = SALTS_OK,
               .allow_wildcard_origin = room_service_route_allows_wildcard_cors(
                   api, request ? request->path : NULL)};
    room_service_http_reply(&res, 204, NULL, NULL, 0u);
    return res.status;
}

static native_io_backend_kind room_service_http_backend(void) {
#if defined(_WIN32)
    return NATIVE_IO_BACKEND_IOCP;
#elif defined(__linux__)
    return NATIVE_IO_BACKEND_EPOLL;
#else
    return NATIVE_IO_BACKEND_KQUEUE;
#endif
}

static cnet_client_config room_service_http_network_config(int use_tls) {
    const cnet_client_config config = {
        .backend = room_service_http_backend(),
        .connection_capacity = ROOM_SERVICE_HTTP_CONNECTION_CAPACITY,
        .command_capacity = ROOM_SERVICE_HTTP_COMMAND_CAPACITY,
        .request_capacity = ROOM_SERVICE_HTTP_REQUEST_CAPACITY,
        .completion_batch_capacity = ROOM_SERVICE_HTTP_COMPLETION_CAPACITY,
        .event_capacity = ROOM_SERVICE_HTTP_EVENT_CAPACITY,
        .max_send_bytes = ROOM_SERVICE_HTTP_MAX_SEND_BYTES,
        .receive_buffer_bytes = ROOM_SERVICE_HTTP_RECEIVE_BUFFER_BYTES,
        .connect_timeout_ms = ROOM_SERVICE_HTTP_TIMEOUT_MS,
        .read_timeout_ms = ROOM_SERVICE_HTTP_TIMEOUT_MS,
        .write_timeout_ms = ROOM_SERVICE_HTTP_TIMEOUT_MS,
        .tls_io_buffer_bytes = use_tls
                                   ? ROOM_SERVICE_HTTP_TLS_IO_BUFFER_BYTES
                                   : 0u,
        .tls_handshake_timeout_ms =
            use_tls ? ROOM_SERVICE_HTTP_TIMEOUT_MS : 0u};
    return config;
}

static chttp_server_config room_service_http_config(
    const char *host, uint16_t port, const cnet_tls_server_config *tls) {
    const chttp_server_config config = {
        .host = host,
        .port = port,
        .backlog = ROOM_SERVICE_HTTP_CONNECTION_CAPACITY,
        .network = room_service_http_network_config(tls != NULL),
        .route_capacity = ROOM_SERVICE_HTTP_ROUTE_CAPACITY,
        .max_route_param_count = ROOM_SERVICE_HTTP_MAX_ROUTE_PARAM_COUNT,
        .max_route_param_bytes = ROOM_SERVICE_HTTP_MAX_ROUTE_PARAM_BYTES,
        .max_target_bytes = ROOM_SERVICE_HTTP_MAX_TARGET_BYTES,
        .max_header_count = ROOM_SERVICE_HTTP_MAX_HEADER_COUNT,
        .max_header_bytes = ROOM_SERVICE_HTTP_MAX_HEADER_BYTES,
        .max_request_body_bytes = ROOM_SERVICE_HTTP_MAX_REQUEST_BODY_BYTES,
        .max_response_header_count = ROOM_SERVICE_HTTP_MAX_HEADER_COUNT,
        .max_response_header_bytes = ROOM_SERVICE_HTTP_MAX_HEADER_BYTES,
        .max_response_body_bytes = ROOM_SERVICE_HTTP_MAX_RESPONSE_BODY_BYTES,
        .poll_slice_ms = ROOM_SERVICE_HTTP_POLL_SLICE_MS,
        .tls = tls,
        .max_buffered_response_body_bytes =
            ROOM_SERVICE_HTTP_MAX_RESPONSE_BODY_BYTES,
        .buffer_capacity_bytes = ROOM_SERVICE_HTTP_BUFFER_CAPACITY_BYTES};
    return config;
}

static int room_service_http_init(room_service_http_api_t *api, const char *host,
                                  uint16_t port, const cnet_tls_server_config *tls) {
    static const chttp_action routes[] = {
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/health",
                      room_service_handle_health_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/metrics",
                      room_service_handle_metrics_route),
        CHTTP_MAPPING(CHTTP_METHOD_POST, "/api/v1/join",
                      room_service_handle_join_route),
        CHTTP_MAPPING(CHTTP_METHOD_POST, "/api/v1/publish",
                      room_service_handle_publish_route),
        CHTTP_MAPPING(CHTTP_METHOD_POST, "/api/v1/subscribe",
                      room_service_handle_subscribe_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id",
                      room_service_handle_get_room_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/room_state",
                      room_service_handle_get_room_state_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/state",
                      room_service_handle_get_room_state_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/call_center_events",
                      room_service_handle_get_call_center_events_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/call_center_events",
                      room_service_handle_get_call_center_events_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/participant",
                      room_service_handle_get_participant_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/room_diagnostic",
                      room_service_handle_get_room_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/room_diagnostic",
                      room_service_handle_get_room_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/room_sync_diagnostic",
                      room_service_handle_get_room_sync_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/room_sync_diagnostic",
                      room_service_handle_get_room_sync_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/participant_bandwidth_diagnostic",
                      room_service_handle_get_participant_bandwidth_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/participant_bandwidth_diagnostic/:participant_id",
                      room_service_handle_get_participant_bandwidth_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/track",
                      room_service_handle_get_track_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/subscription",
                      room_service_handle_get_subscription_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/subscription_diagnostic",
                      room_service_handle_get_subscription_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_GET, "/api/v1/rooms/:id/subscription_diagnostic/:subscriber_participant_id/:track_id",
                      room_service_handle_get_subscription_diagnostic_route),
        CHTTP_MAPPING(CHTTP_METHOD_POST, "/api/v1/commands",
                      room_service_handle_command_route),
    };
    chttp_application_config app = chttp_application_config_default();
    const size_t count = sizeof(routes) / sizeof(routes[0]);

    for (size_t index = 0u; index < count; ++index) {
        api->http_actions[index] = routes[index];
        api->http_actions[count + index] = (chttp_action)CHTTP_MAPPING(
            CHTTP_METHOD_OPTIONS, routes[index].path, room_service_handle_options_route);
    }
    api->http_provider = (salts_configurator_provider_binding){
        sizeof(api->http_provider), SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION,
        cmeta_component_meta(TurboRoomHttp), api, NULL,
        room_service_http_provider_create, NULL, NULL};
    api->http_deployment = (salts_configurator_deployment){&api->http_provider, NULL, NULL};
    api->http_controller = (chttp_controller){
        .component_id = "TurboRoomHttp",
        .receiver = cmeta_reflected_data(room_service_http_api_t),
        .actions = api->http_actions, .action_count = 2u * count};
    app.http = room_service_http_config(host, port, tls);
    app.workers = (chttp_worker_config){
        .workers = 1u, .capacity = ROOM_SERVICE_HTTP_CONNECTION_CAPACITY,
        .retained_bytes = ROOM_SERVICE_HTTP_BUFFER_CAPACITY_BYTES,
        .reply_bytes = ROOM_SERVICE_HTTP_MAX_RESPONSE_BODY_BYTES,
        .header_capacity = ROOM_SERVICE_HTTP_MAX_HEADER_COUNT,
        .header_bytes = ROOM_SERVICE_HTTP_MAX_HEADER_BYTES};
    app.components = &api->http_deployment;
    app.component_count = 1u;
    app.dependency_capacity = 1u;
    app.controllers = &api->http_controller;
    app.controller_count = 1u;
    return chttp_application_init(&api->http, &app);
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
static int initialize_ccxml_admission(
    ccxml_program *program, room_voice_store_t *voice_store,
    const room_service_app_config_t *config) {
    enum { CCXML_ADMISSION_MAX_DOCUMENT_BYTES = 64 * 1024 };
    const char *path = config->ccxml_admission_file;
    if (!path) {
        return 0;
    }
    if (!control_auth_enabled(config)) {
        TLOG_ERRORF("CCXML admission for room {} requires RoomService control authentication",
                    config->ccxml_room_id);
        return -1;
    }
    fs_stat_t info;
    fs_buf_t file = {0};
    if (fs_stat(path, &info) != 0 || !info.is_file ||
        info.size > CCXML_ADMISSION_MAX_DOCUMENT_BYTES ||
        fs_read_file(path, &file) != 0) {
        TLOG_ERRORF("CCXML admission for room {} requires a readable document of at most {} bytes at {}",
                    config->ccxml_room_id, CCXML_ADMISSION_MAX_DOCUMENT_BYTES, path);
        return -1;
    }
    if (file.len > CCXML_ADMISSION_MAX_DOCUMENT_BYTES) {
        fs_buf_free(&file);
        TLOG_ERRORF("CCXML admission document for room {} at {} exceeds {} bytes",
                    config->ccxml_room_id, path, CCXML_ADMISSION_MAX_DOCUMENT_BYTES);
        return -1;
    }
    const vstr script = vstr_trim(vstr_from_buf(file.base, file.len), " \t\r\n");
    ccxml_diagnostic diagnostic = {0};
    ccxml_status status = ccxml_compile(
        program, script.data, script.len, NULL, &diagnostic);
    fs_buf_free(&file);
    if (status != CCXML_OK) {
        TLOG_ERRORF("CCXML admission for room {} failed to compile at line {}, column {} (status {})",
                    config->ccxml_room_id, diagnostic.location.line,
                    diagnostic.location.column, (int)status);
        return -1;
    }
    ccxml_admission_call_t probe = {0};
    status = initialize_ccxml_call(&probe, program, voice_store);
    if (status == CCXML_OK) {
        status = destroy_ccxml_call(&probe);
    }
    if (status != CCXML_OK) {
        TLOG_ERRORF("CCXML admission for room {} cannot start an admission session (status {})",
                    config->ccxml_room_id, (int)status);
        return -1;
    }
    return 0;
}
#endif

room_service_http_api_t *room_service_http_api_create(room_service_app_server_t *server) {
    room_service_http_api_t *api;

    if (!server) {
        return NULL;
    }

    api = (room_service_http_api_t *)calloc(1, sizeof(*api));
    if (!api) {
        return NULL;
    }

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    const room_service_app_config_t *config = room_service_app_server_get_config(server);
    if (config->ccxml_queue_prompt &&
        room_prompt_wav(config->ccxml_queue_prompt, strlen(config->ccxml_queue_prompt),
                        api->queue_resource, sizeof(api->queue_resource))) {
        free(api);
        return NULL;
    }
    if (config->ccxml_voice_dialog_file) {
        api->voice_store = room_voice_store_create(config->ccxml_voice_dialog_file,
            ROOM_SERVICE_CCXML_CALL_CAPACITY, config->ccxml_prompt_worker_tenant != NULL);
        if (!api->voice_store) {
            TLOG_ERRORF("Cannot load the VoiceXML dialog for room {}", config->ccxml_room_id);
            free(api);
            return NULL;
        }
    }
    if (initialize_ccxml_admission(&api->ccxml_admission, api->voice_store, config) != 0) {
        ccxml_program_destroy(&api->ccxml_admission);
        room_voice_store_destroy(api->voice_store);
        free(api);
        return NULL;
    }
    if (config->ccxml_prompt_worker_tenant) {
        const disruptor_config_t queue = {
            .entry_size = sizeof(room_prompt_fact_t), .capacity = ROOM_SERVICE_PROMPT_FACT_CAPACITY,
            .consumer_capacity = 1u, .mode = DISRUPTOR_MODE_WORKER_POOL
        };
        api->prompt_facts = disruptor_create(&queue);
        if (!api->prompt_facts) {
            ccxml_program_destroy(&api->ccxml_admission);
            room_voice_store_destroy(api->voice_store);
            free(api);
            return NULL;
        }
    }
    if (config->ccxml_customer_file) {
        api->customers = room_customers_open(config);
        if (!api->customers) {
            TLOG_ERROR("Cannot load the customer directory or lock and validate the call journal");
            disruptor_destroy(api->prompt_facts);
            ccxml_program_destroy(&api->ccxml_admission);
            room_voice_store_destroy(api->voice_store);
            free(api);
            return NULL;
        }
    }
    sync_mutex_init(&api->ccxml_mutex);
    atomic_init(&api->prompt_running, false);
#endif
    sync_mutex_init(&api->lifecycle_mutex);
    api->server = server;
    api->state = ROOM_SERVICE_HTTP_STOPPED;

    g_room_service_server = server;
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    g_room_service_http_api = api;
#endif

    return api;
}

int room_service_http_api_start(room_service_http_api_t *api, const char *host, int port) {
    const room_service_app_config_t *app_config;
    cnet_tls_server_config tls;
    const char *stage = "initialize";
    int status;

    if (!api || !host || host[0] == '\0' || port <= 0 || port > UINT16_MAX) {
        return -1;
    }

    sync_mutex_lock(&api->lifecycle_mutex);
    if (api->state != ROOM_SERVICE_HTTP_STOPPED || api->http.impl) {
        sync_mutex_unlock(&api->lifecycle_mutex);
        return -1;
    }
    api->state = ROOM_SERVICE_HTTP_STARTING;
    app_config = room_service_app_server_get_config(api->server);
    memset(&tls, 0, sizeof(tls));
    if (app_config && app_config->use_tls) {
        tls.size = sizeof(tls);
        tls.cert_file = app_config->tls_cert_file;
        tls.key_file = app_config->tls_key_file;
        tls.client_auth = CNET_TLS_CLIENT_AUTH_NONE;
    }
    status = room_service_http_init(
        api, host, (uint16_t)port, app_config && app_config->use_tls ? &tls : NULL);
    if (status == SALTS_OK) {
        stage = "start listener";
        status = chttp_application_start(&api->http);
    }
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (status == SALTS_OK && api->prompt_facts) {
        stage = "start the IVR prompt owner";
        atomic_store_explicit(&api->prompt_running, true, memory_order_release);
        status = sync_thread_create(&api->prompt_thread, run_room_prompts, api);
        api->prompt_thread_started = status == SALTS_OK;
        if (status != SALTS_OK)
            atomic_store_explicit(&api->prompt_running, false, memory_order_release);
    }
#endif
    if (status != SALTS_OK) {
        fprintf(stderr,
                "RoomService HTTP failed to %s on %s:%d (status=%d)\n",
                stage, host, port, status);
        if (api->http.impl) {
            (void)chttp_application_close(&api->http, ROOM_SERVICE_HTTP_TIMEOUT_MS);
        }
        api->state = api->http.impl ? ROOM_SERVICE_HTTP_STOPPING : ROOM_SERVICE_HTTP_STOPPED;
        sync_mutex_unlock(&api->lifecycle_mutex);
        return -1;
    }
    api->state = ROOM_SERVICE_HTTP_RUNNING;
    sync_mutex_unlock(&api->lifecycle_mutex);
    return 0;
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
/* The listener is closed. Keep the prompt owner and its dependencies alive
   until every call has released its grants, participant and CDR reservation.
   A stop timeout retains the owner so a later stop can observe completion. */
static int drain_ccxml_calls(room_service_http_api_t *api) {
    sync_mutex_lock(&api->ccxml_mutex);
    const uint64_t started = monotonic_ms();
    for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
        ccxml_admission_call_t *call = &api->ccxml_calls[i];
        if (call->session.impl) begin_ccxml_call_end(call, "shutdown", started);
    }
    if (!api->prompt_thread_started) {
        turbo_room_service_t *service = room_service_app_server_get_service(api->server);
        const char *room = room_service_app_server_get_config(api->server)->ccxml_room_id;
        int status = 0;
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i) {
            ccxml_admission_call_t *call = &api->ccxml_calls[i];
            if (call->session.impl && finish_owned_ccxml_call(api, service, room, call) != 0)
                status = -1;
        }
        sync_mutex_unlock(&api->ccxml_mutex);
        return status;
    }

    if (api->prompt_drain == PROMPT_DRAIN_IDLE) api->prompt_drain = PROMPT_DRAIN_ACTIVE;
    for (;;) {
        size_t pending = 0;
        for (size_t i = 0; i < ROOM_SERVICE_CCXML_CALL_CAPACITY; ++i)
            if (api->ccxml_calls[i].session.impl) ++pending;
        sync_mutex_unlock(&api->ccxml_mutex);
        if (!pending) break;
        if (monotonic_ms() - started >= ROOM_SERVICE_PROMPT_CLOSE_MS) {
            TLOG_ERRORF("RoomService stop timed out with {} CCXML calls still closing", pending);
            return -1;
        }
        sleep_ms(ROOM_SERVICE_PROMPT_POLL_MS);
        sync_mutex_lock(&api->ccxml_mutex);
    }
    atomic_store_explicit(&api->prompt_running, false, memory_order_release);
    if (sync_thread_join(&api->prompt_thread) != SALTS_OK) return -1;
    api->prompt_thread_started = false;
    const int status = api->prompt_drain == PROMPT_DRAIN_FAILED ? -1 : 0;
    api->prompt_drain = PROMPT_DRAIN_IDLE;
    return status;
}
#endif

int room_service_http_api_stop(room_service_http_api_t *api) {
    int stop_status = SALTS_OK;
    if (!api) {
        return 0;
    }

    sync_mutex_lock(&api->lifecycle_mutex);
    if (api->state == ROOM_SERVICE_HTTP_STOPPED) {
        sync_mutex_unlock(&api->lifecycle_mutex);
        return 0;
    }
    api->state = ROOM_SERVICE_HTTP_STOPPING;
    if (api->http.impl) {
        stop_status = chttp_application_close(&api->http, ROOM_SERVICE_HTTP_TIMEOUT_MS);
        if (api->http.impl) {
            sync_mutex_unlock(&api->lifecycle_mutex);
            return -1;
        }
    }
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (drain_ccxml_calls(api) != 0) {
        sync_mutex_unlock(&api->lifecycle_mutex);
        return -1;
    }
#endif
    if (stop_status != SALTS_OK && stop_status != SALTS_EALREADY) {
        sync_mutex_unlock(&api->lifecycle_mutex);
        return -1;
    }
    api->state = ROOM_SERVICE_HTTP_STOPPED;
    sync_mutex_unlock(&api->lifecycle_mutex);
    return 0;
}

int room_service_http_api_destroy(room_service_http_api_t *api) {
    if (!api) {
        return 0;
    }

    if (room_service_http_api_stop(api) != 0) return -1;
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    if (g_room_service_http_api == api) {
        g_room_service_http_api = NULL;
    }
#endif
    if (g_room_service_server == api->server) {
        g_room_service_server = NULL;
    }
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    if (room_customers_close(&api->customers) != 0) return -1;
    ccxml_program_destroy(&api->ccxml_admission);
    room_voice_store_destroy(api->voice_store);
    if (api->prompt_facts) disruptor_destroy(api->prompt_facts);
    sync_mutex_destroy(&api->ccxml_mutex);
#endif
    sync_mutex_destroy(&api->lifecycle_mutex);
    free(api);
    return 0;
}

char *room_service_http_api_build_room_diagnostic(room_service_app_server_t *server,
                                                  const char *room_id) {
    turbo_room_service_t *service;

    if (!server || !room_id) {
        return NULL;
    }

    service = room_service_app_server_get_service(server);
    if (!service) {
        return NULL;
    }

    return room_diagnostic_json(server, service, room_id);
}

char *room_service_http_api_build_room_sync_diagnostic(room_service_app_server_t *server,
                                                       const char *room_id) {
    turbo_room_service_t *service;

    if (!server || !room_id) {
        return NULL;
    }

    service = room_service_app_server_get_service(server);
    if (!service) {
        return NULL;
    }

    return room_sync_view_json(server, service, room_id);
}
