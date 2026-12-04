#ifndef ROOM_SERVICE_IVR_CONTROL_ADAPTER_H
#define ROOM_SERVICE_IVR_CONTROL_ADAPTER_H

/**
 * @file ivr_control_adapter.h
 * @brief RoomService-side host adapter for the IVR CHTTP H1 WebSocket bridge.
 *
 * Implements the ivr_room_bridge host handler (get_room_version / on_command)
 * over the authoritative turbo_room_service_t aggregate: conference.join maps
 * to add_participant, conference.leave to remove_participant, get_snapshot to a
 * read-only version/sequence report. Per-call domain sequences (the aggregate
 * has no per-call counter) are tracked here in a bounded table, derived from
 * the aggregate's authoritative state transitions. The bridge stays generic;
 * RoomService owns the state.
 *
 * Command authorization: when worker_acls are configured, every command and
 * every dispatch selection is checked against the worker's tenant/room/call
 * scope and content capability allowlist. A connected worker cannot bypass
 * this check (connection success != command authorization). When no ACL is
 * configured the adapter keeps the legacy allow-all behavior for registered
 * workers.
 */

#include "ivr/ivr_worker.h"
#include "ivr_room_bridge.h"
#include "turbo_room_service.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IVR_CONTROL_ADAPTER_MAX_WORKER_ACLS 32u

typedef struct ivr_control_adapter_s ivr_control_adapter_t;

typedef enum {
    IVR_CONTROL_WORKER_SYNCED = 1,
    IVR_CONTROL_WORKER_READY = 2,
    IVR_CONTROL_WORKER_DRAINING = 3,
    IVR_CONTROL_WORKER_EXPIRED = 4,
    /* A new worker epoch has live resources or unsettled old route facts.
       It is inventory-readable but cannot receive new sessions. */
    IVR_CONTROL_WORKER_RECONCILING = 5
} ivr_control_worker_state_t;

typedef struct {
    char worker_id[128];
    uint32_t protocol_version;
    char instance_id[128];
    uint64_t connection_generation;
    ivr_control_worker_state_t state;
    uint32_t max_sessions;
    uint32_t active_sessions;
    uint32_t reserved_sessions;
    uint32_t pending_recovery_results;
    uint64_t lease_expires_at_ms;
    uint64_t health_generation;
    int health_ready;
    int requires_reconcile;
    char capabilities[256];
} ivr_control_worker_snapshot_t;

/* One configured worker authorization entry (from RoomService [control_ws.workers]).
   Borrowed strings; the adapter copies them during create. */
typedef struct {
    const char *worker_id;
    /* Optional tenant id. When set, the worker is only authorized for
       room_ids equal to the tenant or prefixed "<tenant>/". */
    const char *tenant_id;
    /* "*" or comma-separated exact room ids. */
    const char *room_scope;
    /* "*" or comma-separated exact call ids. */
    const char *call_scope;
    /* "*" or comma-separated content package/capability tokens the worker is
       allowed to serve. */
    const char *content_capabilities;
} ivr_control_worker_acl_entry_t;

typedef struct {
    void *context;
    uint64_t (*now_ms)(void *context);
} ivr_control_clock_ops_t;

typedef struct {
    void *context;
    /* Prepare the authoritative caller-audio subscription before dispatching
       the IVR session. The implementation must select a real track and return
       a specific error instead of guessing a track identifier. */
    ivr_status_t (*prepare_caller_audio)(void *context, const char *room_id,
                                         const char *call_id, char *error,
                                         size_t error_capacity);
    /* Disable/remove the IVR receiver subscription before conference.leave
       removes the caller and its published tracks. Must be idempotent. */
    ivr_status_t (*release_caller_audio)(void *context, const char *room_id,
                                         const char *call_id, char *error,
                                         size_t error_capacity);
} ivr_control_media_ops_t;

/* Upstream media observation boundary. RoomService forwards owning media
   facts through this interface and never interprets them as workflow
   transitions. */
typedef struct {
    void *context;
    /* Borrowed immutable result; IVR_OK means copied/accepted exactly once.
       Any non-OK must mean no acceptance. The adapter retains the same
       result in its bounded route and retries only observer delivery on
       poll, outside seq_lock, with at most one delivery in flight per route.
       A callback must not reenter adapter destruction. */
    ivr_status_t (*on_media_result)(
        void *context, const ivr_media_command_result_t *result);
    /* Explicit owner admission of a recovered original outcome, NOT a
       normal operation completion. IVR_OK means accepted (or already
       accepted by the full original identity); non-OK accepts nothing.
       The observer must match the original command and deduplicate across
       process restart. Absent observer means recovery cannot settle. */
    ivr_status_t (*on_media_recovery)(
        void *context, const ivr_media_command_result_t *result);
    /* Worker-loss observations are retained until IVR_OK (copied/accepted).
       A loss with an outstanding operation has operation_outcome=unknown
       and its original message ID/generation/kind and worker instance/epoch
       in payload_json; this is not an operation completion. */
    ivr_status_t (*on_media_event)(void *context,
                                   const ivr_media_event_t *event);
} ivr_control_media_observer_ops_t;

