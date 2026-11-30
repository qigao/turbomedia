#include "ivr_control_adapter.h"
#include "ivr/ivr_acl.h"
#include "ivr_thread.h"
#include "ivr_internal.h"
#include "core/platform.h"
#include "core/uuid.h"
#include <core/clock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IVR_CONTROL_ADAPTER_DEFAULT_SEQ_CAPACITY 256u
#define IVR_CONTROL_ADAPTER_DEFAULT_WORKER_CAPACITY 64u
#define IVR_CONTROL_ADAPTER_DEFAULT_ASSIGNMENT_CAPACITY 256u
#define IVR_CONTROL_ADAPTER_DEFAULT_DIALOG_CAPACITY 256u
#define IVR_CONTROL_ADAPTER_DEFAULT_LEGACY_WORKER_MAX_SESSIONS 1u
#define IVR_CONTROL_ADAPTER_DEFAULT_WORKER_LEASE_MS 15000u
#define IVR_CONTROL_ADAPTER_DEFAULT_DISPATCH_DEADLINE_MS 5000u
#define IVR_CONTROL_ADAPTER_DEFAULT_DISPATCH_MAX_ATTEMPTS 3u
#define IVR_CONTROL_ADAPTER_DEFAULT_DEDUP_RETENTION_MS 60000u
#define IVR_CONTROL_ADAPTER_MAX_DISPATCH_ATTEMPTS 8u
#define IVR_CONTROL_ADAPTER_DEFAULT_CONTENT_PACKAGE "conference-greeting"

/* One bounded per-call domain sequence slot. The aggregate has no per-call
   counter; this derived table advances only when a command for that call is
   applied successfully (a derived view of the authoritative state). */
typedef struct {
    char room_id[TURBO_ROOM_ID_MAX];
    char call_id[TURBO_PARTICIPANT_ID_MAX];
    uint64_t call_generation;
    uint64_t last_sequence;
    int valid;
} ivr_control_call_seq_t;

typedef struct {
    enum {
        IVR_CONTROL_CLEANUP_NONE = 0,
        IVR_CONTROL_CLEANUP_PENDING = 1,
        IVR_CONTROL_CLEANUP_COMPLETE = 2
    } cleanup_state;
    char message_id[128];
    char attempt_id[128];
    char worker_id[128];
    char worker_instance_id[128];
    uint64_t worker_connection_generation;
    char cleanup_release_message_id[128];
    uint64_t cleanup_deadline_at_ms;
} ivr_control_attempt_record_t;

typedef struct {
    ivr_control_assignment_t value;
    char causation_id[128];
    uint64_t room_version;
    uint64_t sequence;
    int event_published;
    int retry_pending;
    int worker_loss_applied;
    int worker_loss_event_published;
    ivr_control_attempt_record_t
        attempts[IVR_CONTROL_ADAPTER_MAX_DISPATCH_ATTEMPTS];
    int valid;
} ivr_control_assignment_entry_t;

typedef struct {
    ivr_control_worker_snapshot_t value;
    ivr_control_worker_state_t post_reconcile_state;
    int lease_expiry_counted;
    /* Stop-and-wait recovery: retain the most recently accepted observation
       across connection epochs of this exact worker process. */
    int recovery_delivering;
    int last_recovery_valid;
    ivr_media_command_result_t last_recovery;
    int valid;
} ivr_control_worker_entry_t;

typedef enum {
    IVR_CONTROL_DIALOG_OPENING = 1,
    IVR_CONTROL_DIALOG_ACTIVE = 2,
    IVR_CONTROL_DIALOG_CLOSING = 3,
    IVR_CONTROL_DIALOG_WORKER_LOST = 4,
    /* Local worker resource retired; the bounded route owns its result
       until the upstream observer accepts it. */
    IVR_CONTROL_DIALOG_RETIRED = 5
} ivr_control_dialog_state_t;

/* Authoritative media-route fact owned by RoomService. Upstream workflow
   state stays outside this table; it only binds one typed media dialog to the worker instance
   that owns its media resources. */
typedef struct {
    char tenant_id[IVR_MEDIA_ID_CAPACITY];
    char provider_session_id[IVR_MEDIA_ID_CAPACITY];
    char dialog_id[IVR_MEDIA_ID_CAPACITY];
    char room_id[IVR_MEDIA_ID_CAPACITY];
    char call_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t call_generation;
    char worker_id[128];
    char worker_instance_id[128];
    uint64_t worker_connection_generation;
    char transition_command_id[128];
    uint64_t transition_operation_generation;
    ivr_media_command_kind_t pending_operation_kind;
    char pending_input_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t pending_input_generation;
    ivr_media_command_result_t pending_result;
    int result_pending;
    int result_delivering;
    char active_input_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t active_input_generation;
    char worker_lost_event_id[128];
    uint64_t worker_lost_occurred_at_ms;
    int worker_lost_delivering;
    ivr_control_dialog_state_t state;
    int reconciliation_only;
    int valid;
} ivr_control_dialog_route_t;
typedef struct {
    char worker_id[128];
    char tenant_id[64];
    char room_scope[512];
    char call_scope[512];
    char content_capabilities[512];
    int valid;
} ivr_control_acl_entry_t;


struct ivr_control_adapter_s {
    turbo_room_service_t *service;
    ivr_room_bridge_t *bridge;
    ivr_control_call_seq_t *seq_entries;
    uint32_t seq_capacity;
    uint32_t seq_count;
    ivr_control_worker_entry_t *workers;
    uint32_t worker_capacity;
    uint32_t worker_count;
    uint32_t worker_high_water;
    uint32_t next_worker_index; /* round-robin dispatch cursor */
    uint32_t legacy_worker_max_sessions;
    uint64_t worker_lease_ms;
    uint64_t dispatch_deadline_ms;
    uint32_t dispatch_max_attempts;
    ivr_control_clock_ops_t clock;
    ivr_control_assignment_entry_t *assignments;
    uint32_t assignment_capacity;
    uint32_t assignment_count;
    uint32_t assignment_high_water;
    ivr_control_dialog_route_t *dialogs;
    uint32_t dialog_capacity;
    uint32_t dialog_count;
    uint32_t dialog_high_water;
    uint64_t lease_expired_total;
    uint64_t dispatch_timeout_total;
    uint64_t release_timeout_total;
    char content_package[64];   /* default package for dispatched calls */
    ivr_control_media_ops_t media;
    ivr_control_media_observer_ops_t media_observer;
    ivr_control_inventory_observer_ops_t inventory_observer;
    ivr_mutex_t seq_lock;
    ivr_control_acl_entry_t *acls;
    uint32_t acl_capacity;
    uint32_t acl_count;
    uint64_t dedup_retention_ms;
    uint64_t acl_rejects;
    int events_enabled;
    int started;
};

static ivr_control_worker_entry_t *ivr_control_worker_find_locked(
    ivr_control_adapter_t *a, const char *worker_id);
static int ivr_control_reconcile_required_locked(
    const ivr_control_adapter_t *adapter);
static uint64_t ivr_control_now_ms(const ivr_control_adapter_t *a);
static ivr_control_worker_state_t ivr_control_worker_effective_state(
    const ivr_control_worker_snapshot_t *worker, uint64_t now_ms);
static ivr_control_dialog_route_t *ivr_control_dialog_find_locked(
    ivr_control_adapter_t *adapter, const char *tenant_id,
    const char *provider_session_id,
    const char *dialog_id);
static int ivr_control_dialog_identity_matches(
    const ivr_control_dialog_route_t *route,
    const ivr_media_command_t *command);
static ivr_status_t ivr_control_dialog_prepare_command(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command,
    ivr_control_worker_snapshot_t *out_worker);
static void ivr_control_dialog_rollback_send(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command);
static void ivr_control_dialog_recover_worker_loss(
    ivr_control_adapter_t *adapter, uint32_t index, uint64_t now_ms);

static ivr_control_assignment_entry_t *ivr_control_assignment_find_locked(
    ivr_control_adapter_t *a, const char *message_id) {
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        if (a->assignments[i].valid &&
            strcmp(a->assignments[i].value.message_id, message_id) == 0) {
            return &a->assignments[i];
        }
    }
    return NULL;
}

static ivr_control_assignment_entry_t *ivr_control_assignment_find_result_locked(
    ivr_control_adapter_t *a, const ivr_dispatch_result_t *result,
    ivr_control_attempt_record_t **out_attempt, int *out_is_current) {
    *out_attempt = NULL;
    *out_is_current = 0;
    if (result->wire_version != 2u) {
        return ivr_control_assignment_find_locked(a, result->message_id);
    }
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *entry = &a->assignments[i];
        if (!entry->valid ||
            strcmp(entry->value.assignment_id, result->assignment_id) != 0) {
            continue;
        }
        for (uint32_t j = 0; j < entry->value.attempt_count; j++) {
            ivr_control_attempt_record_t *attempt = &entry->attempts[j];
            if (strcmp(attempt->message_id, result->message_id) == 0 &&
                strcmp(attempt->attempt_id, result->attempt_id) == 0) {
                *out_attempt = attempt;
                *out_is_current =
                    strcmp(entry->value.attempt_id, result->attempt_id) == 0;
                return entry;
            }
        }
        return NULL;
    }
    return NULL;
}

static ivr_status_t ivr_control_assignment_reserve(
    ivr_control_adapter_t *a, const char *message_id,
    const ivr_control_worker_snapshot_t *worker,
    const ivr_room_command_t *command) {
    ivr_status_t rc = IVR_ENOSPC;
    uint64_t now_ms = ivr_control_now_ms(a);
    if (UINT64_MAX - now_ms < a->dispatch_deadline_ms) {
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&a->seq_lock);
    if (ivr_control_assignment_find_locked(a, message_id)) {
        rc = IVR_OK;
    } else {
        ivr_control_assignment_entry_t *reusable = NULL;
        for (uint32_t i = 0; i < a->assignment_capacity; i++) {
            ivr_control_assignment_entry_t *entry = &a->assignments[i];
            if (entry->valid) {
                if (!reusable &&
                    entry->value.state == IVR_CONTROL_ASSIGNMENT_REJECTED) {
                    reusable = entry;
                }
                continue;
            }
            reusable = entry;
            break;
        }
        if (reusable) {
            int was_valid = reusable->valid;
            memset(reusable, 0, sizeof(*reusable));
            reusable->valid = 1;
            snprintf(reusable->value.message_id,
                     sizeof(reusable->value.message_id), "%s", message_id);
            snprintf(reusable->value.assignment_id,
                     sizeof(reusable->value.assignment_id), "%s",
                     command->message_id);
            snprintf(reusable->value.attempt_id,
                     sizeof(reusable->value.attempt_id), "%s", message_id);
            reusable->value.attempt_count = 1;
            snprintf(reusable->value.worker_id,
                     sizeof(reusable->value.worker_id), "%s",
                     worker->worker_id);
            snprintf(reusable->value.room_id, sizeof(reusable->value.room_id),
                     "%s", command->room_id);
            snprintf(reusable->value.call_id, sizeof(reusable->value.call_id),
                     "%s", command->call_id);
            reusable->value.call_generation = command->call_generation;
            snprintf(reusable->value.worker_instance_id,
                     sizeof(reusable->value.worker_instance_id), "%s",
                     worker->instance_id);
            reusable->value.worker_connection_generation =
                worker->connection_generation;
            reusable->value.state = IVR_CONTROL_ASSIGNMENT_PENDING;
            reusable->value.dispatch_deadline_at_ms =
                now_ms + a->dispatch_deadline_ms;
            snprintf(reusable->attempts[0].message_id,
                     sizeof(reusable->attempts[0].message_id), "%s",
                     message_id);
            snprintf(reusable->attempts[0].attempt_id,
                     sizeof(reusable->attempts[0].attempt_id), "%s",
                     message_id);
            snprintf(reusable->attempts[0].worker_id,
                     sizeof(reusable->attempts[0].worker_id), "%s",
                     worker->worker_id);
            snprintf(reusable->attempts[0].worker_instance_id,
                     sizeof(reusable->attempts[0].worker_instance_id), "%s",
                     worker->instance_id);
            reusable->attempts[0].worker_connection_generation =
                worker->connection_generation;
            if (!was_valid &&
                a->assignment_count < a->assignment_capacity) {
                a->assignment_count++;
                if (a->assignment_count > a->assignment_high_water) {
                    a->assignment_high_water = a->assignment_count;
                }
            }
            rc = IVR_OK;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
    return rc;
}

static ivr_control_assignment_entry_t *ivr_control_assignment_find_active_call_locked(
    ivr_control_adapter_t *a, const ivr_room_command_t *command) {
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *entry = &a->assignments[i];
        if (entry->valid &&
            entry->value.state == IVR_CONTROL_ASSIGNMENT_ACCEPTED &&
            entry->value.call_generation == command->call_generation &&
            strcmp(entry->value.room_id, command->room_id) == 0 &&
            strcmp(entry->value.call_id, command->call_id) == 0) {
            return entry;
        }
    }
    return NULL;
}

static ivr_control_assignment_entry_t *ivr_control_assignment_find_call_locked(
    ivr_control_adapter_t *a, const ivr_room_command_t *command) {
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *entry = &a->assignments[i];
        if (entry->valid &&
            entry->value.call_generation == command->call_generation &&
            strcmp(entry->value.room_id, command->room_id) == 0 &&
            strcmp(entry->value.call_id, command->call_id) == 0) {
            return entry;
        }
    }
    return NULL;
}

static void ivr_control_worker_release_reservation(ivr_control_adapter_t *a,
                                                const char *worker_id,
                                                const char *instance_id,
                                                uint64_t generation) {
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_worker_entry_t *worker =
        ivr_control_worker_find_locked(a, worker_id);
    if (worker && strcmp(worker->value.instance_id, instance_id) == 0 &&
        worker->value.connection_generation == generation &&
        worker->value.reserved_sessions > 0) {
        worker->value.reserved_sessions--;
    }
    ivr_mutex_unlock(&a->seq_lock);
}