typedef struct {
    void *context;
    /* Called on the CHTTP H1 WebSocket bridge owner thread after route and worker-epoch
       validation. The callback must copy the owning page if it retains it. */
    ivr_status_t (*on_inventory_page)(
        void *context, const ivr_worker_inventory_envelope_t *result);
} ivr_control_inventory_observer_ops_t;

typedef struct {
    const char *bind_host; /* WebSocket bind address; NULL = "127.0.0.1" */
    int bind_port;         /* <= 0 disables the control WebSocket endpoint */
    uint64_t timeout_ms;   /* 0 = worker lease duration */
    uint32_t queue_capacity; /* bridge cloned-request queue; 0 = 64 */
    uint32_t dedup_capacity; /* bridge message_id cache; 0 = 64 */
    uint64_t dedup_retention_ms; /* bridge replay retention window; 0 = 60000 */
    uint32_t seq_capacity;   /* bounded per-call sequence table; 0 = 256 */
    uint32_t worker_capacity; /* bounded worker.sync registration table; 0 = 64 */
    uint32_t assignment_capacity; /* dispatch ACK table; 0 = 256 */
    uint32_t dialog_capacity; /* typed media dialog routes; 0 = 256 */
    uint32_t legacy_worker_max_sessions; /* V1 compatibility; 0 = 1 */
    uint64_t worker_lease_ms; /* authoritative lease duration; 0 = 15000 */
    uint64_t dispatch_deadline_ms; /* pending ACK deadline; 0 = 5000 */
    uint32_t dispatch_max_attempts; /* bounded V2 attempts; 0 = 3, max = 8 */
    const char *default_content_package; /* dispatched calls; NULL = "conference-greeting" */
    const ivr_control_worker_acl_entry_t *worker_acls; /* NULL = legacy allow-all */
    size_t worker_acl_count;
    ivr_control_media_ops_t media;
    ivr_control_media_observer_ops_t media_observer;
    ivr_control_inventory_observer_ops_t inventory_observer;
    ivr_control_clock_ops_t clock;
    const char *path;
    const cnet_tls_server_config *tls;
    int (*verify_peer_identity)(void *context,
                                const char *certificate_sha256,
                                const char *claimed_identity);
    void *verify_peer_identity_context;
} ivr_control_adapter_config_t;

typedef enum {
    IVR_CONTROL_ASSIGNMENT_PENDING = 1,
    IVR_CONTROL_ASSIGNMENT_ACCEPTED = 2,
    IVR_CONTROL_ASSIGNMENT_REJECTED = 3,
    IVR_CONTROL_ASSIGNMENT_RELEASING = 4,
    IVR_CONTROL_ASSIGNMENT_RECOVERING = 5
} ivr_control_assignment_state_t;

typedef struct {
    char message_id[128];
    char assignment_id[128];
    char attempt_id[128];
    uint32_t attempt_count;
    char worker_id[128];
    char room_id[128];
    char call_id[128];
    uint64_t call_generation;
    ivr_control_assignment_state_t state;
    int status_code;
    char error_code[64];
    char error_message[128];
    char worker_instance_id[128];
    uint64_t worker_connection_generation;
    char release_message_id[128];
    uint64_t dispatch_deadline_at_ms;
    uint64_t release_deadline_at_ms;
} ivr_control_assignment_t;

typedef struct {
    uint32_t workers;
    uint32_t worker_capacity;
    uint32_t worker_high_water;
    uint32_t assignments;
    uint32_t assignment_capacity;
    uint32_t assignment_high_water;
    uint32_t dialogs; /* occupied routes, including retained retired results */
    uint32_t pending_media_results;
    uint32_t dialog_capacity;
    uint32_t dialog_high_water;
    uint64_t lease_expired_total;
    uint64_t dispatch_timeout_total;
    uint64_t release_timeout_total;
    uint64_t acl_rejects; /* scope/capability authorization rejections */
    ivr_room_bridge_stats_t bridge;
} ivr_control_adapter_stats_t;

/* Create the adapter. When bind_port <= 0 no control WebSocket endpoint is created and the
   adapter only hosts the aggregate apply logic (used by tests). */
ivr_status_t ivr_control_adapter_create(turbo_room_service_t *service,
                                    const ivr_control_adapter_config_t *config,
                                    ivr_control_adapter_t **out_adapter);
ivr_status_t ivr_control_adapter_start(ivr_control_adapter_t *adapter);
ivr_status_t ivr_control_adapter_stop(ivr_control_adapter_t *adapter);
/* Stop ingress first. If an authenticated result or worker-loss observation
   is still retained, return EBUSY without destroying the adapter. The owner
   must settle the observer and poll before destruction. External callers
   must quiesce before destroy. */
ivr_status_t ivr_control_adapter_destroy(ivr_control_adapter_t *adapter);

/* Apply one decoded IVR command to the authoritative aggregate and fill the
   result (status_code 0 = applied; negative ivr_status_t error). Pure host
   logic: no CHTTP H1 WebSocket is touched, so it is unit-testable without a peer. */
ivr_status_t ivr_control_adapter_apply(ivr_control_adapter_t *adapter,
                                   const ivr_room_command_t *command,
                                   ivr_room_command_result_t *result);

/* True when the worker_id has completed a worker.sync registration. */
int ivr_control_adapter_worker_registered(const ivr_control_adapter_t *adapter,
                                      const char *worker_id);

/* Read-only copy of one bounded dispatch assignment observation. */
ivr_status_t ivr_control_adapter_get_assignment(
    const ivr_control_adapter_t *adapter, const char *message_id,
    ivr_control_assignment_t *out);

/* Route one upstream media command to the worker that owns the accepted
   (room_id, call_id, call_generation) assignment. The caller must leave
   command->worker_id empty; the adapter derives and stamps the authenticated
   media worker route. On success out_worker_id receives that worker id.
   The command is copied before stamping, so caller-owned storage is unchanged. */
ivr_status_t ivr_control_adapter_send_media_command(
    ivr_control_adapter_t *adapter, const ivr_media_command_t *command,
    char *out_worker_id, size_t out_worker_id_capacity);

/* Send one bounded inventory page request to a registered worker. This is an
   asynchronous control-plane operation; the authenticated page is delivered
   through config.inventory_observer. */
ivr_status_t ivr_control_adapter_request_inventory(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_request_t *request);

/* Copy a bounded worker-registry snapshot without retaining adapter storage.
   If capacity is too small, returns IVR_ENOSPC and sets out_total to the
   required count without returning a partial snapshot. */
ivr_status_t ivr_control_adapter_list_workers(
    const ivr_control_adapter_t *adapter, ivr_control_worker_snapshot_t *out_workers,
    uint32_t capacity, uint32_t *out_count, uint32_t *out_total);

/* Lock-bounded readiness probe used by provider ingress to close the interval
   between worker.sync.v2 admission and the reconcile thread's next poll. */
int ivr_control_adapter_reconcile_required(
    const ivr_control_adapter_t *adapter);

/* Import one exact ACTIVE inventory record into the ephemeral media route
   table. This is idempotent for an identical record and is only legal while
   that worker instance/epoch is reconciling. It does not change the worker's
   reported active_sessions count. */
ivr_status_t ivr_control_adapter_rebind_dialog(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_record_t *record);

/* Promote one fenced worker only after old route facts are accepted and
   every current reported active resource has been rebound or explicitly
   closed. Inventory absence never proves an old remote detach succeeded. */
ivr_status_t ivr_control_adapter_complete_worker_reconcile(
    ivr_control_adapter_t *adapter, const char *worker_id,
    const char *worker_instance_id, uint64_t worker_epoch);

/* Adopt one actual ACTIVE, rebindable inventory record into a private
   cleanup route and send SESSION_CLOSE using operation_generation + 1.
   Opening/closing/unrebindable records are rejected, never promoted.
   Its result updates
   only media-resource bookkeeping and is never forwarded as an Iris command
   completion. The caller must re-query inventory before declaring success. */
ivr_status_t ivr_control_adapter_close_orphan(
    ivr_control_adapter_t *adapter,
    const ivr_worker_inventory_record_t *record, const char *message_id,
    uint64_t deadline_timeout_ms);

/* Thread-safe read-only registry snapshot. Expired leases are reported as
   EXPIRED even before the next owner command arrives. */
ivr_status_t ivr_control_adapter_get_worker(
    const ivr_control_adapter_t *adapter, const char *worker_id,
    ivr_control_worker_snapshot_t *out);

/* Advance deadline state using the configured monotonic clock. Production
   calls this from the bridge owner tick; exposed for deterministic tests. */
void ivr_control_adapter_poll(ivr_control_adapter_t *adapter);

/* Thread-safe, read-only operational snapshot. It does not advance leases or
   assignment deadlines. */
void ivr_control_adapter_get_stats(const ivr_control_adapter_t *adapter,
                               ivr_control_adapter_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ROOM_SERVICE_IVR_CONTROL_ADAPTER_H */