static int ivr_control_assignment_active_for_call(
    ivr_control_adapter_t *a, const ivr_room_command_t *command,
    ivr_control_worker_snapshot_t *worker) {
    int found = 0;
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *assignment =
        ivr_control_assignment_find_active_call_locked(a, command);
    if (assignment) {
        ivr_control_worker_entry_t *entry = ivr_control_worker_find_locked(
            a, assignment->value.worker_id);
        if (entry && strcmp(entry->value.instance_id,
                            assignment->value.worker_instance_id) == 0 &&
            entry->value.connection_generation ==
                assignment->value.worker_connection_generation) {
            *worker = entry->value;
            found = 1;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
    return found;
}

ivr_status_t ivr_control_adapter_send_media_command(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command,
    char *out_worker_id, size_t out_worker_id_capacity) {
    ivr_control_worker_snapshot_t worker;
    ivr_media_command_t routed_command;
    size_t worker_id_size;

    if (!adapter || !command || !out_worker_id ||
        out_worker_id_capacity == 0 || command->worker_id[0] != '\0' ||
        command->message_id[0] == '\0' ||
        command->tenant_id[0] == '\0' ||
        command->provider_session_id[0] == '\0' ||
        command->dialog_id[0] == '\0' ||
        command->room_id[0] == '\0' || command->call_id[0] == '\0' ||
        command->call_generation == 0 || command->operation_generation == 0 ||
        command->deadline_timeout_ms == 0) {
        return IVR_EINVAL;
    }
    if (!adapter->bridge) {
        return IVR_ESTATE;
    }

    memset(&worker, 0, sizeof(worker));
    ivr_status_t status =
        ivr_control_dialog_prepare_command(adapter, command, &worker);
    if (status != IVR_OK) {
        return status;
    }
    if (!ivr_room_bridge_worker_available(adapter->bridge, worker.worker_id)) {
        ivr_control_dialog_rollback_send(adapter, command);
        return IVR_ESTATE;
    }
    worker_id_size = strlen(worker.worker_id);
    if (worker_id_size + 1 > out_worker_id_capacity) {
        ivr_control_dialog_rollback_send(adapter, command);
        return IVR_ENOSPC;
    }

    routed_command = *command;
    if (worker_id_size + 1 > sizeof(routed_command.worker_id)) {
        ivr_control_dialog_rollback_send(adapter, command);
        return IVR_ENOSPC;
    }
    memcpy(routed_command.worker_id, worker.worker_id, worker_id_size + 1);
    status = ivr_room_bridge_send_media_command(adapter->bridge,
                                                &routed_command);
    if (status != IVR_OK) {
        ivr_control_dialog_rollback_send(adapter, command);
        return status;
    }
    memcpy(out_worker_id, worker.worker_id, worker_id_size + 1);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_request_inventory(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_request_t *request) {
    ivr_control_worker_snapshot_t worker;
    if (!adapter || !adapter->bridge || !request ||
        !request->message_id[0] || !request->worker_id[0] ||
        request->query.limit == 0 ||
        request->query.limit > IVR_WORKER_INVENTORY_MAX_PAGE_SIZE) {
        return IVR_EINVAL;
    }
    if (request->query.inventory_version !=
        IVR_WORKER_INVENTORY_VERSION) {
        return IVR_EVERSION;
    }
    if (!adapter->inventory_observer.on_inventory_page ||
        ivr_control_adapter_get_worker(adapter, request->worker_id, &worker) !=
            IVR_OK ||
        (worker.state != IVR_CONTROL_WORKER_READY &&
         worker.state != IVR_CONTROL_WORKER_DRAINING &&
         worker.state != IVR_CONTROL_WORKER_RECONCILING) ||
        !ivr_room_bridge_worker_available(adapter->bridge,
                                          request->worker_id)) {
        return IVR_ESTATE;
    }
    return ivr_room_bridge_request_inventory(adapter->bridge, request);
}

static ivr_status_t ivr_control_assignment_prepare_leave(
    ivr_control_adapter_t *a, const ivr_room_command_t *command,
    const char *release_message_id, ivr_control_assignment_t *out,
    int *needs_release) {
    ivr_status_t rc = IVR_OK;
    *needs_release = 0;
    memset(out, 0, sizeof(*out));
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *assignment =
        ivr_control_assignment_find_call_locked(a, command);
    if (!assignment ||
        assignment->value.state == IVR_CONTROL_ASSIGNMENT_REJECTED) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_OK;
    }
    if (assignment->value.state == IVR_CONTROL_ASSIGNMENT_PENDING) {
        ivr_control_worker_entry_t *worker = ivr_control_worker_find_locked(
            a, assignment->value.worker_id);
        if (worker &&
            strcmp(worker->value.instance_id,
                   assignment->value.worker_instance_id) == 0 &&
            worker->value.connection_generation ==
                assignment->value.worker_connection_generation &&
            worker->value.reserved_sessions > 0) {
            worker->value.reserved_sessions--;
        }
        assignment->value.state = IVR_CONTROL_ASSIGNMENT_REJECTED;
        assignment->value.status_code = IVR_ECLOSED;
        snprintf(assignment->value.error_code,
                 sizeof(assignment->value.error_code),
                 "dispatch_cancelled");
        snprintf(assignment->value.error_message,
                 sizeof(assignment->value.error_message),
                 "conference.leave cancelled pending dispatch");
    } else if (assignment->value.state == IVR_CONTROL_ASSIGNMENT_ACCEPTED) {
        uint64_t now_ms = ivr_control_now_ms(a);
        int written = snprintf(assignment->value.release_message_id,
                               sizeof(assignment->value.release_message_id),
                               "%s", release_message_id);
        if (written > 0 &&
            (size_t)written < sizeof(assignment->value.release_message_id) &&
            UINT64_MAX - now_ms >= a->dispatch_deadline_ms) {
            assignment->value.state = IVR_CONTROL_ASSIGNMENT_RELEASING;
            assignment->value.release_deadline_at_ms =
                now_ms + a->dispatch_deadline_ms;
            *out = assignment->value;
            *needs_release = 1;
        } else {
            rc = IVR_ENOSPC;
        }
    } else {
        rc = IVR_ESTATE;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return rc;
}

static void ivr_control_assignment_rollback_release(
    ivr_control_adapter_t *a, const char *release_message_id) {
    ivr_mutex_lock(&a->seq_lock);
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *entry = &a->assignments[i];
        if (entry->valid &&
            entry->value.state == IVR_CONTROL_ASSIGNMENT_RELEASING &&
            strcmp(entry->value.release_message_id, release_message_id) == 0) {
            entry->value.state = IVR_CONTROL_ASSIGNMENT_ACCEPTED;
            entry->value.release_message_id[0] = '\0';
            entry->value.release_deadline_at_ms = 0;
            break;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
}

static void ivr_control_assignment_remove(ivr_control_adapter_t *a,
                                       const char *message_id) {
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry =
        ivr_control_assignment_find_locked(a, message_id);
    if (entry) {
        memset(entry, 0, sizeof(*entry));
        if (a->assignment_count > 0) {
            a->assignment_count--;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
}

static ivr_status_t ivr_control_assignment_set_committed_fact(
    ivr_control_adapter_t *a, const char *message_id, const char *causation_id,
    uint64_t room_version, uint64_t sequence) {
    ivr_status_t rc = IVR_ESTATE;
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry =
        ivr_control_assignment_find_locked(a, message_id);
    if (entry && entry->value.state == IVR_CONTROL_ASSIGNMENT_PENDING &&
        room_version > 0 && sequence > 0) {
        snprintf(entry->causation_id, sizeof(entry->causation_id), "%s",
                 causation_id);
        entry->room_version = room_version;
        entry->sequence = sequence;
        rc = IVR_OK;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return rc;
}

/* ------------------------------------------------------------------ */
/* aggregate helpers                                                   */
/* ------------------------------------------------------------------ */

static uint64_t ivr_control_room_version(turbo_room_service_t *service,
                                     const char *room_id) {
    turbo_room_summary_t summary;
    if (!service || !room_id ||
        turbo_room_service_get_room_summary(service, room_id, &summary) != 0) {
        return 0;
    }
    return (uint64_t)summary.version;
}

/* Maps the wire participant_role string to the aggregate role enum.
   Returns 0 for unknown/empty roles (fail fast, never guess). */
static turbo_participant_role_t ivr_control_role_for(const char *role) {
    if (!role || role[0] == '\0') {
        return (turbo_participant_role_t)0;
    }
    if (strcmp(role, "caller") == 0 || strcmp(role, "customer") == 0) {
        return TURBO_PARTICIPANT_ROLE_CUSTOMER;
    }
    if (strcmp(role, "agent") == 0) {
        return TURBO_PARTICIPANT_ROLE_AGENT;
    }
    if (strcmp(role, "bot") == 0) {
        return TURBO_PARTICIPANT_ROLE_BOT;
    }
    if (strcmp(role, "supervisor") == 0) {
        return TURBO_PARTICIPANT_ROLE_SUPERVISOR;
    }
    if (strcmp(role, "guest") == 0) {
        return TURBO_PARTICIPANT_ROLE_GUEST;
    }
    return (turbo_participant_role_t)0;
}

static int ivr_control_call_seq_matches(const ivr_control_call_seq_t *entry,
                                    const ivr_room_command_t *cmd) {
    return entry->valid && entry->call_generation == cmd->call_generation &&
           strcmp(entry->room_id, cmd->room_id) == 0 &&
           strcmp(entry->call_id, cmd->call_id) == 0;
}

static uint64_t ivr_control_seq_current(ivr_control_adapter_t *a,
                                    const ivr_room_command_t *cmd) {
    uint64_t seq = 0;
    ivr_mutex_lock(&a->seq_lock);
    for (uint32_t i = 0; i < a->seq_capacity; i++) {
        if (ivr_control_call_seq_matches(&a->seq_entries[i], cmd)) {
            seq = a->seq_entries[i].last_sequence;
            break;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
    return seq;
}

/* Advance the per-call sequence; returns the new value, or 0 when the bounded
   table is full (the caller fails fast instead of dropping continuity). */
static uint64_t ivr_control_seq_next(ivr_control_adapter_t *a,
                                 const ivr_room_command_t *cmd) {
    uint64_t seq = 0;
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_call_seq_t *free_slot = NULL;
    for (uint32_t i = 0; i < a->seq_capacity; i++) {
        ivr_control_call_seq_t *entry = &a->seq_entries[i];
        if (ivr_control_call_seq_matches(entry, cmd)) {
            entry->last_sequence++;
            seq = entry->last_sequence;
            break;
        }
        if (!entry->valid && !free_slot) {
            free_slot = entry;
        }
    }
    if (seq == 0 && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        snprintf(free_slot->room_id, sizeof(free_slot->room_id), "%s",
                 cmd->room_id);
        snprintf(free_slot->call_id, sizeof(free_slot->call_id), "%s",
                 cmd->call_id);
        free_slot->call_generation = cmd->call_generation;
        free_slot->last_sequence = 1;
        free_slot->valid = 1;
        a->seq_count++;
        seq = 1;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return seq;
}

/* Roll back a sequence reserved by a command whose aggregate mutation was
   compensated before any domain event was published. The bridge serializes
   command handling, so no later command for this call can overtake it. */
static void ivr_control_seq_rollback(ivr_control_adapter_t *a,
                                 const ivr_room_command_t *cmd) {
    ivr_mutex_lock(&a->seq_lock);
    for (uint32_t i = 0; i < a->seq_capacity; i++) {
        ivr_control_call_seq_t *entry = &a->seq_entries[i];
        if (!ivr_control_call_seq_matches(entry, cmd)) {
            continue;
        }
        if (entry->last_sequence > 1) {
            entry->last_sequence--;
        } else {
            memset(entry, 0, sizeof(*entry));
            if (a->seq_count > 0) {
                a->seq_count--;
            }
        }
        break;
    }
    ivr_mutex_unlock(&a->seq_lock);
}

/* ------------------------------------------------------------------ */
/* authoritative bounded worker registry                              */
/* ------------------------------------------------------------------ */

static uint64_t ivr_control_now_ms(const ivr_control_adapter_t *a) {
    return a->clock.now_ms ? a->clock.now_ms(a->clock.context)
                           : monotonic_ms();
}

static ivr_control_worker_entry_t *ivr_control_worker_find_locked(
    ivr_control_adapter_t *a, const char *worker_id) {
    for (uint32_t i = 0; i < a->worker_capacity; i++) {
        if (a->workers[i].valid &&
            strcmp(a->workers[i].value.worker_id, worker_id) == 0) {
            return &a->workers[i];
        }
    }
    return NULL;
}

static ivr_control_worker_state_t ivr_control_worker_effective_state(
    const ivr_control_worker_snapshot_t *worker, uint64_t now_ms) {
    return worker->lease_expires_at_ms <= now_ms ? IVR_CONTROL_WORKER_EXPIRED
                                                 : worker->state;
}

static int ivr_control_capability_has(const char *csv, const char *wanted) {
    const char *p = csv;
    size_t wanted_len;
    if (!csv || !wanted || wanted[0] == '\0') {
        return 0;
    }
    wanted_len = strlen(wanted);
    while (*p) {
        const char *end = strchr(p, ',');
        size_t token_len = end ? (size_t)(end - p) : strlen(p);
        if (token_len == wanted_len && memcmp(p, wanted, wanted_len) == 0) {
            return 1;
        }
        if (!end) {
            break;
        }
        p = end + 1;
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/* worker scope / content capability ACL (P0-04.4)                     */
/* ------------------------------------------------------------------ */

static ivr_control_acl_entry_t *ivr_control_acl_find_locked(ivr_control_adapter_t *a,
                                                     const char *worker_id) {
    uint32_t i;
    if (!a->acls || !worker_id) {
        return NULL;
    }
    for (i = 0u; i < a->acl_count; ++i) {
        if (a->acls[i].valid &&
            strcmp(a->acls[i].worker_id, worker_id) == 0) {
            return &a->acls[i];
        }
    }
    return NULL;
}

/* 1 when the worker is authorized for the room/call scope and the content
   package. With no configured ACL every registered worker stays allowed
   (legacy behavior); with an ACL, an unlisted worker is denied. */
static int ivr_control_acl_worker_allows(const ivr_control_adapter_t *a,
                                     const char *worker_id,
                                     const char *room_id,
                                     const char *call_id,
                                     const char *content_package) {
    const ivr_control_acl_entry_t *entry;
    if (a->acl_count == 0u) {
        return 1;
    }
    entry = ivr_control_acl_find_locked((ivr_control_adapter_t *)a, worker_id);
    if (!entry) {
        return 0;
    }
    if (!ivr_acl_tenant_allows(entry->tenant_id, room_id) ||
        !ivr_acl_scope_allows(entry->room_scope, room_id) ||
        !ivr_acl_scope_allows(entry->call_scope, call_id) ||
        !ivr_acl_scope_allows(entry->content_capabilities, content_package)) {
        return 0;
    }
    return 1;
}

/* Authorize one room-scoped command. Fills *result with IVR_EAUTH and an
   explicit reason when denied; the authoritative room version is never
   advanced by a denied command. Returns 1 when authorized. */
static int ivr_control_adapter_authorize(ivr_control_adapter_t *a,
                                     const ivr_room_command_t *command,
                                     ivr_room_command_result_t *result) {
    int allowed;
    if (a->acl_count == 0u) {
        return 1;
    }
    if (!command->worker_id[0]) {
        result->status_code = IVR_EAUTH;
        snprintf(result->error_message, sizeof(result->error_message),
                 "worker identity missing");
        a->acl_rejects++;
        return 0;
    }
    allowed = ivr_control_acl_worker_allows(
        a, command->worker_id, command->room_id, command->call_id,
        a->content_package);
    if (!allowed) {
        result->status_code = IVR_EAUTH;
        snprintf(result->error_message, sizeof(result->error_message),
                 "worker %s not authorized for room/call scope",
                 command->worker_id);
        a->acl_rejects++;
        return 0;
    }
    return 1;
}

/* 1 when the worker registry record satisfies the ACL for a dispatch. */
static int ivr_control_acl_worker_allows_snapshot(
    const ivr_control_adapter_t *a, const ivr_control_worker_snapshot_t *worker,
    const char *room_id, const char *call_id, const char *content_package) {
    return ivr_control_acl_worker_allows(a, worker->worker_id, room_id, call_id,
                                     content_package);
}
static int ivr_control_worker_health_ready(
    const ivr_control_worker_snapshot_t *worker) {
    /* V1 remains usable for compatibility/shadow deployments. V2 must
       explicitly prove that its active dependencies are ready. */
    return worker->protocol_version != 2u ||
           (worker->health_generation != 0
                ? worker->health_ready != 0
                : ivr_control_capability_has(worker->capabilities, "health.ready"));
}

static int ivr_control_worker_command_is_v2(const ivr_room_command_t *command) {
    return strcmp(command->command, "worker.sync.v2") == 0 ||
           strcmp(command->command, "worker.heartbeat") == 0;
}

static ivr_status_t ivr_control_worker_command_validate(
    const ivr_control_adapter_t *a, const ivr_room_command_t *command) {
    if (!command->worker_id[0]) {
        return IVR_EINVAL;
    }
    if (!ivr_control_worker_command_is_v2(command)) {
        return strcmp(command->command, "worker.sync") == 0 ? IVR_OK
                                                             : IVR_EINVAL;
    }
    if (!command->instance_id[0] || command->connection_generation == 0 ||
        command->max_sessions == 0 || command->lease_duration_ms == 0 ||
        command->lease_duration_ms != a->worker_lease_ms ||
        command->active_sessions > command->max_sessions ||
        command->pending_recovery_results > IVR_MEDIA_RESULT_OUTBOX_CAPACITY ||
        command->reserved_sessions != 0 ||
        (command->draining != 0 && command->draining != 1) ||
        (command->health_generation != 0 &&
         command->health_ready != 0 && command->health_ready != 1)) {
        return IVR_EINVAL;
    }
    return IVR_OK;
}

static void ivr_control_worker_fill_from_command(
    ivr_control_adapter_t *a, ivr_control_worker_snapshot_t *worker,
    const ivr_room_command_t *command, uint64_t now_ms) {
    memset(worker, 0, sizeof(*worker));
    snprintf(worker->worker_id, sizeof(worker->worker_id), "%s",
             command->worker_id);
    worker->protocol_version =
        ivr_control_worker_command_is_v2(command) ? 2u : 1u;
    if (ivr_control_worker_command_is_v2(command)) {
        snprintf(worker->instance_id, sizeof(worker->instance_id), "%s",
                 command->instance_id);
        worker->connection_generation = command->connection_generation;
        worker->max_sessions = command->max_sessions;
        worker->active_sessions = command->active_sessions;
        worker->reserved_sessions = command->reserved_sessions;
        worker->pending_recovery_results = command->pending_recovery_results;
        worker->health_generation = command->health_generation;
        worker->health_ready = command->health_ready;
        snprintf(worker->capabilities, sizeof(worker->capabilities), "%s",
                 command->capabilities);
        worker->state = command->draining
                            ? IVR_CONTROL_WORKER_DRAINING
                            : (ivr_control_worker_health_ready(worker)
                                   ? IVR_CONTROL_WORKER_READY
                                   : IVR_CONTROL_WORKER_SYNCED);
    } else {
        snprintf(worker->instance_id, sizeof(worker->instance_id),
                 "legacy:%s", command->worker_id);
        worker->connection_generation = 1;
        worker->max_sessions = a->legacy_worker_max_sessions;
        worker->state = IVR_CONTROL_WORKER_READY;
        snprintf(worker->capabilities, sizeof(worker->capabilities), "%s",
                 "legacy-v1");
    }
    worker->lease_expires_at_ms = now_ms + a->worker_lease_ms;
}

static void ivr_control_worker_require_reconcile(
    ivr_control_worker_entry_t *entry) {
    entry->post_reconcile_state = entry->value.state;
    entry->value.state = IVR_CONTROL_WORKER_RECONCILING;
    entry->value.requires_reconcile = 1;
}

/* A zero active-resource count is not evidence that an older operation
   settled. Keep the worker fenced until old route facts are handed off. */
static int ivr_control_worker_has_old_routes_locked(
    const ivr_control_adapter_t *adapter, const char *worker_id,
    const char *instance_id, uint64_t epoch) {
    for (uint32_t i = 0u; i < adapter->dialog_capacity; ++i) {
        const ivr_control_dialog_route_t *route = &adapter->dialogs[i];
        if (route->valid && strcmp(route->worker_id, worker_id) == 0 &&
            (strcmp(route->worker_instance_id, instance_id) != 0 ||
             route->worker_connection_generation != epoch ||
             route->state == IVR_CONTROL_DIALOG_WORKER_LOST)) {
            return 1;
        }
    }
    return 0;
}

static ivr_status_t ivr_control_adapter_register_worker(
    ivr_control_adapter_t *a, const ivr_room_command_t *command) {
    ivr_status_t rc = ivr_control_worker_command_validate(a, command);
    uint64_t now_ms;
    if (rc != IVR_OK) {
        return rc;
    }
    now_ms = ivr_control_now_ms(a);
    if (UINT64_MAX - now_ms < a->worker_lease_ms) {
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_worker_entry_t *entry =
        ivr_control_worker_find_locked(a, command->worker_id);
    if (strcmp(command->command, "worker.heartbeat") == 0) {
        if (!entry || strcmp(entry->value.instance_id, command->instance_id) != 0 ||
            entry->value.connection_generation !=
                command->connection_generation ||
            entry->value.max_sessions != command->max_sessions) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        entry->value.active_sessions = command->active_sessions;
        entry->value.pending_recovery_results = command->pending_recovery_results;
        entry->value.health_generation = command->health_generation;
        entry->value.health_ready = command->health_ready;
        entry->value.lease_expires_at_ms = now_ms + a->worker_lease_ms;
        entry->lease_expiry_counted = 0;
        snprintf(entry->value.capabilities,
                 sizeof(entry->value.capabilities), "%s",
                 command->capabilities);
        entry->value.state = command->draining
                                 ? IVR_CONTROL_WORKER_DRAINING
                                 : (ivr_control_worker_health_ready(&entry->value)
                                        ? IVR_CONTROL_WORKER_READY
                                         : IVR_CONTROL_WORKER_SYNCED);
        entry->post_reconcile_state = entry->value.state;
        if (entry->value.requires_reconcile ||
            entry->value.pending_recovery_results != 0u) {
            ivr_control_worker_require_reconcile(entry);
        }
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_OK;
    }
    if (entry) {
        int is_v2 = ivr_control_worker_command_is_v2(command);
        int same_instance =
            is_v2 &&
            strcmp(entry->value.instance_id, command->instance_id) == 0;
        int same_generation =
            strcmp(entry->value.instance_id,
                   is_v2 ? command->instance_id : entry->value.instance_id) ==
                0 &&
            (!is_v2 ||
             entry->value.connection_generation ==
                 command->connection_generation);
        if (same_instance &&
            command->connection_generation <
                entry->value.connection_generation) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        if (same_generation) {
            if (is_v2 &&
                entry->value.max_sessions != command->max_sessions) {
                ivr_mutex_unlock(&a->seq_lock);
                return IVR_EVERSION;
            }
            if (is_v2) {
                entry->value.active_sessions = command->active_sessions;
                entry->value.pending_recovery_results = command->pending_recovery_results;
                entry->value.health_generation = command->health_generation;
                entry->value.health_ready = command->health_ready;
                snprintf(entry->value.capabilities,
                         sizeof(entry->value.capabilities), "%s",
                         command->capabilities);
                entry->value.state = command->draining
                                         ? IVR_CONTROL_WORKER_DRAINING
                                         : (ivr_control_worker_health_ready(
                                                &entry->value)
                                                ? IVR_CONTROL_WORKER_READY
                                                 : IVR_CONTROL_WORKER_SYNCED);
                entry->post_reconcile_state = entry->value.state;
                if (entry->value.requires_reconcile ||
                    entry->value.pending_recovery_results != 0u) {
                    ivr_control_worker_require_reconcile(entry);
                }
            } else {
                entry->value.state = command->draining
                                         ? IVR_CONTROL_WORKER_DRAINING
                                         : IVR_CONTROL_WORKER_READY;
            }
            entry->value.lease_expires_at_ms = now_ms + a->worker_lease_ms;
            entry->lease_expiry_counted = 0;
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
        if (same_instance &&
            command->connection_generation >
                entry->value.connection_generation) {
            const int reconcile = entry->value.requires_reconcile ||
                command->pending_recovery_results != 0u ||
                command->active_sessions != 0 ||
                ivr_control_worker_has_old_routes_locked(
                    a, command->worker_id, command->instance_id,
                    command->connection_generation);
            ivr_control_worker_fill_from_command(a, &entry->value, command,
                                                 now_ms);
            entry->post_reconcile_state = entry->value.state;
            if (reconcile) {
                ivr_control_worker_require_reconcile(entry);
            }
            entry->lease_expiry_counted = 0;
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
        if (entry->recovery_delivering || entry->value.active_sessions != 0 ||
            entry->value.reserved_sessions != 0 ||
            (ivr_control_worker_effective_state(&entry->value, now_ms) !=
                 IVR_CONTROL_WORKER_EXPIRED &&
             (!a->bridge || ivr_room_bridge_worker_available(
                                a->bridge, command->worker_id)))) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_ESTATE;
        }
        entry->last_recovery_valid = 0;
        memset(&entry->last_recovery, 0, sizeof(entry->last_recovery));
        ivr_control_worker_fill_from_command(a, &entry->value, command, now_ms);
        entry->post_reconcile_state = entry->value.state;
        if (is_v2 && (command->pending_recovery_results != 0u ||
            command->active_sessions != 0 ||
            ivr_control_worker_has_old_routes_locked(
                a, command->worker_id, command->instance_id,
                command->connection_generation))) {
            ivr_control_worker_require_reconcile(entry);
        }
        entry->lease_expiry_counted = 0;
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_OK;
    }
    for (uint32_t i = 0; i < a->worker_capacity; i++) {
        if (!a->workers[i].valid ||
            (!a->workers[i].recovery_delivering &&
             a->workers[i].value.active_sessions == 0 &&
             a->workers[i].value.reserved_sessions == 0 &&
             (ivr_control_worker_effective_state(&a->workers[i].value, now_ms) ==
                  IVR_CONTROL_WORKER_EXPIRED ||
              (a->bridge && !ivr_room_bridge_worker_available(
                                a->bridge,
                                a->workers[i].value.worker_id))))) {
            int was_valid = a->workers[i].valid;
            memset(&a->workers[i], 0, sizeof(a->workers[i]));
            a->workers[i].valid = 1;
            ivr_control_worker_fill_from_command(a, &a->workers[i].value, command,
                                             now_ms);
            a->workers[i].post_reconcile_state =
                a->workers[i].value.state;
            if (ivr_control_worker_command_is_v2(command) &&
                (command->pending_recovery_results != 0u ||
                 command->active_sessions != 0 ||
                 ivr_control_worker_has_old_routes_locked(
                     a, command->worker_id, command->instance_id,
                     command->connection_generation))) {
                ivr_control_worker_require_reconcile(&a->workers[i]);
            }
            a->workers[i].lease_expiry_counted = 0;
            if (!was_valid) {
                a->worker_count++;
                if (a->worker_count > a->worker_high_water) {
                    a->worker_high_water = a->worker_count;
                }
            }
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
    return IVR_ENOSPC;
}

ivr_status_t ivr_control_adapter_get_worker(
    const ivr_control_adapter_t *adapter, const char *worker_id,
    ivr_control_worker_snapshot_t *out) {
    if (!adapter || !worker_id || !out) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock((ivr_mutex_t *)&adapter->seq_lock);
    const ivr_control_worker_entry_t *entry = ivr_control_worker_find_locked(
        (ivr_control_adapter_t *)adapter, worker_id);
    if (!entry) {
        ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
        return IVR_ESTATE;
    }
    *out = entry->value;
    out->state = ivr_control_worker_effective_state(out, ivr_control_now_ms(adapter));
    ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_list_workers(
    const ivr_control_adapter_t *adapter, ivr_control_worker_snapshot_t *out_workers,
    uint32_t capacity, uint32_t *out_count, uint32_t *out_total) {
    uint32_t count = 0;
    uint64_t now_ms;
    if (!adapter || !out_count || !out_total ||
        (capacity != 0 && !out_workers)) {
        return IVR_EINVAL;
    }
    *out_count = 0;
    *out_total = 0;
    now_ms = ivr_control_now_ms(adapter);
    ivr_mutex_lock((ivr_mutex_t *)&adapter->seq_lock);
    for (uint32_t i = 0; i < adapter->worker_capacity; ++i) {
        if (adapter->workers[i].valid) ++count;
    }
    *out_total = count;
    if (count > capacity) {
        ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
        return IVR_ENOSPC;
    }
    count = 0;
    for (uint32_t i = 0; i < adapter->worker_capacity; ++i) {
        if (!adapter->workers[i].valid) continue;
        out_workers[count] = adapter->workers[i].value;
        out_workers[count].state =
            ivr_control_worker_effective_state(&out_workers[count], now_ms);
        ++count;
    }
    ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
    *out_count = count;
    return IVR_OK;
}

int ivr_control_adapter_reconcile_required(
    const ivr_control_adapter_t *adapter) {
    int required;
    if (!adapter) return 1;
    ivr_mutex_lock((ivr_mutex_t *)&adapter->seq_lock);
    required = ivr_control_reconcile_required_locked(adapter);
    ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
    return required;
}

static int ivr_control_reconcile_required_locked(
    const ivr_control_adapter_t *adapter) {
    for (uint32_t i = 0; i < adapter->worker_capacity; ++i) {
        if (adapter->workers[i].valid &&
            adapter->workers[i].value.requires_reconcile) {
            return 1;
        }
    }
    return 0;
}

ivr_status_t ivr_control_adapter_rebind_dialog(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_record_t *record) {
    ivr_control_dialog_route_t *free_route = NULL;
    ivr_control_worker_entry_t *worker;
    uint32_t bound_count = 0;
    uint64_t now_ms;
    if (!adapter || !record || !record->worker_id[0] ||
        !record->worker_instance_id[0] || record->worker_epoch == 0 ||
        !record->provider_session_id[0] || !record->dialog_id[0] ||
        !record->room_id[0] || !record->call_id[0] ||
        record->call_generation == 0 ||
        record->state != IVR_WORKER_RESOURCE_ACTIVE || !record->rebindable) {
        return IVR_EINVAL;
    }
    now_ms = ivr_control_now_ms(adapter);
    ivr_mutex_lock(&adapter->seq_lock);
    worker = ivr_control_worker_find_locked(adapter, record->worker_id);
    if (!worker || !worker->value.requires_reconcile ||
        worker->value.state != IVR_CONTROL_WORKER_RECONCILING ||
        ivr_control_worker_effective_state(&worker->value, now_ms) ==
            IVR_CONTROL_WORKER_EXPIRED ||
        strcmp(worker->value.instance_id, record->worker_instance_id) != 0 ||
        worker->value.connection_generation != record->worker_epoch ||
        !ivr_control_acl_worker_allows_snapshot(
            adapter, &worker->value, record->room_id, record->call_id,
            adapter->content_package)) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    if (worker->value.pending_recovery_results != 0u ||
        worker->recovery_delivering) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EBUSY;
    }
    for (uint32_t i = 0; i < adapter->dialog_capacity; ++i) {
        ivr_control_dialog_route_t *route = &adapter->dialogs[i];
        if (!route->valid) {
            if (!free_route) free_route = route;
            continue;
        }
        if (route->state != IVR_CONTROL_DIALOG_RETIRED &&
            strcmp(route->worker_id, record->worker_id) == 0 &&
            strcmp(route->worker_instance_id, record->worker_instance_id) ==
                0 &&
            route->worker_connection_generation == record->worker_epoch) {
            ++bound_count;
        }
        if (strcmp(route->tenant_id, record->tenant_id) == 0 &&
            strcmp(route->provider_session_id,
                   record->provider_session_id) == 0 &&
            strcmp(route->dialog_id, record->dialog_id) == 0) {
            int exact = route->state == IVR_CONTROL_DIALOG_ACTIVE &&
                        route->pending_operation_kind == 0 &&
                        route->call_generation == record->call_generation &&
                        strcmp(route->room_id, record->room_id) == 0 &&
                        strcmp(route->call_id, record->call_id) == 0 &&
                        strcmp(route->worker_id, record->worker_id) == 0 &&
                        strcmp(route->worker_instance_id,
                               record->worker_instance_id) == 0 &&
                        route->worker_connection_generation ==
                            record->worker_epoch;
            if (exact) {
                snprintf(route->active_input_id,
                         sizeof(route->active_input_id), "%s",
                         record->input_id);
                route->active_input_generation =
                    record->input_generation;
            }
            ivr_mutex_unlock(&adapter->seq_lock);
            return exact ? IVR_OK : IVR_EVERSION;
        }
        if (route->call_generation == record->call_generation &&
            strcmp(route->room_id, record->room_id) == 0 &&
            strcmp(route->call_id, record->call_id) == 0) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return IVR_EVERSION;
        }
    }
    if (!free_route || bound_count >= worker->value.active_sessions) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_ENOSPC;
    }
    memset(free_route, 0, sizeof(*free_route));
    snprintf(free_route->tenant_id, sizeof(free_route->tenant_id), "%s",
             record->tenant_id);
    snprintf(free_route->provider_session_id,
             sizeof(free_route->provider_session_id), "%s",
             record->provider_session_id);
    snprintf(free_route->dialog_id, sizeof(free_route->dialog_id), "%s",
             record->dialog_id);
    snprintf(free_route->room_id, sizeof(free_route->room_id), "%s",
             record->room_id);
    snprintf(free_route->call_id, sizeof(free_route->call_id), "%s",
             record->call_id);
    free_route->call_generation = record->call_generation;
    snprintf(free_route->worker_id, sizeof(free_route->worker_id), "%s",
             record->worker_id);
    snprintf(free_route->worker_instance_id,
             sizeof(free_route->worker_instance_id), "%s",
             record->worker_instance_id);
    free_route->worker_connection_generation = record->worker_epoch;
    snprintf(free_route->active_input_id,
             sizeof(free_route->active_input_id), "%s", record->input_id);
    free_route->active_input_generation = record->input_generation;
    free_route->state = IVR_CONTROL_DIALOG_ACTIVE;
    free_route->valid = 1;
    ++adapter->dialog_count;
    if (adapter->dialog_count > adapter->dialog_high_water) {
        adapter->dialog_high_water = adapter->dialog_count;
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_complete_worker_reconcile(
    ivr_control_adapter_t *adapter, const char *worker_id,
    const char *worker_instance_id, uint64_t worker_epoch) {
    ivr_control_worker_entry_t *worker;
    uint32_t bound_count = 0;
    if (!adapter || !worker_id || !worker_id[0] || !worker_instance_id ||
        !worker_instance_id[0] || worker_epoch == 0) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&adapter->seq_lock);
    worker = ivr_control_worker_find_locked(adapter, worker_id);
    if (!worker || !worker->value.requires_reconcile ||
        worker->value.state != IVR_CONTROL_WORKER_RECONCILING ||
        strcmp(worker->value.instance_id, worker_instance_id) != 0 ||
        worker->value.connection_generation != worker_epoch) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    for (uint32_t i = 0; i < adapter->dialog_capacity; ++i) {
        const ivr_control_dialog_route_t *route = &adapter->dialogs[i];
        if (route->valid && route->state != IVR_CONTROL_DIALOG_RETIRED &&
            strcmp(route->worker_id, worker_id) == 0 &&
            strcmp(route->worker_instance_id, worker_instance_id) == 0 &&
            route->worker_connection_generation == worker_epoch) {
            ++bound_count;
        }
    }
    if (worker->value.pending_recovery_results != 0u ||
        worker->recovery_delivering ||
        ivr_control_worker_has_old_routes_locked(
            adapter, worker_id, worker_instance_id, worker_epoch) ||
        bound_count != worker->value.active_sessions ||
        worker->value.reserved_sessions != 0) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_ESTATE;
    }
    worker->value.requires_reconcile = 0;
    worker->value.state = worker->post_reconcile_state;
    ivr_mutex_unlock(&adapter->seq_lock);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_close_orphan(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_record_t *record, const char *message_id,
    uint64_t deadline_timeout_ms) {
    ivr_media_command_t command;
    ivr_control_dialog_route_t *route;
    char worker_id[128];
    ivr_status_t status;
    if (!adapter || !record || !message_id || !message_id[0] ||
        deadline_timeout_ms == 0 ||
        record->operation_generation == UINT64_MAX) {
        return IVR_EINVAL;
    }
    /* Inventory is an observation, not permission to promote an opening
       or closing slot. Rebind validates the actual ACTIVE record. */
    status = ivr_control_adapter_rebind_dialog(adapter, record);
    if (status != IVR_OK) return status;

    ivr_mutex_lock(&adapter->seq_lock);
    route = ivr_control_dialog_find_locked(
        adapter, record->tenant_id, record->provider_session_id,
        record->dialog_id);
    if (!route || route->state != IVR_CONTROL_DIALOG_ACTIVE ||
        strcmp(route->worker_id, record->worker_id) != 0 ||
        strcmp(route->worker_instance_id, record->worker_instance_id) != 0 ||
        route->worker_connection_generation != record->worker_epoch) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    route->reconciliation_only = 1;
    ivr_mutex_unlock(&adapter->seq_lock);

    memset(&command, 0, sizeof(command));
    snprintf(command.message_id, sizeof(command.message_id), "%s", message_id);
    snprintf(command.tenant_id, sizeof(command.tenant_id), "%s",
             record->tenant_id);
    snprintf(command.provider_session_id, sizeof(command.provider_session_id),
             "%s", record->provider_session_id);
    snprintf(command.dialog_id, sizeof(command.dialog_id), "%s",
             record->dialog_id);
    snprintf(command.room_id, sizeof(command.room_id), "%s", record->room_id);
    snprintf(command.call_id, sizeof(command.call_id), "%s", record->call_id);
    command.call_generation = record->call_generation;
    command.operation_generation = record->operation_generation + 1u;
    command.deadline_timeout_ms = deadline_timeout_ms;
    command.kind = IVR_MEDIA_COMMAND_SESSION_CLOSE;
    return ivr_control_adapter_send_media_command(
        adapter, &command, worker_id, sizeof(worker_id));
}

int ivr_control_adapter_worker_registered(const ivr_control_adapter_t *adapter,
                                      const char *worker_id) {
    ivr_control_worker_snapshot_t worker;
    if (ivr_control_adapter_get_worker(adapter, worker_id, &worker) != IVR_OK ||
        (worker.state != IVR_CONTROL_WORKER_READY &&
         worker.state != IVR_CONTROL_WORKER_DRAINING)) {
        return 0;
    }
    return !adapter->bridge ||
           ivr_room_bridge_worker_available(adapter->bridge, worker_id);
}

static int ivr_control_adapter_pick_worker(ivr_control_adapter_t *a,
                                       const char *room_id,
                                       const char *call_id,
                                       const char *content_package,
                                       ivr_control_worker_snapshot_t *out) {
    uint64_t now_ms = ivr_control_now_ms(a);
    ivr_mutex_lock(&a->seq_lock);
    if (a->worker_count == 0) {
        ivr_mutex_unlock(&a->seq_lock);
        return 0;
    }
    uint32_t start = a->next_worker_index % a->worker_capacity;
    for (uint32_t offset = 0; offset < a->worker_capacity; offset++) {
        uint32_t idx = (start + offset) % a->worker_capacity;
        ivr_control_worker_entry_t *entry = &a->workers[idx];
        if (!entry->valid ||
            ivr_control_worker_effective_state(&entry->value, now_ms) !=
                IVR_CONTROL_WORKER_READY ||
            !ivr_control_worker_health_ready(&entry->value) ||
            entry->value.active_sessions + entry->value.reserved_sessions >=
                entry->value.max_sessions ||
            !ivr_control_acl_worker_allows_snapshot(
                a, &entry->value, room_id, call_id, content_package) ||
            (a->bridge && !ivr_room_bridge_worker_available(
                              a->bridge, entry->value.worker_id))) {
            continue;
        }
        entry->value.reserved_sessions++;
        *out = entry->value;
        a->next_worker_index = (idx + 1) % a->worker_capacity;
        ivr_mutex_unlock(&a->seq_lock);
        return 1;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return 0;
}

static ivr_control_dialog_route_t *ivr_control_dialog_find_locked(
    ivr_control_adapter_t *adapter, const char *tenant_id,
    const char *provider_session_id,
    const char *dialog_id) {
    for (uint32_t i = 0; i < adapter->dialog_capacity; ++i) {
        ivr_control_dialog_route_t *route = &adapter->dialogs[i];
        if (route->valid && strcmp(route->tenant_id, tenant_id) == 0 &&
            strcmp(route->provider_session_id, provider_session_id) == 0 &&
            strcmp(route->dialog_id, dialog_id) == 0) {
            return route;
        }
    }
    return NULL;
}

static int ivr_control_dialog_identity_matches(
    const ivr_control_dialog_route_t *route,
    const ivr_media_command_t *command) {
    return route->call_generation == command->call_generation &&
           strcmp(route->room_id, command->room_id) == 0 &&
           strcmp(route->call_id, command->call_id) == 0;
}

/* The route owns exactly one outstanding command identity until its result
   settles. A message ID alone is not an operation fence. */
static void ivr_control_dialog_reserve_operation(
    ivr_control_dialog_route_t *route, const ivr_media_command_t *command) {
    route->pending_operation_kind = command->kind;
    snprintf(route->transition_command_id,
             sizeof(route->transition_command_id), "%s", command->message_id);
    route->transition_operation_generation = command->operation_generation;
    if (command->kind == IVR_MEDIA_COMMAND_INPUT_START) {
        snprintf(route->pending_input_id, sizeof(route->pending_input_id),
                 "%s", command->input_id);
        route->pending_input_generation = command->input_generation;
    }
}

static void ivr_control_dialog_clear_operation(ivr_control_dialog_route_t *route) {
    route->pending_operation_kind = 0;
    route->transition_command_id[0] = '\0';
    route->transition_operation_generation = 0u;
    route->pending_input_id[0] = '\0';
    route->pending_input_generation = 0u;
}

static int ivr_control_dialog_matches_operation(
    const ivr_control_dialog_route_t *route, const char *message_id,
    uint64_t operation_generation) {
    return route->pending_operation_kind != 0 &&
           route->transition_operation_generation == operation_generation &&
           strcmp(route->transition_command_id, message_id) == 0;
}

static ivr_status_t ivr_control_dialog_reserve_open_locked(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command,
    ivr_control_worker_snapshot_t *out_worker) {
    ivr_control_dialog_route_t *route = NULL;
    uint64_t now_ms = ivr_control_now_ms(adapter);
    uint32_t start;

    if (ivr_control_dialog_find_locked(adapter, command->tenant_id,
                                   command->provider_session_id,
                                   command->dialog_id)) {
        return IVR_ESTATE;
    }
    for (uint32_t i = 0; i < adapter->dialog_capacity; ++i) {
        if (!adapter->dialogs[i].valid) {
            route = &adapter->dialogs[i];
            break;
        }
    }
    if (!route || adapter->worker_count == 0) {
        return IVR_ENOSPC;
    }

    start = adapter->next_worker_index % adapter->worker_capacity;
    for (uint32_t offset = 0; offset < adapter->worker_capacity; ++offset) {
        uint32_t index = (start + offset) % adapter->worker_capacity;
        ivr_control_worker_entry_t *worker = &adapter->workers[index];
        if (!worker->valid || worker->value.protocol_version != 2u ||
            ivr_control_worker_effective_state(&worker->value, now_ms) !=
                IVR_CONTROL_WORKER_READY ||
            !ivr_control_worker_health_ready(&worker->value) ||
            worker->value.active_sessions + worker->value.reserved_sessions >=
                worker->value.max_sessions ||
            !ivr_control_acl_worker_allows_snapshot(
                adapter, &worker->value, command->room_id, command->call_id,
                adapter->content_package) ||
            (adapter->bridge && !ivr_room_bridge_worker_available(
                                    adapter->bridge,
                                    worker->value.worker_id))) {
            continue;
        }

        memset(route, 0, sizeof(*route));
        snprintf(route->tenant_id, sizeof(route->tenant_id), "%s",
                 command->tenant_id);
        snprintf(route->provider_session_id,
                 sizeof(route->provider_session_id), "%s",
                 command->provider_session_id);
        snprintf(route->dialog_id, sizeof(route->dialog_id), "%s",
                 command->dialog_id);
        snprintf(route->room_id, sizeof(route->room_id), "%s",
                 command->room_id);
        snprintf(route->call_id, sizeof(route->call_id), "%s",
                 command->call_id);
        route->call_generation = command->call_generation;
        snprintf(route->worker_id, sizeof(route->worker_id), "%s",
                 worker->value.worker_id);
        snprintf(route->worker_instance_id,
                 sizeof(route->worker_instance_id), "%s",
                 worker->value.instance_id);
        route->worker_connection_generation =
            worker->value.connection_generation;
        ivr_control_dialog_reserve_operation(route, command);
        route->state = IVR_CONTROL_DIALOG_OPENING;
        route->valid = 1;
        worker->value.reserved_sessions++;
        adapter->dialog_count++;
        if (adapter->dialog_count > adapter->dialog_high_water) {
            adapter->dialog_high_water = adapter->dialog_count;
        }
        adapter->next_worker_index =
            (index + 1u) % adapter->worker_capacity;
        *out_worker = worker->value;
        return IVR_OK;
    }
    return IVR_ESTATE;
}

static ivr_status_t ivr_control_dialog_prepare_command(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command,
    ivr_control_worker_snapshot_t *out_worker) {
    ivr_status_t status = IVR_OK;
    uint64_t now_ms = ivr_control_now_ms(adapter);

    ivr_mutex_lock(&adapter->seq_lock);
    if (command->kind == IVR_MEDIA_COMMAND_SESSION_OPEN) {
        ivr_control_dialog_route_t *route = ivr_control_dialog_find_locked(
            adapter, command->tenant_id, command->provider_session_id,
            command->dialog_id);
        if (!route) {
            status = ivr_control_dialog_reserve_open_locked(adapter, command,
                                                        out_worker);
        } else {
            ivr_control_worker_entry_t *worker =
                ivr_control_worker_find_locked(adapter, route->worker_id);
            ivr_control_worker_state_t worker_state =
                worker ? ivr_control_worker_effective_state(&worker->value, now_ms)
                       : IVR_CONTROL_WORKER_EXPIRED;
            if (route->result_pending) {
                status = IVR_EBUSY;
            } else if (route->state != IVR_CONTROL_DIALOG_ACTIVE ||
                !ivr_control_dialog_identity_matches(route, command) || !worker ||
                strcmp(worker->value.instance_id,
                       route->worker_instance_id) != 0 ||
                worker->value.connection_generation !=
                    route->worker_connection_generation ||
                (worker_state != IVR_CONTROL_WORKER_READY &&
                 worker_state != IVR_CONTROL_WORKER_DRAINING)) {
                status = IVR_EVERSION;
            } else if (route->pending_operation_kind != 0) {
                status = IVR_EBUSY;
            } else {
                ivr_control_dialog_reserve_operation(route, command);
                *out_worker = worker->value;
            }
        }
    } else {
        ivr_control_dialog_route_t *route = ivr_control_dialog_find_locked(
            adapter, command->tenant_id, command->provider_session_id,
            command->dialog_id);
        ivr_control_worker_entry_t *worker =
            route ? ivr_control_worker_find_locked(adapter, route->worker_id)
                  : NULL;
        if (!route) {
            status = (command->kind == IVR_MEDIA_COMMAND_SESSION_CLOSE ||
                      command->kind == IVR_MEDIA_COMMAND_CANCEL)
                         ? IVR_ENOTFOUND
                         : IVR_ESTATE;
        } else if (!ivr_control_dialog_identity_matches(route, command)) {
            status = IVR_ESTALE;
        } else if (route->pending_operation_kind != 0) {
            status = IVR_EBUSY;
        } else if (route->state != IVR_CONTROL_DIALOG_ACTIVE) {
            status = IVR_ESTATE;
        } else if (command->kind == IVR_MEDIA_COMMAND_CANCEL &&
                   route->active_input_id[0] == '\0') {
            status = IVR_ENOTFOUND;
        } else if (command->kind == IVR_MEDIA_COMMAND_CANCEL &&
                   (route->active_input_generation !=
                        command->input_generation ||
                    strcmp(route->active_input_id, command->input_id) != 0)) {
            status = IVR_ESTALE;
        } else if (!worker ||
                   strcmp(worker->value.instance_id,
                          route->worker_instance_id) != 0 ||
                   worker->value.connection_generation !=
                       route->worker_connection_generation ||
                    (ivr_control_worker_effective_state(&worker->value, now_ms) !=
                         IVR_CONTROL_WORKER_READY &&
                     ivr_control_worker_effective_state(&worker->value, now_ms) !=
                         IVR_CONTROL_WORKER_DRAINING &&
                     !(route->reconciliation_only &&
                       ivr_control_worker_effective_state(
                           &worker->value, now_ms) ==
                           IVR_CONTROL_WORKER_RECONCILING))) {
            status = IVR_EVERSION;
        } else {
            ivr_control_dialog_reserve_operation(route, command);
            if (command->kind == IVR_MEDIA_COMMAND_SESSION_CLOSE) {
                route->state = IVR_CONTROL_DIALOG_CLOSING;
            }
            *out_worker = worker->value;
        }
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    return status;
}

static void ivr_control_dialog_rollback_send(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command) {
    ivr_mutex_lock(&adapter->seq_lock);
    ivr_control_dialog_route_t *route = ivr_control_dialog_find_locked(
        adapter, command->tenant_id, command->provider_session_id,
        command->dialog_id);
    if (route && !route->result_pending &&
        ivr_control_dialog_matches_operation(
            route, command->message_id, command->operation_generation)) {
        if (route->state == IVR_CONTROL_DIALOG_OPENING) {
            ivr_control_worker_entry_t *worker =
                ivr_control_worker_find_locked(adapter, route->worker_id);
            if (worker &&
                strcmp(worker->value.instance_id,
                       route->worker_instance_id) == 0 &&
                worker->value.connection_generation ==
                    route->worker_connection_generation &&
                worker->value.reserved_sessions > 0) {
                worker->value.reserved_sessions--;
            }
            memset(route, 0, sizeof(*route));
            if (adapter->dialog_count > 0) adapter->dialog_count--;
        } else {
            if (route->state == IVR_CONTROL_DIALOG_CLOSING)
                route->state = IVR_CONTROL_DIALOG_ACTIVE;
            ivr_control_dialog_clear_operation(route);
        }
    }
    ivr_mutex_unlock(&adapter->seq_lock);
}

static int ivr_control_attempt_has_worker(
    const ivr_control_assignment_entry_t *assignment,
    const ivr_control_worker_snapshot_t *worker) {
    for (uint32_t i = 0; i < assignment->value.attempt_count; i++) {
        const ivr_control_attempt_record_t *attempt = &assignment->attempts[i];
        if (strcmp(attempt->worker_id, worker->worker_id) == 0 &&
            strcmp(attempt->worker_instance_id, worker->instance_id) == 0 &&
            attempt->worker_connection_generation ==
                worker->connection_generation) {
            return 1;
        }
    }
    return 0;
}

/* Called with seq_lock held. Selection, reservation and attempt transition
   are committed together; the CHTTP H1 WebSocket send happens after the lock is released. */
static int ivr_control_assignment_prepare_retry_locked(
    ivr_control_adapter_t *a, ivr_control_assignment_entry_t *assignment,
    uint64_t now_ms, const char *content_package,
    ivr_control_assignment_entry_t *out) {
    if (!assignment->retry_pending ||
        assignment->value.attempt_count >= a->dispatch_max_attempts ||
        UINT64_MAX - now_ms < a->dispatch_deadline_ms) {
        return 0;
    }
    uint32_t start = a->next_worker_index % a->worker_capacity;
    for (uint32_t offset = 0; offset < a->worker_capacity; offset++) {
        uint32_t idx = (start + offset) % a->worker_capacity;
        ivr_control_worker_entry_t *worker = &a->workers[idx];
        if (!worker->valid || worker->value.protocol_version != 2u ||
            ivr_control_worker_effective_state(&worker->value, now_ms) !=
                IVR_CONTROL_WORKER_READY ||
            !ivr_control_worker_health_ready(&worker->value) ||
            worker->value.active_sessions + worker->value.reserved_sessions >=
                worker->value.max_sessions ||
            !ivr_control_acl_worker_allows_snapshot(
                a, &worker->value, assignment->value.room_id,
                assignment->value.call_id, content_package) ||
            ivr_control_attempt_has_worker(assignment, &worker->value) ||
            (a->bridge && !ivr_room_bridge_worker_available(
                              a->bridge, worker->value.worker_id))) {
            continue;
        }
        uint32_t attempt_index = assignment->value.attempt_count;
        int written = snprintf(
            assignment->value.attempt_id,
            sizeof(assignment->value.attempt_id), "dispatch-%s-a%u",
            assignment->value.assignment_id, attempt_index + 1u);
        if (written <= 0 ||
            (size_t)written >= sizeof(assignment->value.attempt_id)) {
            return 0;
        }
        ivr_control_attempt_record_t *attempt =
            &assignment->attempts[attempt_index];
        memset(attempt, 0, sizeof(*attempt));
        snprintf(attempt->message_id, sizeof(attempt->message_id), "%s",
                 assignment->value.attempt_id);
        snprintf(attempt->attempt_id, sizeof(attempt->attempt_id), "%s",
                 assignment->value.attempt_id);
        snprintf(attempt->worker_id, sizeof(attempt->worker_id), "%s",
                 worker->value.worker_id);
        snprintf(attempt->worker_instance_id,
                 sizeof(attempt->worker_instance_id), "%s",
                 worker->value.instance_id);
        attempt->worker_connection_generation =
            worker->value.connection_generation;
        snprintf(assignment->value.worker_id,
                 sizeof(assignment->value.worker_id), "%s",
                 worker->value.worker_id);
        snprintf(assignment->value.worker_instance_id,
                 sizeof(assignment->value.worker_instance_id), "%s",
                 worker->value.instance_id);
        assignment->value.worker_connection_generation =
            worker->value.connection_generation;
        assignment->value.attempt_count++;
        assignment->value.state = IVR_CONTROL_ASSIGNMENT_PENDING;
        assignment->value.status_code = 0;
        assignment->value.error_code[0] = '\0';
        assignment->value.error_message[0] = '\0';
        assignment->value.dispatch_deadline_at_ms =
            now_ms + a->dispatch_deadline_ms;
        assignment->retry_pending = 0;
        worker->value.reserved_sessions++;
        a->next_worker_index = (idx + 1u) % a->worker_capacity;
        *out = *assignment;
        return 1;
    }
    return 0;
}

static ivr_status_t ivr_control_assignment_send_v2(
    ivr_control_adapter_t *a, const ivr_control_assignment_entry_t *assignment) {
    ivr_call_dispatch_t dispatch;
    memset(&dispatch, 0, sizeof(dispatch));
    dispatch.wire_version = 2;
    snprintf(dispatch.message_id, sizeof(dispatch.message_id), "%s",
             assignment->value.attempt_id);
    snprintf(dispatch.assignment_id, sizeof(dispatch.assignment_id), "%s",
             assignment->value.assignment_id);
    snprintf(dispatch.attempt_id, sizeof(dispatch.attempt_id), "%s",
             assignment->value.attempt_id);
    snprintf(dispatch.worker_id, sizeof(dispatch.worker_id), "%s",
             assignment->value.worker_id);
    snprintf(dispatch.worker_instance_id,
             sizeof(dispatch.worker_instance_id), "%s",
             assignment->value.worker_instance_id);
    dispatch.worker_connection_generation =
        assignment->value.worker_connection_generation;
    snprintf(dispatch.room_id, sizeof(dispatch.room_id), "%s",
             assignment->value.room_id);
    snprintf(dispatch.call_id, sizeof(dispatch.call_id), "%s",
             assignment->value.call_id);
    dispatch.call_generation = assignment->value.call_generation;
    dispatch.expected_room_version = assignment->room_version;
    snprintf(dispatch.content_package, sizeof(dispatch.content_package), "%s",
             a->content_package);
    dispatch.deadline_timeout_ms = a->dispatch_deadline_ms;
    return ivr_room_bridge_dispatch_call_v2(a->bridge, &dispatch);
}

/* ------------------------------------------------------------------ */
/* command application (authoritative aggregate)                       */
/* ------------------------------------------------------------------ */

static ivr_status_t ivr_control_apply_join(ivr_control_adapter_t *a,
                                       const ivr_room_command_t *cmd,
                                       ivr_room_command_result_t *result) {
    turbo_participant_role_t role = ivr_control_role_for(cmd->participant_role);
    if (role == 0) {
        result->status_code = IVR_EINVAL;
        snprintf(result->error_message, sizeof(result->error_message),
                 "unsupported participant_role '%s'", cmd->participant_role);
        return IVR_OK;
    }
    if (ivr_control_room_version(a->service, cmd->room_id) == 0) {
        result->status_code = IVR_ESTATE;
        snprintf(result->error_message, sizeof(result->error_message),
                 "room not found: %s", cmd->room_id);
        return IVR_OK;
    }
    /* Idempotent join: an existing participant with the same role is a
       replay of a committed fact, not a new mutation. */
    turbo_room_participant_summary_t existing;
    if (turbo_room_service_get_participant_summary(a->service, cmd->room_id,
                                                   cmd->call_id,
                                                   &existing) == 0) {
        if (existing.role != role) {
            result->status_code = IVR_ESTATE;
            snprintf(result->error_message, sizeof(result->error_message),
                     "participant %s already joined with a different role",
                     cmd->call_id);
            return IVR_OK;
        }
        uint64_t seq = ivr_control_seq_current(a, cmd);
        if (seq == 0) {
            seq = ivr_control_seq_next(a, cmd); /* entry evicted: resume tracking */
        }
        result->status_code = 0;
        result->room_version = ivr_control_room_version(a->service, cmd->room_id);
        result->sequence = seq;
        return IVR_OK;
    }
    uint64_t seq = ivr_control_seq_next(a, cmd);
    if (seq == 0) {
        result->status_code = IVR_ENOSPC;
        snprintf(result->error_message, sizeof(result->error_message),
                 "per-call sequence table full");
        return IVR_OK;
    }
    turbo_room_participant_config_t participant;
    memset(&participant, 0, sizeof(participant));
    participant.participant_id = cmd->call_id;
    participant.call_generation = cmd->call_generation;
    participant.user_id = "";
    participant.display_name = cmd->call_id;
    participant.role = role;
    if (turbo_room_service_add_participant(a->service, cmd->room_id,
                                           &participant) != 0) {
        ivr_control_seq_rollback(a, cmd);
        result->status_code = IVR_ESTATE;
        snprintf(result->error_message, sizeof(result->error_message),
                 "add_participant failed for %s in room %s", cmd->call_id,
                 cmd->room_id);
        return IVR_OK;
    }
    result->status_code = 0;
    result->room_version = ivr_control_room_version(a->service, cmd->room_id);
    result->sequence = seq;
    return IVR_OK;
}

static ivr_status_t ivr_control_apply_leave(ivr_control_adapter_t *a,
                                        const ivr_room_command_t *cmd,
                                        ivr_room_command_result_t *result) {
    turbo_room_participant_summary_t existing;
    if (turbo_room_service_get_participant_summary(a->service, cmd->room_id,
                                                   cmd->call_id,
                                                   &existing) != 0) {
        result->status_code = IVR_ESTATE;
        snprintf(result->error_message, sizeof(result->error_message),
                 "no participant %s in room %s", cmd->call_id, cmd->room_id);
        return IVR_OK;
    }
    uint64_t seq = ivr_control_seq_next(a, cmd);
    if (seq == 0) {
        result->status_code = IVR_ENOSPC;
        snprintf(result->error_message, sizeof(result->error_message),
                 "per-call sequence table full");
        return IVR_OK;
    }
    if (turbo_room_service_remove_participant(a->service, cmd->room_id,
                                              cmd->call_id) != 0) {
        ivr_control_seq_rollback(a, cmd);
        result->status_code = IVR_ESTATE;
        snprintf(result->error_message, sizeof(result->error_message),
                 "remove_participant failed for %s in room %s", cmd->call_id,
                 cmd->room_id);
        return IVR_OK;
    }
    result->status_code = 0;
    result->room_version = ivr_control_room_version(a->service, cmd->room_id);
    result->sequence = seq;
    return IVR_OK;
}

static ivr_status_t ivr_control_apply_snapshot(ivr_control_adapter_t *a,
                                           const ivr_room_command_t *cmd,
                                           ivr_room_command_result_t *result) {
    uint64_t version = ivr_control_room_version(a->service, cmd->room_id);
    if (version == 0) {
        result->status_code = IVR_ESTATE;
        snprintf(result->error_message, sizeof(result->error_message),
                 "room not found: %s", cmd->room_id);
        return IVR_OK;
    }
    result->status_code = 0;
    result->room_version = version;
    result->sequence = ivr_control_seq_current(a, cmd);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_apply(ivr_control_adapter_t *adapter,
                                   const ivr_room_command_t *command,
                                   ivr_room_command_result_t *result) {
    if (!adapter || !command || !result) {
        return IVR_EINVAL;
    }
    memset(result, 0, sizeof(*result));
    if (strcmp(command->command, "conference.join") == 0 ||
        strcmp(command->command, "conference.leave") == 0 ||
        strcmp(command->command, "get_snapshot") == 0) {
        /* Command authorization: a connected worker cannot bypass the
           configured tenant/room/call scope or content capability ACL.
           A denied command never advances the authoritative room; the reply
           still reports the current (unchanged) version for observability. */
        if (!ivr_control_adapter_authorize(adapter, command, result)) {
            result->room_version =
                ivr_control_room_version(adapter->service, command->room_id);
            return IVR_OK;
        }
    }
    if (strcmp(command->command, "conference.join") == 0) {
        return ivr_control_apply_join(adapter, command, result);
    }
    if (strcmp(command->command, "conference.leave") == 0) {
        return ivr_control_apply_leave(adapter, command, result);
    }
    if (strcmp(command->command, "get_snapshot") == 0) {
        return ivr_control_apply_snapshot(adapter, command, result);
    }
    if (strcmp(command->command, "worker.sync") == 0 ||
        strcmp(command->command, "worker.sync.v2") == 0 ||
        strcmp(command->command, "worker.heartbeat") == 0) {
        result->status_code =
            ivr_control_adapter_register_worker(adapter, command);
        if (result->status_code != IVR_OK) {
            snprintf(result->error_message, sizeof(result->error_message),
                     "worker registration failed for %s", command->worker_id);
        }
        return IVR_OK;
    }
    result->status_code = IVR_EINVAL;
    snprintf(result->error_message, sizeof(result->error_message),
             "unknown command: %s", command->command);
    return IVR_OK;
}

/* ------------------------------------------------------------------ */
/* bridge host handler                                                 */
/* ------------------------------------------------------------------ */

static uint64_t ivr_control_adapter_get_room_version(void *ctx,
                                                 const char *room_id) {
    ivr_control_adapter_t *a = (ivr_control_adapter_t *)ctx;
    return a ? ivr_control_room_version(a->service, room_id) : 0;
}

/* Called with seq_lock held, returns with it held. The route remains
   occupied while the callback is in flight. Only delivery is retried; the
   authenticated result and resource accounting are already committed. */
static void ivr_control_dialog_deliver_result_locked(
    ivr_control_adapter_t *adapter, ivr_control_dialog_route_t *route) {
    if (!route->result_pending || route->result_delivering) return;
    const ivr_media_command_result_t result = route->pending_result;
    route->result_delivering = 1;
    ivr_mutex_unlock(&adapter->seq_lock);
    const ivr_status_t status = adapter->media_observer.on_media_result(
        adapter->media_observer.context, &result);
    ivr_mutex_lock(&adapter->seq_lock);
    route->result_delivering = 0;
    if (status != IVR_OK) return;
    if (route->state == IVR_CONTROL_DIALOG_RETIRED) {
        memset(route, 0, sizeof(*route));
        --adapter->dialog_count;
    } else {
        route->result_pending = 0;
        memset(&route->pending_result, 0, sizeof(route->pending_result));
        ivr_control_dialog_clear_operation(route);
    }
}

static ivr_status_t ivr_control_adapter_on_media_result(
    void *ctx, const ivr_media_command_result_t *result) {
    ivr_control_adapter_t *adapter = (ivr_control_adapter_t *)ctx;
    if (!adapter || !result || !adapter->media_observer.on_media_result) {
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&adapter->seq_lock);
    ivr_control_dialog_route_t *route = ivr_control_dialog_find_locked(
        adapter, result->tenant_id, result->provider_session_id,
        result->dialog_id);
    ivr_control_worker_entry_t *worker =
        route ? ivr_control_worker_find_locked(adapter, route->worker_id) : NULL;
    if (!route || !worker || route->result_pending ||
        route->call_generation != result->call_generation ||
        strcmp(route->room_id, result->room_id) != 0 ||
        strcmp(route->call_id, result->call_id) != 0 ||
        strcmp(route->worker_id, result->worker_id) != 0 ||
        strcmp(worker->value.instance_id, route->worker_instance_id) != 0 ||
        worker->value.connection_generation !=
            route->worker_connection_generation ||
        (route->state != IVR_CONTROL_DIALOG_OPENING &&
         route->state != IVR_CONTROL_DIALOG_ACTIVE &&
         route->state != IVR_CONTROL_DIALOG_CLOSING) ||
        !ivr_control_dialog_matches_operation(
            route, result->message_id, result->operation_generation) ||
        (result->status_code == IVR_EDETACH_UNCONFIRMED &&
         route->pending_operation_kind != IVR_MEDIA_COMMAND_SESSION_CLOSE)) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    if (route->state == IVR_CONTROL_DIALOG_OPENING) {
        if (worker->value.reserved_sessions == 0 ||
            (result->status_code == IVR_OK &&
             worker->value.active_sessions >= worker->value.max_sessions)) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return IVR_EVERSION;
        }
        worker->value.reserved_sessions--;
        if (result->status_code == IVR_OK) {
            worker->value.active_sessions++;
            route->state = IVR_CONTROL_DIALOG_ACTIVE;
        } else {
            route->state = IVR_CONTROL_DIALOG_RETIRED;
        }
    } else if (route->state == IVR_CONTROL_DIALOG_CLOSING) {
        if (result->status_code == IVR_OK ||
            result->status_code == IVR_EDETACH_UNCONFIRMED) {
            /* In both cases the exact worker slot is retired. A failed
               remote detach is still forwarded as failure, never ACTIVE. */
            if (worker->value.active_sessions > 0) {
                worker->value.active_sessions--;
            }
            route->state = IVR_CONTROL_DIALOG_RETIRED;
        } else {
            route->state = IVR_CONTROL_DIALOG_ACTIVE;
        }
    } else {
        if (result->status_code == IVR_OK &&
            route->pending_operation_kind ==
                IVR_MEDIA_COMMAND_INPUT_START) {
            snprintf(route->active_input_id,
                     sizeof(route->active_input_id), "%s",
                     route->pending_input_id);
            route->active_input_generation =
                route->pending_input_generation;
        } else if (result->status_code == IVR_OK &&
                   (route->pending_operation_kind == IVR_MEDIA_COMMAND_CANCEL ||
                    route->pending_operation_kind == IVR_MEDIA_COMMAND_INPUT_STOP)) {
            route->active_input_id[0] = '\0';
            route->active_input_generation = 0;
        }
    }
    if (route->reconciliation_only) {
        if (route->state == IVR_CONTROL_DIALOG_RETIRED) {
            memset(route, 0, sizeof(*route));
            --adapter->dialog_count;
        } else {
            ivr_control_dialog_clear_operation(route);
        }
    } else {
        route->pending_result = *result;
        route->result_pending = 1;
        ivr_control_dialog_deliver_result_locked(adapter, route);
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    /* Receipt succeeded even if the observer is backpressured: the result
       now belongs to the route, not to the transport callback. */
    return IVR_OK;
}

/* Recovered outcomes belong to the reconciliation owner, not the ordinary
   operation path. A different delivery epoch may repeat the same original
   observation if its receipt was lost. Do not update live resource counts
   or invoke on_media_result here. */
static ivr_status_t ivr_control_adapter_on_media_recovery(
    void *ctx, const ivr_media_command_result_t *result) {
    ivr_control_adapter_t *adapter = (ivr_control_adapter_t *)ctx;
    if (!adapter || !result || !adapter->media_observer.on_media_recovery)
        return IVR_ESTATE;

    ivr_mutex_lock(&adapter->seq_lock);
    ivr_control_worker_entry_t *worker =
        ivr_control_worker_find_locked(adapter, result->worker_id);
    if (!worker || strcmp(worker->value.instance_id, result->worker_instance_id) != 0 ||
        worker->value.connection_generation != result->delivery_epoch ||
        result->origin_epoch == 0u || result->origin_epoch >= result->delivery_epoch ||
        ivr_control_worker_effective_state(&worker->value,
            ivr_control_now_ms(adapter)) != IVR_CONTROL_WORKER_RECONCILING ||
        worker->value.pending_recovery_results == 0u ||
        !ivr_control_acl_worker_allows_snapshot(
            adapter, &worker->value, result->room_id, result->call_id,
            adapter->content_package)) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    if (worker->last_recovery_valid &&
        strcmp(worker->last_recovery.message_id, result->message_id) == 0) {
        const ivr_status_t rc = ivr_media_recovery_equal(
            &worker->last_recovery, result) ? IVR_OK : IVR_EVERSION;
        ivr_mutex_unlock(&adapter->seq_lock);
        return rc;
    }
    if (worker->recovery_delivering ||
        ivr_control_worker_has_old_routes_locked(adapter, result->worker_id,
            result->worker_instance_id, result->delivery_epoch)) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EBUSY;
    }
    worker->recovery_delivering = 1;
    ivr_mutex_unlock(&adapter->seq_lock);

    const ivr_status_t rc = adapter->media_observer.on_media_recovery(
        adapter->media_observer.context, result);
    ivr_mutex_lock(&adapter->seq_lock);
    /* Replacement of this worker process/slot is prohibited during admission.
       A newer connection epoch of the same process preserves the fact. */
    if (rc == IVR_OK) {
        worker->last_recovery = *result;
        worker->last_recovery_valid = 1;
    }
    worker->recovery_delivering = 0;
    ivr_mutex_unlock(&adapter->seq_lock);
    return rc;
}

static ivr_status_t ivr_control_adapter_on_media_event(
    void *ctx, const ivr_media_event_t *event) {
    ivr_control_adapter_t *adapter = (ivr_control_adapter_t *)ctx;
    if (!adapter || !event || !adapter->media_observer.on_media_event) {
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&adapter->seq_lock);
    ivr_control_dialog_route_t *route = ivr_control_dialog_find_locked(
        adapter, event->tenant_id, event->provider_session_id,
        event->dialog_id);
    ivr_control_worker_entry_t *worker =
        route ? ivr_control_worker_find_locked(adapter, route->worker_id) : NULL;
    if (!route || route->state != IVR_CONTROL_DIALOG_ACTIVE || !worker ||
        route->call_generation != event->call_generation ||
        strcmp(route->room_id, event->room_id) != 0 ||
        strcmp(route->call_id, event->call_id) != 0 ||
        strcmp(route->worker_id, event->worker_id) != 0 ||
        strcmp(worker->value.instance_id, route->worker_instance_id) != 0 ||
        worker->value.connection_generation !=
            route->worker_connection_generation) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    return adapter->media_observer.on_media_event(
        adapter->media_observer.context, event);
}

static ivr_status_t ivr_control_adapter_on_inventory_page(
    void *ctx, const ivr_worker_inventory_envelope_t *result) {
    ivr_control_adapter_t *adapter = (ivr_control_adapter_t *)ctx;
    ivr_control_worker_entry_t *worker;
    if (!adapter || !result ||
        !adapter->inventory_observer.on_inventory_page) {
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&adapter->seq_lock);
    worker = ivr_control_worker_find_locked(adapter, result->worker_id);
    if (!worker) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return IVR_EVERSION;
    }
    for (uint32_t i = 0; i < result->page.count; ++i) {
        const ivr_worker_inventory_record_t *record =
            &result->page.records[i];
        if (strcmp(record->worker_id, worker->value.worker_id) != 0 ||
            strcmp(record->worker_instance_id,
                   worker->value.instance_id) != 0 ||
            record->worker_epoch != worker->value.connection_generation) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return IVR_EVERSION;
        }
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    return adapter->inventory_observer.on_inventory_page(
        adapter->inventory_observer.context, result);
}

static ivr_status_t ivr_control_adapter_on_dispatch_result(
    void *ctx, const ivr_dispatch_result_t *result) {
    ivr_control_adapter_t *a = (ivr_control_adapter_t *)ctx;
    ivr_control_assignment_t assignment;
    char causation_id[128];
    uint64_t room_version = 0;
    uint64_t sequence = 0;
    int should_publish = 0;
    int is_current_attempt = 0;
    ivr_control_attempt_record_t *attempt = NULL;
    if (!a || !result) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry = ivr_control_assignment_find_result_locked(
        a, result, &attempt, &is_current_attempt);
    if (!entry ||
        strcmp(entry->value.room_id, result->room_id) != 0 ||
        strcmp(entry->value.call_id, result->call_id) != 0 ||
        entry->value.call_generation != result->call_generation) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_ESTATE;
    }
    if (result->wire_version == 2u && attempt && !is_current_attempt) {
        if (strcmp(attempt->worker_id, result->worker_id) != 0 ||
            strcmp(attempt->worker_instance_id,
                   result->worker_instance_id) != 0 ||
            attempt->worker_connection_generation !=
                result->worker_connection_generation) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        if (result->status_code != IVR_OK ||
            attempt->cleanup_state != IVR_CONTROL_CLEANUP_NONE) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
        ivr_control_worker_entry_t *stale_worker =
            ivr_control_worker_find_locked(a, attempt->worker_id);
        if (!stale_worker ||
            strcmp(stale_worker->value.instance_id,
                   attempt->worker_instance_id) != 0 ||
            stale_worker->value.connection_generation !=
                attempt->worker_connection_generation ||
            stale_worker->value.max_sessions != result->max_sessions ||
            stale_worker->value.active_sessions >=
                stale_worker->value.max_sessions ||
            UINT64_MAX - ivr_control_now_ms(a) < a->dispatch_deadline_ms) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        int written = snprintf(attempt->cleanup_release_message_id,
                               sizeof(attempt->cleanup_release_message_id),
                               "release-late-%s", attempt->attempt_id);
        if (written <= 0 ||
            (size_t)written >=
                sizeof(attempt->cleanup_release_message_id)) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_ENOSPC;
        }
        stale_worker->value.active_sessions++;
        attempt->cleanup_state = IVR_CONTROL_CLEANUP_PENDING;
        attempt->cleanup_deadline_at_ms =
            ivr_control_now_ms(a) + a->dispatch_deadline_ms;
        assignment = entry->value;
        snprintf(assignment.worker_id, sizeof(assignment.worker_id), "%s",
                 attempt->worker_id);
        snprintf(assignment.release_message_id,
                 sizeof(assignment.release_message_id), "%s",
                 attempt->cleanup_release_message_id);
        ivr_mutex_unlock(&a->seq_lock);
        return ivr_room_bridge_release_call(
            a->bridge, assignment.worker_id, assignment.release_message_id,
            assignment.room_id, assignment.call_id,
            assignment.call_generation, "stale.dispatch.accepted");
    }
    if (strcmp(entry->value.worker_id, result->worker_id) != 0) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_ESTATE;
    }
    if (result->wire_version == 2u &&
        (strcmp(entry->value.assignment_id, result->assignment_id) != 0 ||
         strcmp(entry->value.attempt_id, result->attempt_id) != 0 ||
         strcmp(entry->value.worker_instance_id,
                result->worker_instance_id) != 0 ||
         entry->value.worker_connection_generation !=
             result->worker_connection_generation)) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_EVERSION;
    }
    ivr_control_worker_entry_t *result_worker =
        ivr_control_worker_find_locked(a, entry->value.worker_id);
    if (!result_worker ||
        strcmp(result_worker->value.instance_id,
               entry->value.worker_instance_id) != 0 ||
        result_worker->value.connection_generation !=
            entry->value.worker_connection_generation ||
        (result->wire_version == 2u &&
         (result_worker->value.protocol_version != 2u ||
          result->max_sessions != result_worker->value.max_sessions))) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_EVERSION;
    }
    if (entry->value.state == IVR_CONTROL_ASSIGNMENT_REJECTED &&
        (strcmp(entry->value.error_code, "dispatch_timeout") == 0 ||
         strcmp(entry->value.error_code, "dispatch_cancelled") == 0)) {
        if (result->status_code != IVR_OK) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
        ivr_control_worker_entry_t *worker = ivr_control_worker_find_locked(
            a, entry->value.worker_id);
        if (!worker ||
            strcmp(worker->value.instance_id,
                   entry->value.worker_instance_id) != 0 ||
            worker->value.connection_generation !=
                entry->value.worker_connection_generation ||
            worker->value.active_sessions >= worker->value.max_sessions) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        int written = snprintf(entry->value.release_message_id,
                               sizeof(entry->value.release_message_id),
                               "release-late-%s", result->message_id);
        if (written <= 0 ||
            (size_t)written >= sizeof(entry->value.release_message_id)) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_ENOSPC;
        }
        worker->value.active_sessions++;
        entry->value.state = IVR_CONTROL_ASSIGNMENT_RELEASING;
        uint64_t now_ms = ivr_control_now_ms(a);
        if (UINT64_MAX - now_ms < a->dispatch_deadline_ms) {
            worker->value.active_sessions--;
            entry->value.state = IVR_CONTROL_ASSIGNMENT_REJECTED;
            entry->value.release_message_id[0] = '\0';
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_ESTATE;
        }
        entry->value.release_deadline_at_ms =
            now_ms + a->dispatch_deadline_ms;
        entry->value.status_code = IVR_OK;
        entry->value.error_code[0] = '\0';
        entry->value.error_message[0] = '\0';
        assignment = entry->value;
        ivr_mutex_unlock(&a->seq_lock);
        return ivr_room_bridge_release_call(
            a->bridge, assignment.worker_id,
            assignment.release_message_id, assignment.room_id,
            assignment.call_id, assignment.call_generation,
            "dispatch.accepted_after_deadline");
    }
    if (entry->retry_pending && result->status_code != IVR_OK) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_OK;
    }
    ivr_control_assignment_state_t next_state =
        result->status_code == IVR_OK ? IVR_CONTROL_ASSIGNMENT_ACCEPTED
                                      : IVR_CONTROL_ASSIGNMENT_REJECTED;
    int was_pending = entry->value.state == IVR_CONTROL_ASSIGNMENT_PENDING;
    if (entry->value.state != IVR_CONTROL_ASSIGNMENT_PENDING &&
        (entry->value.state != next_state ||
         entry->value.status_code != result->status_code)) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_ESTATE;
    }
    if (was_pending) {
        ivr_control_worker_entry_t *worker =
            ivr_control_worker_find_locked(a, entry->value.worker_id);
        if (!worker ||
            strcmp(worker->value.instance_id,
                   entry->value.worker_instance_id) != 0 ||
            worker->value.connection_generation !=
                entry->value.worker_connection_generation ||
            worker->value.reserved_sessions == 0 ||
            (next_state == IVR_CONTROL_ASSIGNMENT_ACCEPTED &&
             worker->value.active_sessions >= worker->value.max_sessions)) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        worker->value.reserved_sessions--;
        if (next_state == IVR_CONTROL_ASSIGNMENT_ACCEPTED) {
            worker->value.active_sessions++;
        }
    }
    if (was_pending && result->wire_version == 2u &&
        next_state == IVR_CONTROL_ASSIGNMENT_REJECTED &&
        entry->value.attempt_count < a->dispatch_max_attempts) {
        entry->retry_pending = 1;
        next_state = IVR_CONTROL_ASSIGNMENT_PENDING;
    }
    entry->value.state = next_state;
    entry->value.status_code = result->status_code;
    snprintf(entry->value.error_code, sizeof(entry->value.error_code), "%s",
             result->error_code);
    snprintf(entry->value.error_message, sizeof(entry->value.error_message),
             "%s", result->error_message);
    if (a->events_enabled && next_state == IVR_CONTROL_ASSIGNMENT_ACCEPTED &&
        !entry->event_published && entry->room_version > 0 &&
        entry->sequence > 0) {
        assignment = entry->value;
        snprintf(causation_id, sizeof(causation_id), "%s",
                 entry->causation_id);
        room_version = entry->room_version;
        sequence = entry->sequence;
        should_publish = 1;
    }
    ivr_mutex_unlock(&a->seq_lock);

    if (should_publish) {
        char event_id[160];
        snprintf(event_id, sizeof(event_id), "event-%s", assignment.message_id);
        if (ivr_room_bridge_publish_participant_joined(
                a->bridge, event_id, causation_id, assignment.worker_id,
                assignment.room_id, assignment.call_id,
                assignment.call_generation, room_version, sequence,
                assignment.call_id, "caller") != IVR_OK) {
            return IVR_ESTATE;
        }
        ivr_mutex_lock(&a->seq_lock);
        entry = ivr_control_assignment_find_locked(a, result->message_id);
        if (entry) {
            entry->event_published = 1;
        }
        ivr_mutex_unlock(&a->seq_lock);
    }
    return IVR_OK;
}

static ivr_status_t ivr_control_adapter_on_release_result(
    void *ctx, const ivr_release_result_t *result) {
    ivr_control_adapter_t *a = (ivr_control_adapter_t *)ctx;
    if (!a || !result) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry = NULL;
    ivr_control_attempt_record_t *cleanup_attempt = NULL;
    for (uint32_t i = 0; i < a->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *candidate = &a->assignments[i];
        if (candidate->valid) {
            for (uint32_t j = 0; j < candidate->value.attempt_count; j++) {
                ivr_control_attempt_record_t *attempt = &candidate->attempts[j];
                if (attempt->cleanup_state != IVR_CONTROL_CLEANUP_NONE &&
                    strcmp(attempt->cleanup_release_message_id,
                           result->message_id) == 0) {
                    entry = candidate;
                    cleanup_attempt = attempt;
                    break;
                }
            }
        }
        if (cleanup_attempt) {
            break;
        }
        if (candidate->valid &&
            candidate->value.state == IVR_CONTROL_ASSIGNMENT_RELEASING &&
            strcmp(candidate->value.release_message_id,
                   result->message_id) == 0) {
            entry = candidate;
            break;
        }
    }
    if (cleanup_attempt) {
        if (strcmp(cleanup_attempt->worker_id, result->worker_id) != 0 ||
            strcmp(entry->value.room_id, result->room_id) != 0 ||
            strcmp(entry->value.call_id, result->call_id) != 0 ||
            entry->value.call_generation != result->call_generation) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_ESTATE;
        }
        if (cleanup_attempt->cleanup_state == IVR_CONTROL_CLEANUP_COMPLETE) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_OK;
        }
        if (result->status_code == IVR_OK) {
            ivr_control_worker_entry_t *worker =
                ivr_control_worker_find_locked(a, cleanup_attempt->worker_id);
            if (!worker ||
                strcmp(worker->value.instance_id,
                       cleanup_attempt->worker_instance_id) != 0 ||
                worker->value.connection_generation !=
                    cleanup_attempt->worker_connection_generation) {
                ivr_mutex_unlock(&a->seq_lock);
                return IVR_EVERSION;
            }
            if (worker->value.active_sessions > 0) {
                worker->value.active_sessions--;
            }
            cleanup_attempt->cleanup_state = IVR_CONTROL_CLEANUP_COMPLETE;
            cleanup_attempt->cleanup_deadline_at_ms = 0;
        } else {
            cleanup_attempt->cleanup_deadline_at_ms = ivr_control_now_ms(a);
        }
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_OK;
    }
    if (!entry || strcmp(entry->value.worker_id, result->worker_id) != 0 ||
        strcmp(entry->value.room_id, result->room_id) != 0 ||
        strcmp(entry->value.call_id, result->call_id) != 0 ||
        entry->value.call_generation != result->call_generation) {
        ivr_mutex_unlock(&a->seq_lock);
        return IVR_ESTATE;
    }
    if (result->status_code == IVR_OK) {
        ivr_control_worker_entry_t *worker = ivr_control_worker_find_locked(
            a, entry->value.worker_id);
        if (!worker ||
            strcmp(worker->value.instance_id,
                   entry->value.worker_instance_id) != 0 ||
            worker->value.connection_generation !=
                entry->value.worker_connection_generation) {
            ivr_mutex_unlock(&a->seq_lock);
            return IVR_EVERSION;
        }
        if (worker->value.active_sessions > 0) {
            worker->value.active_sessions--;
        }
        memset(entry, 0, sizeof(*entry));
        if (a->assignment_count > 0) {
            a->assignment_count--;
        }
    } else {
        entry->value.state = IVR_CONTROL_ASSIGNMENT_ACCEPTED;
        entry->value.status_code = result->status_code;
        snprintf(entry->value.error_code, sizeof(entry->value.error_code),
                 "%s", result->error_code);
        snprintf(entry->value.error_message,
                 sizeof(entry->value.error_message), "%s",
                 result->error_message);
        entry->value.release_message_id[0] = '\0';
        entry->value.release_deadline_at_ms = 0;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return IVR_OK;
}

static int ivr_control_assignment_mark_worker_lost(ivr_control_adapter_t *a,
                                                uint32_t index) {
    ivr_control_assignment_t assignment;
    ivr_control_worker_snapshot_t worker;
    int worker_matches = 0;
    memset(&assignment, 0, sizeof(assignment));
    memset(&worker, 0, sizeof(worker));
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry = &a->assignments[index];
    if (!entry->valid ||
        entry->value.state != IVR_CONTROL_ASSIGNMENT_ACCEPTED) {
        ivr_mutex_unlock(&a->seq_lock);
        return 0;
    }
    assignment = entry->value;
    ivr_control_worker_entry_t *worker_entry =
        ivr_control_worker_find_locked(a, assignment.worker_id);
    if (worker_entry &&
        strcmp(worker_entry->value.instance_id,
               assignment.worker_instance_id) == 0 &&
        worker_entry->value.connection_generation ==
            assignment.worker_connection_generation) {
        worker = worker_entry->value;
        worker_matches = 1;
    }
    ivr_mutex_unlock(&a->seq_lock);

    int lost = !worker_matches ||
               ivr_control_worker_effective_state(&worker, ivr_control_now_ms(a)) ==
                   IVR_CONTROL_WORKER_EXPIRED ||
               (a->bridge && !ivr_room_bridge_worker_available(
                                 a->bridge, assignment.worker_id));
    if (!lost) {
        return 0;
    }

    ivr_mutex_lock(&a->seq_lock);
    entry = ivr_control_assignment_find_locked(a, assignment.message_id);
    if (entry && entry->value.state == IVR_CONTROL_ASSIGNMENT_ACCEPTED &&
        strcmp(entry->value.worker_id, assignment.worker_id) == 0 &&
        entry->value.worker_connection_generation ==
            assignment.worker_connection_generation) {
        entry->value.state = IVR_CONTROL_ASSIGNMENT_RECOVERING;
        entry->value.status_code = IVR_ECLOSED;
        snprintf(entry->value.error_code, sizeof(entry->value.error_code),
                 "worker_lost");
        snprintf(entry->value.error_message,
                 sizeof(entry->value.error_message),
                 "worker route or lease was lost; fail-closed cleanup pending");
        worker_entry = ivr_control_worker_find_locked(a, assignment.worker_id);
        if (worker_entry &&
            strcmp(worker_entry->value.instance_id,
                   assignment.worker_instance_id) == 0 &&
            worker_entry->value.connection_generation ==
                assignment.worker_connection_generation) {
            worker_entry->value.state = IVR_CONTROL_WORKER_EXPIRED;
        }
        ivr_mutex_unlock(&a->seq_lock);
        return 1;
    }
    ivr_mutex_unlock(&a->seq_lock);
    return 0;
}

static void ivr_control_assignment_recover_worker_loss(ivr_control_adapter_t *a,
                                                    uint32_t index) {
    ivr_control_assignment_t assignment;
    int cleanup_applied;
    int event_published;
    uint64_t terminal_room_version;
    uint64_t terminal_sequence;
    memset(&assignment, 0, sizeof(assignment));
    ivr_mutex_lock(&a->seq_lock);
    ivr_control_assignment_entry_t *entry = &a->assignments[index];
    if (!entry->valid ||
        entry->value.state != IVR_CONTROL_ASSIGNMENT_RECOVERING) {
        ivr_mutex_unlock(&a->seq_lock);
        return;
    }
    assignment = entry->value;
    cleanup_applied = entry->worker_loss_applied;
    event_published = entry->worker_loss_event_published;
    terminal_room_version = entry->room_version;
    terminal_sequence = entry->sequence;
    ivr_mutex_unlock(&a->seq_lock);

    if (!cleanup_applied) {
        if (a->media.release_caller_audio) {
            char media_error[128] = {0};
            if (a->media.release_caller_audio(
                    a->media.context, assignment.room_id, assignment.call_id,
                    media_error, sizeof(media_error)) != IVR_OK) {
                return;
            }
        }
        ivr_room_command_t command;
        turbo_room_participant_summary_t participant;
        uint64_t sequence;
        memset(&command, 0, sizeof(command));
        snprintf(command.room_id, sizeof(command.room_id), "%s",
                 assignment.room_id);
        snprintf(command.call_id, sizeof(command.call_id), "%s",
                 assignment.call_id);
        command.call_generation = assignment.call_generation;
        if (turbo_room_service_get_participant_summary(
                a->service, assignment.room_id, assignment.call_id,
                &participant) == 0) {
            sequence = ivr_control_seq_next(a, &command);
            if (sequence == 0) {
                return;
            }
            if (turbo_room_service_remove_participant(
                    a->service, assignment.room_id, assignment.call_id) != 0) {
                ivr_control_seq_rollback(a, &command);
                return;
            }
        } else {
            sequence = ivr_control_seq_current(a, &command);
        }
        uint64_t room_version =
            ivr_control_room_version(a->service, assignment.room_id);
        if (room_version == 0 || sequence == 0) {
            return;
        }

        ivr_mutex_lock(&a->seq_lock);
        entry = ivr_control_assignment_find_locked(a, assignment.message_id);
        if (!entry ||
            entry->value.state != IVR_CONTROL_ASSIGNMENT_RECOVERING) {
            ivr_mutex_unlock(&a->seq_lock);
            return;
        }
        if (!entry->worker_loss_applied) {
            ivr_control_worker_entry_t *worker =
                ivr_control_worker_find_locked(a, assignment.worker_id);
            if (worker &&
                strcmp(worker->value.instance_id,
                       assignment.worker_instance_id) == 0 &&
                worker->value.connection_generation ==
                    assignment.worker_connection_generation &&
                worker->value.active_sessions > 0) {
                worker->value.active_sessions--;
            }
            entry->room_version = room_version;
            entry->sequence = sequence;
            entry->worker_loss_applied = 1;
        }
        assignment = entry->value;
        cleanup_applied = 1;
        event_published = entry->worker_loss_event_published;
        terminal_room_version = entry->room_version;
        terminal_sequence = entry->sequence;
        ivr_mutex_unlock(&a->seq_lock);
    }

    if (cleanup_applied && a->events_enabled && !event_published) {
        char event_id[192];
        const char *fact_id = assignment.assignment_id[0]
                                  ? assignment.assignment_id
                                  : assignment.message_id;
        int written = snprintf(event_id, sizeof(event_id),
                               "event-worker-lost-%s", fact_id);
        if (written <= 0 || (size_t)written >= sizeof(event_id) ||
            ivr_room_bridge_publish_worker_lost(
                a->bridge, event_id, fact_id, assignment.worker_id,
                assignment.room_id, assignment.call_id,
                assignment.call_generation,
                terminal_room_version, terminal_sequence,
                "worker_lost") != IVR_OK) {
            return;
        }
    }

    ivr_mutex_lock(&a->seq_lock);
    entry = ivr_control_assignment_find_locked(a, assignment.message_id);
    if (entry && entry->value.state == IVR_CONTROL_ASSIGNMENT_RECOVERING &&
        entry->worker_loss_applied) {
        entry->worker_loss_event_published = 1;
        memset(entry, 0, sizeof(*entry));
        if (a->assignment_count > 0) {
            a->assignment_count--;
        }
    }
    ivr_mutex_unlock(&a->seq_lock);
}

/* A worker-loss observation is not a command result. Preserve the exact
   unresolved operation for the reconciliation owner, even if the new
   inventory reports zero resources. */
static int ivr_control_dialog_make_loss_event(
    const ivr_control_dialog_route_t *route, ivr_media_event_t *event) {
    memset(event, 0, sizeof(*event));
    snprintf(event->event_id, sizeof(event->event_id), "%s",
             route->worker_lost_event_id);
    snprintf(event->tenant_id, sizeof(event->tenant_id), "%s", route->tenant_id);
    snprintf(event->provider_session_id, sizeof(event->provider_session_id),
             "%s", route->provider_session_id);
    snprintf(event->dialog_id, sizeof(event->dialog_id), "%s", route->dialog_id);
    snprintf(event->worker_id, sizeof(event->worker_id), "%s", route->worker_id);
    snprintf(event->room_id, sizeof(event->room_id), "%s", route->room_id);
    snprintf(event->call_id, sizeof(event->call_id), "%s", route->call_id);
    event->call_generation = route->call_generation;
    event->sequence = route->call_generation;
    snprintf(event->event_type, sizeof(event->event_type), "%s",
             "provider.media.worker_lost");
    event->occurred_at_ms = route->worker_lost_occurred_at_ms;

    ivr_json_builder_t builder;
    char number[32];
    ivr_json_builder_init(&builder, event->payload_json,
                         sizeof(event->payload_json));
    ivr_json_builder_raw(&builder, "{\"reason\":\"worker_lost\",\"worker_instance_id\":");
    ivr_json_builder_string_cstr(&builder, route->worker_instance_id);
    ivr_json_builder_raw(&builder, ",\"worker_epoch\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)route->worker_connection_generation);
    ivr_json_builder_raw(&builder, number);
    if (route->pending_operation_kind != 0) {
        ivr_json_builder_raw(&builder, ",\"operation_outcome\":\"unknown\",\"operation_message_id\":");
        ivr_json_builder_string_cstr(&builder, route->transition_command_id);
        ivr_json_builder_raw(&builder, ",\"operation_generation\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)route->transition_operation_generation);
        ivr_json_builder_raw(&builder, number);
        ivr_json_builder_raw(&builder, ",\"operation_kind\":");
        snprintf(number, sizeof(number), "%u",
                 (unsigned)route->pending_operation_kind);
        ivr_json_builder_raw(&builder, number);
    }
    ivr_json_builder_raw(&builder, "}");
    return ivr_json_builder_ok(&builder);
}

/* Mark and reserve delivery under seq_lock. The observer runs outside it.
   While admission is FULL, the same immutable loss fact owns this route.
   Neither a simultaneous poll nor an epoch transition can settle it twice. */
static void ivr_control_dialog_recover_worker_loss(
    ivr_control_adapter_t *adapter, uint32_t index, uint64_t now_ms) {
    if (!adapter->media_observer.on_media_event) return;

    ivr_mutex_lock(&adapter->seq_lock);
    ivr_control_dialog_route_t *route = &adapter->dialogs[index];
    if (!route->valid || route->result_pending || route->worker_lost_delivering) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return;
    }
    if (route->state != IVR_CONTROL_DIALOG_WORKER_LOST) {
        ivr_control_worker_entry_t *worker =
            ivr_control_worker_find_locked(adapter, route->worker_id);
        const int same_worker = worker &&
            strcmp(worker->value.instance_id, route->worker_instance_id) == 0 &&
            worker->value.connection_generation == route->worker_connection_generation;
        /* Readiness is not liveness: a healthy registered route can remain
           SYNCED or RECONCILING while inventory is being processed. */
        if (same_worker &&
            ivr_control_worker_effective_state(&worker->value, now_ms) !=
                IVR_CONTROL_WORKER_EXPIRED &&
            (!adapter->bridge || ivr_room_bridge_worker_available(
                 adapter->bridge, route->worker_id))) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return;
        }
        const uint64_t occurred_at_ms = realtime_ms();
        uuid_t event_uuid;
        if (occurred_at_ms == 0 ||
            uuid_v4_generate(event_uuid) != SALTS_OK ||
            uuid_format(event_uuid, route->worker_lost_event_id,
                        sizeof(route->worker_lost_event_id)) != SALTS_OK) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return;
        }
        if (same_worker) {
            if (route->state == IVR_CONTROL_DIALOG_OPENING) {
                if (worker->value.reserved_sessions > 0)
                    --worker->value.reserved_sessions;
            } else if (worker->value.active_sessions > 0) {
                --worker->value.active_sessions;
            }
        }
        route->state = IVR_CONTROL_DIALOG_WORKER_LOST;
        route->worker_lost_occurred_at_ms = occurred_at_ms;
    }
    ivr_media_event_t event;
    if (!ivr_control_dialog_make_loss_event(route, &event)) {
        ivr_mutex_unlock(&adapter->seq_lock);
        return;
    }
    route->worker_lost_delivering = 1;
    ivr_mutex_unlock(&adapter->seq_lock);

    const ivr_status_t status = adapter->media_observer.on_media_event(
        adapter->media_observer.context, &event);
    ivr_mutex_lock(&adapter->seq_lock);
    if (status == IVR_OK) {
        memset(route, 0, sizeof(*route));
        --adapter->dialog_count;
    } else {
        route->worker_lost_delivering = 0;
    }
    ivr_mutex_unlock(&adapter->seq_lock);
}

void ivr_control_adapter_poll(ivr_control_adapter_t *adapter) {
    if (!adapter) {
        return;
    }
    uint64_t now_ms = ivr_control_now_ms(adapter);
    ivr_mutex_lock(&adapter->seq_lock);
    for (uint32_t i = 0; i < adapter->worker_capacity; i++) {
        ivr_control_worker_entry_t *worker = &adapter->workers[i];
        if (worker->valid && !worker->lease_expiry_counted &&
            worker->value.lease_expires_at_ms <= now_ms) {
            worker->lease_expiry_counted = 1;
            worker->value.state = IVR_CONTROL_WORKER_EXPIRED;
            adapter->lease_expired_total++;
        }
    }
    for (uint32_t i = 0; i < adapter->assignment_capacity; i++) {
        ivr_control_assignment_entry_t *entry = &adapter->assignments[i];
        if (!entry->valid ||
            entry->value.state != IVR_CONTROL_ASSIGNMENT_PENDING ||
            entry->value.dispatch_deadline_at_ms == 0 ||
            entry->value.dispatch_deadline_at_ms > now_ms) {
            continue;
        }
        ivr_control_worker_entry_t *worker = ivr_control_worker_find_locked(
            adapter, entry->value.worker_id);
        if (worker &&
            strcmp(worker->value.instance_id,
                   entry->value.worker_instance_id) == 0 &&
            worker->value.connection_generation ==
                entry->value.worker_connection_generation &&
            worker->value.reserved_sessions > 0) {
            worker->value.reserved_sessions--;
        }
        int can_retry =
            worker && worker->value.protocol_version == 2u &&
            entry->value.attempt_count < adapter->dispatch_max_attempts;
        entry->value.state = can_retry ? IVR_CONTROL_ASSIGNMENT_PENDING
                                       : IVR_CONTROL_ASSIGNMENT_REJECTED;
        entry->retry_pending = can_retry;
        entry->value.status_code = IVR_ECLOSED;
        snprintf(entry->value.error_code, sizeof(entry->value.error_code),
                 "dispatch_timeout");
        snprintf(entry->value.error_message,
                 sizeof(entry->value.error_message),
                 "worker dispatch ACK deadline expired");
        adapter->dispatch_timeout_total++;
    }
    ivr_mutex_unlock(&adapter->seq_lock);

    for (uint32_t i = 0; i < adapter->assignment_capacity; i++) {
        (void)ivr_control_assignment_mark_worker_lost(adapter, i);
        ivr_control_assignment_recover_worker_loss(adapter, i);
    }
    for (uint32_t i = 0; i < adapter->dialog_capacity; i++) {
        ivr_mutex_lock(&adapter->seq_lock);
        ivr_control_dialog_deliver_result_locked(adapter, &adapter->dialogs[i]);
        ivr_mutex_unlock(&adapter->seq_lock);
        ivr_control_dialog_recover_worker_loss(adapter, i, now_ms);
    }

    if (!adapter->bridge ||
        UINT64_MAX - now_ms < adapter->dispatch_deadline_ms) {
        return;
    }
    for (uint32_t i = 0; i < adapter->assignment_capacity; i++) {
        ivr_control_assignment_entry_t retry;
        int should_dispatch = 0;
        memset(&retry, 0, sizeof(retry));
        ivr_mutex_lock(&adapter->seq_lock);
        ivr_control_assignment_entry_t *entry = &adapter->assignments[i];
        if (entry->valid && entry->retry_pending) {
            should_dispatch = ivr_control_assignment_prepare_retry_locked(
                adapter, entry, now_ms, adapter->content_package, &retry);
            if (!should_dispatch && entry->retry_pending) {
                entry->retry_pending = 0;
                entry->value.state = IVR_CONTROL_ASSIGNMENT_REJECTED;
            }
        }
        ivr_mutex_unlock(&adapter->seq_lock);
        if (should_dispatch &&
            ivr_control_assignment_send_v2(adapter, &retry) != IVR_OK) {
            ivr_control_worker_release_reservation(
                adapter, retry.value.worker_id,
                retry.value.worker_instance_id,
                retry.value.worker_connection_generation);
            ivr_mutex_lock(&adapter->seq_lock);
            entry = ivr_control_assignment_find_locked(
                adapter, retry.value.message_id);
            if (entry &&
                strcmp(entry->value.attempt_id,
                       retry.value.attempt_id) == 0) {
                entry->retry_pending =
                    entry->value.attempt_count <
                    adapter->dispatch_max_attempts;
                entry->value.state = entry->retry_pending
                                         ? IVR_CONTROL_ASSIGNMENT_PENDING
                                         : IVR_CONTROL_ASSIGNMENT_REJECTED;
                entry->value.status_code = IVR_ESTATE;
                snprintf(entry->value.error_code,
                         sizeof(entry->value.error_code),
                         "dispatch_send_failed");
                snprintf(entry->value.error_message,
                         sizeof(entry->value.error_message),
                         "retry dispatch could not reach worker route");
            }
            ivr_mutex_unlock(&adapter->seq_lock);
        }
    }
    for (uint32_t i = 0; i < adapter->assignment_capacity; i++) {
        for (uint32_t j = 0; j < adapter->dispatch_max_attempts; j++) {
            ivr_control_assignment_t cleanup;
            int should_cleanup = 0;
            memset(&cleanup, 0, sizeof(cleanup));
            ivr_mutex_lock(&adapter->seq_lock);
            ivr_control_assignment_entry_t *entry = &adapter->assignments[i];
            if (entry->valid && j < entry->value.attempt_count) {
                ivr_control_attempt_record_t *attempt = &entry->attempts[j];
                if (attempt->cleanup_state == IVR_CONTROL_CLEANUP_PENDING &&
                    attempt->cleanup_deadline_at_ms <= now_ms) {
                    cleanup = entry->value;
                    snprintf(cleanup.worker_id, sizeof(cleanup.worker_id), "%s",
                             attempt->worker_id);
                    snprintf(cleanup.release_message_id,
                             sizeof(cleanup.release_message_id), "%s",
                             attempt->cleanup_release_message_id);
                    attempt->cleanup_deadline_at_ms =
                        now_ms + adapter->dispatch_deadline_ms;
                    should_cleanup = 1;
                }
            }
            ivr_mutex_unlock(&adapter->seq_lock);
            if (should_cleanup) {
                (void)ivr_room_bridge_release_call(
                    adapter->bridge, cleanup.worker_id,
                    cleanup.release_message_id, cleanup.room_id,
                    cleanup.call_id, cleanup.call_generation,
                    "stale.dispatch.cleanup_retry");
            }
        }
    }
    for (uint32_t i = 0; i < adapter->assignment_capacity; i++) {
        ivr_control_assignment_t retry = {0};
        int should_retry = 0;
        ivr_mutex_lock(&adapter->seq_lock);
        ivr_control_assignment_entry_t *entry = &adapter->assignments[i];
        if (entry->valid &&
            entry->value.state == IVR_CONTROL_ASSIGNMENT_RELEASING &&
            entry->value.release_message_id[0] != '\0' &&
            entry->value.release_deadline_at_ms <= now_ms) {
            retry = entry->value;
            entry->value.release_deadline_at_ms =
                now_ms + adapter->dispatch_deadline_ms;
            adapter->release_timeout_total++;
            should_retry = 1;
        }
        ivr_mutex_unlock(&adapter->seq_lock);
        if (should_retry) {
            (void)ivr_room_bridge_release_call(
                adapter->bridge, retry.worker_id, retry.release_message_id,
                retry.room_id, retry.call_id, retry.call_generation,
                "release.result_timeout");
        }
    }
}

void ivr_control_adapter_get_stats(const ivr_control_adapter_t *adapter,
                               ivr_control_adapter_stats_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!adapter) {
        return;
    }
    ivr_mutex_lock((ivr_mutex_t *)&adapter->seq_lock);
    out->workers = adapter->worker_count;
    out->worker_capacity = adapter->worker_capacity;
    out->worker_high_water = adapter->worker_high_water;
    out->assignments = adapter->assignment_count;
    out->assignment_capacity = adapter->assignment_capacity;
    out->assignment_high_water = adapter->assignment_high_water;
    out->dialogs = adapter->dialog_count;
    for (uint32_t i = 0u; i < adapter->dialog_capacity; ++i) {
        if (adapter->dialogs[i].result_pending) ++out->pending_media_results;
    }
    out->dialog_capacity = adapter->dialog_capacity;
    out->dialog_high_water = adapter->dialog_high_water;
    out->lease_expired_total = adapter->lease_expired_total;
    out->dispatch_timeout_total = adapter->dispatch_timeout_total;
    out->release_timeout_total = adapter->release_timeout_total;
    out->acl_rejects = adapter->acl_rejects;
    ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
    ivr_room_bridge_get_stats(adapter->bridge, &out->bridge);
}

static void ivr_control_adapter_on_tick(void *ctx) {
    ivr_control_adapter_poll((ivr_control_adapter_t *)ctx);
}

static ivr_status_t ivr_control_adapter_on_command(
    void *ctx, const ivr_room_command_t *command,
    ivr_room_command_result_t *result) {
    ivr_control_adapter_t *a = (ivr_control_adapter_t *)ctx;
    if (!a || !command || !result) {
        return IVR_EINVAL;
    }
    if (strcmp(command->command, "conference.join") == 0 ||
        strcmp(command->command, "conference.leave") == 0 ||
        strcmp(command->command, "get_snapshot") == 0) {
        /* Authorize before any reservation, media side effect or aggregate
           mutation: connection success never bypasses the scope ACL. */
        if (!ivr_control_adapter_authorize(a, command, result)) {
            result->room_version =
                ivr_control_room_version(a->service, command->room_id);
            return IVR_OK;
        }
    }
    /* Conference membership is a room-domain mutation only. Typed
       dialog.start/dialog.terminate commands independently create and destroy
       media-worker routes; a room join never starts an IVR session. */
    return ivr_control_adapter_apply(a, command, result);
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

ivr_status_t ivr_control_adapter_create(turbo_room_service_t *service,
                                    const ivr_control_adapter_config_t *config,
                                    ivr_control_adapter_t **out_adapter) {
    if (!service || !config || !out_adapter) {
        return IVR_EINVAL;
    }
    if (config->dispatch_max_attempts >
        IVR_CONTROL_ADAPTER_MAX_DISPATCH_ATTEMPTS) {
        return IVR_EINVAL;
    }
    ivr_control_adapter_t *a = (ivr_control_adapter_t *)calloc(1, sizeof(*a));
    if (!a) {
        return IVR_ENOSPC;
    }
    a->service = service;
    a->media = config->media;
    a->events_enabled = config->bind_port > 0;
    a->media_observer = config->media_observer;
    a->inventory_observer = config->inventory_observer;
    snprintf(a->content_package, sizeof(a->content_package), "%s",
             config->default_content_package
                 ? config->default_content_package
                 : IVR_CONTROL_ADAPTER_DEFAULT_CONTENT_PACKAGE);
    a->seq_capacity = config->seq_capacity ? config->seq_capacity
                                           : IVR_CONTROL_ADAPTER_DEFAULT_SEQ_CAPACITY;
    a->seq_entries =
        (ivr_control_call_seq_t *)calloc(a->seq_capacity, sizeof(*a->seq_entries));
    if (!a->seq_entries) {
        free(a);
        return IVR_ENOSPC;
    }
    a->worker_capacity = config->worker_capacity
                              ? config->worker_capacity
                              : IVR_CONTROL_ADAPTER_DEFAULT_WORKER_CAPACITY;
    a->legacy_worker_max_sessions =
        config->legacy_worker_max_sessions
            ? config->legacy_worker_max_sessions
            : IVR_CONTROL_ADAPTER_DEFAULT_LEGACY_WORKER_MAX_SESSIONS;
    a->worker_lease_ms = config->worker_lease_ms
                             ? config->worker_lease_ms
                             : IVR_CONTROL_ADAPTER_DEFAULT_WORKER_LEASE_MS;
    a->dispatch_deadline_ms =
        config->dispatch_deadline_ms
            ? config->dispatch_deadline_ms
            : IVR_CONTROL_ADAPTER_DEFAULT_DISPATCH_DEADLINE_MS;
    a->dispatch_max_attempts =
        config->dispatch_max_attempts
            ? config->dispatch_max_attempts
            : IVR_CONTROL_ADAPTER_DEFAULT_DISPATCH_MAX_ATTEMPTS;
    a->clock = config->clock;
    a->dedup_retention_ms =
        config->dedup_retention_ms ? config->dedup_retention_ms
                                   : IVR_CONTROL_ADAPTER_DEFAULT_DEDUP_RETENTION_MS;
    if (config->worker_acl_count > IVR_CONTROL_ADAPTER_MAX_WORKER_ACLS) {
        free(a->seq_entries);
        free(a);
        return IVR_EINVAL;
    }
    a->acl_capacity = (uint32_t)config->worker_acl_count;
    if (a->acl_capacity > 0u) {
        uint32_t acl_i;
        a->acls = (ivr_control_acl_entry_t *)calloc(a->acl_capacity,
                                                sizeof(*a->acls));
        if (!a->acls) {
            free(a->seq_entries);
            free(a);
            return IVR_ENOSPC;
        }
        for (acl_i = 0u; acl_i < a->acl_capacity; ++acl_i) {
            const ivr_control_worker_acl_entry_t *src =
                &config->worker_acls[acl_i];
            ivr_control_acl_entry_t *dst = &a->acls[acl_i];
            if (!src->worker_id || src->worker_id[0] == '\0' ||
                strlen(src->worker_id) >= sizeof(dst->worker_id) ||
                (src->tenant_id &&
                 strlen(src->tenant_id) >= sizeof(dst->tenant_id)) ||
                (src->room_scope && !ivr_acl_scope_valid(src->room_scope)) ||
                (src->call_scope && !ivr_acl_scope_valid(src->call_scope)) ||
                (src->content_capabilities &&
                 !ivr_acl_scope_valid(src->content_capabilities))) {
                free(a->acls);
                free(a->seq_entries);
                free(a);
                return IVR_EINVAL;
            }
            snprintf(dst->worker_id, sizeof(dst->worker_id), "%s",
                     src->worker_id);
            snprintf(dst->tenant_id, sizeof(dst->tenant_id), "%s",
                     src->tenant_id ? src->tenant_id : "");
            snprintf(dst->room_scope, sizeof(dst->room_scope), "%s",
                     src->room_scope && src->room_scope[0] ? src->room_scope
                                                           : "*");
            snprintf(dst->call_scope, sizeof(dst->call_scope), "%s",
                     src->call_scope && src->call_scope[0] ? src->call_scope
                                                           : "*");
            snprintf(dst->content_capabilities,
                     sizeof(dst->content_capabilities), "%s",
                     src->content_capabilities &&
                             src->content_capabilities[0]
                         ? src->content_capabilities
                         : "*");
            dst->valid = 1;
            a->acl_count++;
        }
    }
    a->workers = (ivr_control_worker_entry_t *)calloc(a->worker_capacity,
                                                   sizeof(*a->workers));
    if (!a->workers) {
        free(a->acls);
        free(a->seq_entries);
        free(a);
        return IVR_ENOSPC;
    }
    a->assignment_capacity =
        config->assignment_capacity ? config->assignment_capacity
                                    : IVR_CONTROL_ADAPTER_DEFAULT_ASSIGNMENT_CAPACITY;
    a->assignments = (ivr_control_assignment_entry_t *)calloc(
        a->assignment_capacity, sizeof(*a->assignments));
    if (!a->assignments) {
        free(a->acls);
        free(a->workers);
        free(a->seq_entries);
        free(a);
        return IVR_ENOSPC;
    }
    a->dialog_capacity = config->dialog_capacity
                             ? config->dialog_capacity
                             : IVR_CONTROL_ADAPTER_DEFAULT_DIALOG_CAPACITY;
    a->dialogs = (ivr_control_dialog_route_t *)calloc(a->dialog_capacity,
                                                   sizeof(*a->dialogs));
    if (!a->dialogs) {
        free(a->acls);
        free(a->assignments);
        free(a->workers);
        free(a->seq_entries);
        free(a);
        return IVR_ENOSPC;
    }
    if (ivr_mutex_init(&a->seq_lock) != 0) {
        free(a->acls);
        free(a->dialogs);
        free(a->assignments);
        free(a->workers);
        free(a->seq_entries);
        free(a);
        return IVR_ENOSPC;
    }
    if (config->bind_port > 0) {
        ivr_room_bridge_config_t bridge_config;
        memset(&bridge_config, 0, sizeof(bridge_config));
        bridge_config.host =
            config->bind_host ? config->bind_host : "127.0.0.1";
        bridge_config.port = config->bind_port;
        bridge_config.path = config->path;
        bridge_config.tls = config->tls;
        bridge_config.verify_peer_identity = config->verify_peer_identity;
        bridge_config.verify_peer_identity_context =
            config->verify_peer_identity_context;
        /* The worker heartbeat is the liveness signal. When callers leave
           transport timeout unset, keep the bridge alive for at least one
           full lease so the default heartbeat cannot race an idle timeout. */
        bridge_config.timeout_ms =
            config->timeout_ms ? config->timeout_ms : a->worker_lease_ms;
        bridge_config.queue_capacity = config->queue_capacity;
        bridge_config.dedup_capacity = config->dedup_capacity;
        bridge_config.dedup_retention_ms = a->dedup_retention_ms;
        bridge_config.now_ms = a->clock.now_ms;
        bridge_config.now_ctx = a->clock.context;
        bridge_config.handler.context = a;
        bridge_config.handler.get_room_version = ivr_control_adapter_get_room_version;
        bridge_config.handler.on_command = ivr_control_adapter_on_command;
        bridge_config.handler.on_dispatch_result =
            ivr_control_adapter_on_dispatch_result;
        bridge_config.handler.on_release_result =
            ivr_control_adapter_on_release_result;
        bridge_config.handler.on_media_result =
            ivr_control_adapter_on_media_result;
        bridge_config.handler.on_media_recovery =
            ivr_control_adapter_on_media_recovery;
        bridge_config.handler.on_media_event = ivr_control_adapter_on_media_event;
        bridge_config.handler.on_inventory_page =
            ivr_control_adapter_on_inventory_page;
        bridge_config.handler.on_tick = ivr_control_adapter_on_tick;
        if (ivr_room_bridge_create(&bridge_config, &a->bridge) != IVR_OK) {
            ivr_mutex_destroy(&a->seq_lock);
            free(a->acls);
            free(a->dialogs);
            free(a->assignments);
            free(a->workers);
            free(a->seq_entries);
            free(a);
            return IVR_ENOSPC;
        }
    }
    *out_adapter = a;
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_start(ivr_control_adapter_t *adapter) {
    if (!adapter) {
        return IVR_EINVAL;
    }
    if (!adapter->bridge) {
        return IVR_OK; /* no endpoint configured */
    }
    ivr_status_t rc = ivr_room_bridge_start(adapter->bridge);
    if (rc == IVR_OK) {
        adapter->started = 1;
    }
    return rc;
}

ivr_status_t ivr_control_adapter_stop(ivr_control_adapter_t *adapter) {
    ivr_status_t status;
    if (!adapter || !adapter->bridge) {
        return adapter ? IVR_OK : IVR_EINVAL;
    }
    status = ivr_room_bridge_stop(adapter->bridge);
    if (status == IVR_OK) adapter->started = 0;
    return status;
}

ivr_status_t ivr_control_adapter_destroy(ivr_control_adapter_t *adapter) {
    if (!adapter) {
        return IVR_OK;
    }
    if (adapter->bridge &&
        ivr_control_adapter_stop(adapter) != IVR_OK) return IVR_ESTATE;
    ivr_mutex_lock(&adapter->seq_lock);
    for (uint32_t i = 0u; i < adapter->dialog_capacity; ++i) {
        if (adapter->dialogs[i].result_pending ||
            adapter->dialogs[i].state == IVR_CONTROL_DIALOG_WORKER_LOST) {
            ivr_mutex_unlock(&adapter->seq_lock);
            return IVR_EBUSY;
        }
    }
    ivr_mutex_unlock(&adapter->seq_lock);
    if (adapter->bridge) {
        if (ivr_room_bridge_destroy(adapter->bridge) != IVR_OK)
            return IVR_ESTATE;
        adapter->bridge = NULL;
    }
    free(adapter->acls);
    adapter->acls = NULL;
    free(adapter->seq_entries);
    adapter->seq_entries = NULL;
    free(adapter->assignments);
    adapter->assignments = NULL;
    free(adapter->dialogs);
    adapter->dialogs = NULL;
    free(adapter->workers);
    adapter->workers = NULL;
    ivr_mutex_destroy(&adapter->seq_lock);
    free(adapter);
    return IVR_OK;
}

ivr_status_t ivr_control_adapter_get_assignment(
    const ivr_control_adapter_t *adapter, const char *message_id,
    ivr_control_assignment_t *out) {
    if (!adapter || !message_id || !out) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock((ivr_mutex_t *)&adapter->seq_lock);
    const ivr_control_assignment_entry_t *entry =
        ivr_control_assignment_find_locked((ivr_control_adapter_t *)adapter,
                                        message_id);
    if (!entry) {
        ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
        return IVR_ESTATE;
    }
    *out = entry->value;
    ivr_mutex_unlock((ivr_mutex_t *)&adapter->seq_lock);
    return IVR_OK;
}
