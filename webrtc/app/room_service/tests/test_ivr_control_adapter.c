/* test_ivr_control_adapter.c - RoomService real-aggregate IVR control WebSocket adapter.
 * Two layers:
 *  1. Pure apply over the authoritative turbo_room_service_t (no CHTTP H1 WebSocket):
 *     conference.join adds a CUSTOMER participant, idempotent replay keeps the
 *     same sequence, role conflict/unknown role fail fast, leave removes the
 *     participant, get_snapshot reports the authoritative version.
 *  2. Live WebSocket client/server round trip over the real aggregate: a join is
 *     applied to the room, message_id retry replays, stale expected version is
 *     rejected (IVR_EVERSION) without mutating the room. */
#include "../../../../internal/turbo_bind_fields.h"
#include "ivr_control_adapter.h"
#include "ivr_control_gateway.h"
#include "ivr_frame.h"
#include "ivr_thread.h"
#include "core/platform.h"
#include "turbomedia_ivr_v2.h"
#include "tinytest.h"
#include <stdatomic.h>
#include <string.h>

#define TEST_CONTROL_WS_PORT 17715

static DataBind *g_codec = NULL;

/* ------------------------------------------------------------------ */
/* decoded result helpers (WebSocket reply messages)                  */
/* ------------------------------------------------------------------ */

static uint8_t g_reply[8192];
static size_t g_reply_len = 0;
static uint8_t g_command[8192];
static size_t g_command_len = 0;
static ivr_mutex_t g_reply_lock;
static int g_reply_ready = 0;
static int g_command_ready = 0;

static void on_reply_cb(void *ctx, const uint8_t *frame, size_t len) {
    ivr_frame_info_t info;
    (void)ctx;
    if (ivr_frame_decode(frame, len, &info) != IVR_OK) {
        return;
    }
    /* This fixture waits for command/sync replies; typed media receipts
       are tested by the bridge receipt test, not this reply buffer. */
    if (info.schema_type_id == IVR_TYPE_MEDIA_RESULT_RECEIPT_V1) return;
    ivr_mutex_lock(&g_reply_lock);
    if (info.kind == IVR_KIND_RESULT && len <= sizeof(g_reply)) {
        memcpy(g_reply, frame, len);
        g_reply_len = len;
        g_reply_ready = 1;
    } else if (info.kind == IVR_KIND_COMMAND && len <= sizeof(g_command)) {
        memcpy(g_command, frame, len);
        g_command_len = len;
        g_command_ready = 1;
    }
    ivr_mutex_unlock(&g_reply_lock);
}

static int wait_reply(int timeout_ms) {
    for (int i = 0; i < timeout_ms / 20; i++) {
        ivr_mutex_lock(&g_reply_lock);
        int ready = g_reply_ready;
        ivr_mutex_unlock(&g_reply_lock);
        if (ready) {
            return 1;
        }
        ivr_thread_sleep_ms(20);
    }
    return 0;
}

static int wait_command(int timeout_ms) {
    for (int i = 0; i < timeout_ms / 20; i++) {
        ivr_mutex_lock(&g_reply_lock);
        int ready = g_command_ready;
        ivr_mutex_unlock(&g_reply_lock);
        if (ready) {
            return 1;
        }
        ivr_thread_sleep_ms(20);
    }
    return 0;
}

static uint64_t reply_u64(const char *field) {
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(g_codec, "IvrCommandResultV1", DATA_BIND_FORMAT_BINARY,
                                  g_reply + IVR_FRAME_HEADER_SIZE,
                                  g_reply_len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return UINT64_MAX;
    }
    const DataBindValue *root = data_bind_object_value(obj);
    const DataBindValue *v = data_bind_value_get(root, field);
    uint64_t out = v ? tm_bind_uint64(v) : UINT64_MAX;
    data_bind_object_free(obj);
    return out;
}

static int reply_i32(const char *field) {
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(g_codec, "IvrCommandResultV1", DATA_BIND_FORMAT_BINARY,
                                  g_reply + IVR_FRAME_HEADER_SIZE,
                                  g_reply_len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return INT32_MAX;
    }
    const DataBindValue *root = data_bind_object_value(obj);
    const DataBindValue *v = data_bind_value_get(root, field);
    int out = v ? tm_bind_int32(v) : INT32_MAX;
    data_bind_object_free(obj);
    return out;
}

static int worker_reply_i32(const char *field) {
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(g_codec, "WorkerSyncResultV1", DATA_BIND_FORMAT_BINARY,
                                  g_reply + IVR_FRAME_HEADER_SIZE,
                                  g_reply_len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return INT32_MAX;
    }
    const DataBindValue *root = data_bind_object_value(obj);
    const DataBindValue *v = data_bind_value_get(root, field);
    int out = v ? tm_bind_int32(v) : INT32_MAX;
    data_bind_object_free(obj);
    return out;
}

/* ------------------------------------------------------------------ */
/* command / aggregate helpers                                         */
/* ------------------------------------------------------------------ */

static void make_command(ivr_room_command_t *cmd, const char *command,
                         const char *call_id, uint64_t generation,
                         const char *participant_role) {
    memset(cmd, 0, sizeof(*cmd));
    snprintf(cmd->message_id, sizeof(cmd->message_id), "mid-%s", call_id);
    snprintf(cmd->worker_id, sizeof(cmd->worker_id), "ivr-worker-test");
    snprintf(cmd->room_id, sizeof(cmd->room_id), "%s", "room-42");
    snprintf(cmd->call_id, sizeof(cmd->call_id), "%s", call_id);
    cmd->call_generation = generation;
    cmd->expected_room_version = 1;
    snprintf(cmd->command, sizeof(cmd->command), "%s", command);
    snprintf(cmd->participant_role, sizeof(cmd->participant_role), "%s",
             participant_role);
}

static turbo_room_service_t *make_service_with_room(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    if (!service) {
        return NULL;
    }
    turbo_room_config_t room_config;
    memset(&room_config, 0, sizeof(room_config));
    room_config.room_id = "room-42";
    room_config.room_type = TURBO_ROOM_TYPE_CONFERENCE;
    if (turbo_room_service_create_room(service, &room_config) != 0) {
        turbo_room_service_destroy(service);
        return NULL;
    }
    return service;
}

static int participant_role_of(turbo_room_service_t *service,
                               const char *call_id,
                               turbo_participant_role_t *role) {
    turbo_room_participant_summary_t summary;
    if (turbo_room_service_get_participant_summary(service, "room-42",
                                                   call_id, &summary) != 0) {
        return -1;
    }
    *role = summary.role;
    return 0;
}

/* ------------------------------------------------------------------ */
/* pure apply (no CHTTP H1 WebSocket peer)                                         */
/* ------------------------------------------------------------------ */

void test_apply_join_leave_snapshot(void) {
    turbo_room_service_t *service = make_service_with_room();
    check_not_null(service);
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_port = 0; /* host logic only */
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &cfg, &adapter), IVR_OK);
    check_not_null(adapter);

    ivr_room_command_t cmd;
    ivr_room_command_result_t result;

    /* conference.join adds a CUSTOMER participant; room created at version 1
       so the first join lands at version 2 with per-call sequence 1. */
    make_command(&cmd, "conference.join", "call-42", 1, "caller");
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_equal((uint64_t)(result.room_version), (uint64_t)(2u));
    check_equal((uint64_t)(result.sequence), (uint64_t)(1u));
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;
    check_equal((int)(participant_role_of(service, "call-42", &role)), (int)(0));
    check_equal((int)(role), (int)(TURBO_PARTICIPANT_ROLE_CUSTOMER));

    /* idempotent replay: same participant/role, no state change, same seq */
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_equal((uint64_t)(result.room_version), (uint64_t)(2u));
    check_equal((uint64_t)(result.sequence), (uint64_t)(1u));

    /* role conflict on an existing participant fails fast */
    make_command(&cmd, "conference.join", "call-42", 1, "agent");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_ESTATE));

    /* unknown role is rejected, never guessed */
    make_command(&cmd, "conference.join", "call-99", 1, "hacker");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EINVAL));
    check_equal((int)(participant_role_of(service, "call-99", &role)), (int)(-1));

    /* get_snapshot is a read-only version/sequence report */
    make_command(&cmd, "get_snapshot", "call-42", 1, "");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_equal((uint64_t)(result.room_version), (uint64_t)(2u));
    check_equal((uint64_t)(result.sequence), (uint64_t)(1u));

    /* conference.leave removes the participant and advances the sequence */
    make_command(&cmd, "conference.leave", "call-42", 1, "");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_equal((uint64_t)(result.sequence), (uint64_t)(2u));
    check_equal((int)(participant_role_of(service, "call-42", &role)), (int)(-1));

    /* leave of a participant that is not there fails fast */
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_ESTATE));

    /* unknown command is rejected */
    make_command(&cmd, "conference.transfer", "call-42", 1, "");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EINVAL));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

void test_apply_room_missing(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &cfg, &adapter), IVR_OK);

    ivr_room_command_t cmd;
    ivr_room_command_result_t result;
    make_command(&cmd, "conference.join", "call-42", 1, "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_ESTATE));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

void test_apply_worker_sync(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_port = 0;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &cfg, &adapter), IVR_OK);
    check_not_null(adapter);

    ivr_room_command_t cmd;
    ivr_room_command_result_t result;
    make_command(&cmd, "worker.sync", "call-42", 1, "");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ivr-worker-01");

    /* first registration records the worker */
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_true(ivr_control_adapter_worker_registered(adapter,
                                                       "ivr-worker-01"));

    /* re-registration is idempotent */
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_true(ivr_control_adapter_worker_registered(adapter,
                                                       "ivr-worker-01"));

    /* empty worker_id is rejected, never guessed */
    cmd.worker_id[0] = '\0';
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EINVAL));
    check_false(ivr_control_adapter_worker_registered(adapter, ""));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

static uint64_t g_fake_now_ms;

static uint64_t fake_now_ms(void *context) {
    (void)context;
    return g_fake_now_ms;
}

static void make_worker_control(ivr_room_command_t *command,
                                const char *command_name,
                                const char *worker_id,
                                const char *instance_id,
                                uint64_t generation) {
    memset(command, 0, sizeof(*command));
    snprintf(command->message_id, sizeof(command->message_id), "status-%s",
             worker_id);
    snprintf(command->worker_id, sizeof(command->worker_id), "%s", worker_id);
    snprintf(command->instance_id, sizeof(command->instance_id), "%s",
             instance_id);
    snprintf(command->command, sizeof(command->command), "%s", command_name);
    command->connection_generation = generation;
    command->max_sessions = 2;
    command->lease_duration_ms = 300;
    snprintf(command->capabilities, sizeof(command->capabilities), "%s",
             "turboxml,control_ws,health.ready");
}

void test_worker_v2_lease_heartbeat_and_stale_generation(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    ivr_control_adapter_config_t config;
    memset(&config, 0, sizeof(config));
    config.worker_capacity = 1;
    config.worker_lease_ms = 300;
    config.clock.now_ms = fake_now_ms;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &config,
                                                      &adapter), IVR_OK);

    ivr_room_command_t command;
    ivr_room_command_result_t result;
    g_fake_now_ms = 10;
    make_worker_control(&command, "worker.sync.v2", "worker-a", "instance-a",
                        7);
    command.health_generation = 1;
    command.health_ready = 0;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));

    ivr_control_worker_snapshot_t snapshot;
    check_equal(ivr_control_adapter_get_worker(adapter, "worker-a",
                                                         &snapshot), IVR_OK);
    check_equal((int)(snapshot.state), (int)(IVR_CONTROL_WORKER_SYNCED));
    check_equal((uint64_t)(snapshot.health_generation), (uint64_t)(1u));
    check_false(snapshot.health_ready);
    check_equal((uint64_t)(snapshot.lease_expires_at_ms), (uint64_t)(310u));
    check_equal((uint32_t)(snapshot.max_sessions), (uint32_t)(2u));

    g_fake_now_ms = 100;
    snprintf(command.command, sizeof(command.command), "%s",
             "worker.heartbeat");
    command.health_generation = 2;
    command.health_ready = 1;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(adapter, "worker-a",
                                                         &snapshot), IVR_OK);
    check_equal((uint64_t)(snapshot.lease_expires_at_ms), (uint64_t)(400u));
    check_equal((int)(snapshot.state), (int)(IVR_CONTROL_WORKER_READY));
    check_equal((uint64_t)(snapshot.health_generation), (uint64_t)(2u));
    check_true(snapshot.health_ready);

    command.connection_generation = 6;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EVERSION));
    command.connection_generation = 7;

    g_fake_now_ms = 401;
    ivr_control_adapter_poll(adapter);
    check_equal(ivr_control_adapter_get_worker(adapter, "worker-a",
                                                         &snapshot), IVR_OK);
    check_equal((int)(snapshot.state), (int)(IVR_CONTROL_WORKER_EXPIRED));
    check_false(ivr_control_adapter_worker_registered(adapter, "worker-a"));
    ivr_control_adapter_stats_t stats;
    ivr_control_adapter_get_stats(adapter, &stats);
    check_equal((uint64_t)(stats.lease_expired_total), (uint64_t)(1u));
    ivr_control_adapter_poll(adapter);
    ivr_control_adapter_get_stats(adapter, &stats);
    check_equal((uint64_t)(stats.lease_expired_total), (uint64_t)(1u));

    g_fake_now_ms = 450;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    g_fake_now_ms = 751;
    ivr_control_adapter_poll(adapter);
    ivr_control_adapter_get_stats(adapter, &stats);
    check_equal((uint64_t)(stats.lease_expired_total), (uint64_t)(2u));

    make_worker_control(&command, "worker.sync.v2", "worker-b", "instance-b",
                        1);
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(
                                      adapter, "worker-a", &snapshot), IVR_ESTATE);
    check_true(ivr_control_adapter_worker_registered(adapter, "worker-b"));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

void test_worker_v2_higher_generation_reconnect_requires_reconcile(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    ivr_control_adapter_config_t config;
    memset(&config, 0, sizeof(config));
    config.worker_capacity = 1;
    config.worker_lease_ms = 300;
    config.clock.now_ms = fake_now_ms;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &config, &adapter), IVR_OK);

    ivr_room_command_t command;
    ivr_room_command_result_t result;
    ivr_control_worker_snapshot_t snapshot;
    g_fake_now_ms = 10;
    make_worker_control(&command, "worker.sync.v2", "worker-a", "instance-a",
                        7);
    command.health_generation = 1;
    command.health_ready = 1;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));

    snprintf(command.command, sizeof(command.command), "%s",
             "worker.heartbeat");
    command.active_sessions = 1;
    g_fake_now_ms = 20;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));

    snprintf(command.command, sizeof(command.command), "%s", "worker.sync.v2");
    command.connection_generation = 8;
    g_fake_now_ms = 30;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(adapter, "worker-a", &snapshot),
                IVR_OK);
    check_equal((uint64_t)(snapshot.connection_generation), (uint64_t)(8u));
    check_equal((int)(snapshot.state), (int)(IVR_CONTROL_WORKER_RECONCILING));
    check_true(snapshot.requires_reconcile);
    check_equal((uint32_t)(snapshot.active_sessions), (uint32_t)(1u));

    command.connection_generation = 7;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EVERSION));
    check_equal(ivr_control_adapter_get_worker(adapter, "worker-a", &snapshot),
                IVR_OK);
    check_equal((uint64_t)(snapshot.connection_generation), (uint64_t)(8u));

    snprintf(command.instance_id, sizeof(command.instance_id), "%s",
             "instance-b");
    command.connection_generation = 9;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_ESTATE));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

void test_fresh_registry_requires_fenced_reconcile_for_active_worker(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    ivr_control_adapter_config_t config;
    memset(&config, 0, sizeof(config));
    config.worker_lease_ms = 300;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &config,
                                                      &adapter), IVR_OK);

    ivr_room_command_t command;
    ivr_room_command_result_t result;
    ivr_control_worker_snapshot_t worker;
    ivr_control_worker_snapshot_t workers[1];
    ivr_worker_inventory_record_t record;
    uint32_t count = 99;
    uint32_t total = 99;
    make_worker_control(&command, "worker.sync.v2", "worker-restart",
                        "instance-restart", 4);
    command.active_sessions = 1;
    check_equal(ivr_control_adapter_apply(adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(
                                      adapter, "worker-restart", &worker), IVR_OK);
    check_equal((int)(worker.state), (int)(IVR_CONTROL_WORKER_RECONCILING));
    check_true(worker.requires_reconcile);
    check_false(ivr_control_adapter_worker_registered(
        adapter, "worker-restart"));

    check_equal(ivr_control_adapter_list_workers(
                                         adapter, NULL, 0, &count, &total), IVR_ENOSPC);
    check_equal((uint32_t)(count), (uint32_t)(0));
    check_equal((uint32_t)(total), (uint32_t)(1));
    check_equal(ivr_control_adapter_list_workers(
                                      adapter, workers, 1, &count, &total), IVR_OK);
    check_equal((uint32_t)(count), (uint32_t)(1));
    check_equal((int)(workers[0].state), (int)(IVR_CONTROL_WORKER_RECONCILING));

    memset(&record, 0, sizeof(record));
    snprintf(record.worker_id, sizeof(record.worker_id), "worker-restart");
    snprintf(record.worker_instance_id, sizeof(record.worker_instance_id),
             "instance-restart");
    record.worker_epoch = 4;
    snprintf(record.tenant_id, sizeof(record.tenant_id), "tenant-a");
    snprintf(record.provider_session_id, sizeof(record.provider_session_id),
             "session-restart");
    snprintf(record.dialog_id, sizeof(record.dialog_id), "dialog-restart");
    snprintf(record.room_id, sizeof(record.room_id), "room-restart");
    snprintf(record.call_id, sizeof(record.call_id), "call-restart");
    record.call_generation = 3;
    record.operation_generation = 7;
    record.state = IVR_WORKER_RESOURCE_CLOSING;
    record.rebindable = 0;
    check_equal(ivr_control_adapter_close_orphan(adapter, &record,
                "cleanup-closing", 5000u), IVR_EINVAL);
    record.state = IVR_WORKER_RESOURCE_OPENING;
    record.rebindable = 1;
    check_equal(ivr_control_adapter_close_orphan(adapter, &record,
                "cleanup-opening", 5000u), IVR_EINVAL);
    record.state = IVR_WORKER_RESOURCE_ACTIVE;
    record.rebindable = 0;
    check_equal(ivr_control_adapter_close_orphan(adapter, &record,
                "cleanup-unrebindable", 5000u), IVR_EINVAL);
    record.rebindable = 1;
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                          adapter, "worker-restart", "wrong-instance", 4), IVR_EVERSION);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                          adapter, "worker-restart", "instance-restart", 4), IVR_ESTATE);
    check_equal(ivr_control_adapter_rebind_dialog(adapter, &record), IVR_OK);
    check_equal(ivr_control_adapter_rebind_dialog(adapter, &record), IVR_OK);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                          adapter, "worker-restart", "instance-restart", 4), IVR_OK);
    check_true(ivr_control_adapter_worker_registered(
        adapter, "worker-restart"));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

/* ------------------------------------------------------------------ */
/* live WebSocket client/server over the real aggregate               */
/* ------------------------------------------------------------------ */

static ivr_room_bridge_t *g_bridge = NULL;
static ivr_control_gateway_t *g_gateway = NULL;
static ivr_command_gateway_ops_t g_ops;
static turbo_room_service_t *g_service = NULL;
static ivr_control_adapter_t *g_adapter = NULL;

void test_v2_worker_without_active_health_capability_is_not_ready(void) {
    ivr_room_command_t command;
    ivr_room_command_result_t result;
    ivr_control_worker_snapshot_t snapshot;

    make_worker_control(&command, "worker.sync.v2", "worker-unready",
                        "instance-unready", 1);
    command.lease_duration_ms = 15000;
    snprintf(command.capabilities, sizeof(command.capabilities),
             "turboxml,control_ws,health.shadow");
    check_equal(ivr_control_adapter_apply(g_adapter, &command, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(g_adapter, "worker-unready",
                                                 &snapshot), IVR_OK);
    check_equal((int)(snapshot.state), (int)(IVR_CONTROL_WORKER_SYNCED));
    check_false(ivr_control_adapter_worker_registered(g_adapter,
                                                        "worker-unready"));
}
static ivr_status_t g_prepare_result = IVR_OK;
static int g_prepare_calls = 0;
static int g_release_calls = 0;
static atomic_int g_media_result_calls;
static atomic_int g_last_media_result_status;
static atomic_int g_media_result_admission;
static atomic_int g_media_result_attempts;
static atomic_uint_fast64_t g_last_media_result_generation;
static atomic_int g_recovery_admission;
static atomic_int g_recovery_attempts;
static atomic_int g_recovery_accepted;
static ivr_media_command_result_t g_last_recovery;
static atomic_int g_media_event_calls;
static atomic_int g_media_event_accepted;
static atomic_int g_media_event_result;
static atomic_int g_inventory_page_calls;
static atomic_uint_fast64_t g_live_clock_offset_ms;
static ivr_media_event_t g_last_media_event;
static ivr_worker_inventory_envelope_t g_last_inventory_page;

static uint64_t live_now_ms(void *context) {
    (void)context;
    return monotonic_ms() +
           atomic_load(&g_live_clock_offset_ms);
}

static ivr_status_t test_observe_media_result(
    void *context, const ivr_media_command_result_t *result) {
    (void)context;
    atomic_store(&g_last_media_result_status, result->status_code);
    atomic_store(&g_last_media_result_generation, result->operation_generation);
    atomic_fetch_add(&g_media_result_attempts, 1);
    ivr_status_t status = (ivr_status_t)atomic_load(&g_media_result_admission);
    if (status == IVR_OK) atomic_fetch_add(&g_media_result_calls, 1);
    return status;
}

static ivr_status_t test_observe_media_recovery(
    void *context, const ivr_media_command_result_t *result) {
    (void)context;
    const ivr_status_t status = (ivr_status_t)atomic_load(&g_recovery_admission);
    ivr_mutex_lock(&g_reply_lock);
    g_last_recovery = *result;
    ivr_mutex_unlock(&g_reply_lock);
    atomic_fetch_add(&g_recovery_attempts, 1);
    if (status == IVR_OK) atomic_fetch_add(&g_recovery_accepted, 1);
    return status;
}

static ivr_status_t test_observe_media_event(
    void *context, const ivr_media_event_t *event) {
    (void)context;
    const ivr_status_t status = (ivr_status_t)atomic_load(&g_media_event_result);
    ivr_mutex_lock(&g_reply_lock);
    g_last_media_event = *event;
    ivr_mutex_unlock(&g_reply_lock);
    atomic_fetch_add(&g_media_event_calls, 1);
    if (status == IVR_OK) atomic_fetch_add(&g_media_event_accepted, 1);
    return status;
}

static ivr_status_t test_observe_inventory_page(
    void *context, const ivr_worker_inventory_envelope_t *result) {
    (void)context;
    g_last_inventory_page = *result;
    atomic_fetch_add(&g_inventory_page_calls, 1);
    return IVR_OK;
}

static ivr_status_t test_prepare_caller_audio(
    void *context, const char *room_id, const char *call_id, char *error,
    size_t error_capacity) {
    (void)context;
    (void)room_id;
    (void)call_id;
    g_prepare_calls++;
    if (g_prepare_result != IVR_OK && error && error_capacity > 0) {
        snprintf(error, error_capacity, "injected media preparation failure");
    }
    return g_prepare_result;
}

static ivr_status_t test_release_caller_audio(
    void *context, const char *room_id, const char *call_id, char *error,
    size_t error_capacity) {
    (void)context;
    (void)room_id;
    (void)call_id;
    (void)error;
    (void)error_capacity;
    g_release_calls++;
    return IVR_OK;
}

static int sync_worker(const char *message_prefix) {
    for (int attempt = 0; attempt < 20; attempt++) {
        char message_id[64];
        DataBindError err = DATA_BIND_ERROR_INIT;
        DataBindObject *obj = NULL;
        snprintf(message_id, sizeof(message_id), "%s-%d", message_prefix,
                 attempt);
        ivr_mutex_lock(&g_reply_lock);
        g_reply_ready = 0;
        ivr_mutex_unlock(&g_reply_lock);
        if (ivr_control_gateway_send_worker_sync(g_gateway, message_id) !=
                IVR_OK ||
            !wait_reply(8000) ||
            data_bind_object_from(
                g_codec, "WorkerSyncResultV1", DATA_BIND_FORMAT_BINARY,
                g_reply + IVR_FRAME_HEADER_SIZE,
                g_reply_len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                &err) != DATA_BIND_OK) {
            continue;
        }
        const DataBindValue *root = data_bind_object_value(obj);
        const DataBindValue *status =
            data_bind_value_get(root, "status_code");
        int synced = status && tm_bind_int32(status) == 0;
        data_bind_object_free(obj);
        if (synced) {
            return 1;
        }
    }
    return 0;
}

static int sync_media_worker_epoch(const char *message_id,
                                   uint64_t epoch, uint32_t active_sessions,
                                   uint32_t pending_recovery) {
    ivr_worker_status_view_t status;
    memset(&status, 0, sizeof(status));
    status.instance_id = "media-instance";
    status.connection_generation = epoch;
    status.active_sessions = active_sessions;
    status.pending_recovery_results = pending_recovery;
    status.max_sessions = 2;
    status.lease_duration_ms = 15000;
    status.capabilities = "control_ws,ivr,dispatch-v2,health.ready";
    ivr_mutex_lock(&g_reply_lock);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    return ivr_control_gateway_send_worker_sync_v2(
               g_gateway, message_id, &status) == IVR_OK &&
           wait_reply(8000) && worker_reply_i32("status_code") == IVR_OK;
}

static int sync_media_worker_v2(const char *message_id) {
    return sync_media_worker_epoch(message_id, 1u, 0u, 0u);
}

static ivr_status_t send_join(const char *message_id, uint64_t expected_version) {
    static ivr_bytes_view_t type = {"conference.join", 15};
    static ivr_bytes_view_t room = {"room-42", 7};
    static ivr_bytes_view_t call = {"call-42", 7};
    static ivr_bytes_view_t args = {"{}", 2};
    ivr_command_view_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.message_id.data = message_id;
    cmd.message_id.size = strlen(message_id);
    cmd.command_type = type;
    cmd.call.room_id = room;
    cmd.call.call_id = call;
    cmd.call.call_generation = 1;
    cmd.call.expected_room_version = expected_version;
    cmd.args_json = args;
    ivr_mutex_lock(&g_reply_lock);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    return g_ops.submit_copy(g_ops.context, &cmd);
}

void setUp(void) {
    DataBindError err = DATA_BIND_ERROR_INIT;
    check_equal(TurboMediaIvrV2_codec_create(&g_codec, &err), DATA_BIND_OK);
    ivr_mutex_init(&g_reply_lock);
    g_reply_ready = 0;
    g_reply_len = 0;
    g_command_ready = 0;
    g_command_len = 0;

    g_service = make_service_with_room();
    check_not_null(g_service);
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_host = "127.0.0.1";
    cfg.bind_port = TEST_CONTROL_WS_PORT;
    cfg.timeout_ms = 5000;
    cfg.queue_capacity = 8;
    cfg.dedup_capacity = 8;
    cfg.worker_capacity = 1;
    cfg.dispatch_deadline_ms = 500;
    cfg.clock.now_ms = live_now_ms;
    cfg.media.prepare_caller_audio = test_prepare_caller_audio;
    cfg.media.release_caller_audio = test_release_caller_audio;
    cfg.media_observer.on_media_result = test_observe_media_result;
    cfg.media_observer.on_media_recovery = test_observe_media_recovery;
    cfg.media_observer.on_media_event = test_observe_media_event;
    cfg.inventory_observer.on_inventory_page =
        test_observe_inventory_page;
    g_prepare_result = IVR_OK;
    g_prepare_calls = 0;
    g_release_calls = 0;
    atomic_store(&g_media_result_calls, 0);
    atomic_store(&g_last_media_result_status, IVR_OK);
    atomic_store(&g_media_result_admission, IVR_OK);
    atomic_store(&g_media_result_attempts, 0);
    atomic_store(&g_last_media_result_generation, 0u);
    atomic_store(&g_recovery_admission, IVR_OK);
    atomic_store(&g_recovery_attempts, 0);
    atomic_store(&g_recovery_accepted, 0);
    memset(&g_last_recovery, 0, sizeof(g_last_recovery));
    atomic_store(&g_media_event_calls, 0);
    atomic_store(&g_media_event_accepted, 0);
    atomic_store(&g_media_event_result, IVR_OK);
    atomic_store(&g_inventory_page_calls, 0);
    atomic_store(&g_live_clock_offset_ms, 0);
    memset(&g_last_media_event, 0, sizeof(g_last_media_event));
    memset(&g_last_inventory_page, 0, sizeof(g_last_inventory_page));
    check_equal(ivr_control_adapter_create(g_service, &cfg, &g_adapter), IVR_OK);
    check_equal(ivr_control_adapter_start(g_adapter), IVR_OK);

    ivr_control_gateway_config_t gcfg;
    memset(&gcfg, 0, sizeof(gcfg));
    gcfg.worker_id = "ivr-worker-test";
    gcfg.host = "127.0.0.1";
    gcfg.port = TEST_CONTROL_WS_PORT;
    gcfg.timeout_ms = 5000;
    gcfg.on_reply = on_reply_cb;
    check_equal(ivr_control_gateway_create(&gcfg, &g_ops,
                                                        &g_gateway), IVR_OK);
    check_equal(ivr_control_gateway_start(g_gateway), IVR_OK);
    ivr_thread_sleep_ms(800); /* let the client connect to the server */
}

void tearDown(void) {
    if (g_gateway) {
        ivr_control_gateway_destroy(g_gateway);
        g_gateway = NULL;
    }
    if (g_adapter) {
        ivr_control_adapter_stop(g_adapter);
        ivr_control_adapter_destroy(g_adapter);
        g_adapter = NULL;
    }
    if (g_service) {
        turbo_room_service_destroy(g_service);
        g_service = NULL;
    }
    if (g_codec) {
        data_bind_free(g_codec);
        g_codec = NULL;
    }
    ivr_mutex_destroy(&g_reply_lock);
}

static void make_live_media_command(ivr_media_command_t *command,
                                    ivr_media_command_kind_t kind,
                                    const char *message_id,
                                    uint64_t operation_generation) {
    memset(command, 0, sizeof(*command));
    command->kind = kind;
    snprintf(command->message_id, sizeof(command->message_id), "%s",
             message_id);
    snprintf(command->tenant_id, sizeof(command->tenant_id), "tenant-a");
    snprintf(command->provider_session_id,
             sizeof(command->provider_session_id),
             "iris-session-input-fence");
    snprintf(command->dialog_id, sizeof(command->dialog_id),
             "dialog-input-fence");
    snprintf(command->room_id, sizeof(command->room_id), "room-42");
    snprintf(command->call_id, sizeof(command->call_id), "call-42");
    command->call_generation = 1;
    command->operation_generation = operation_generation;
    command->deadline_timeout_ms = 5000;
}

static ivr_status_t send_and_decode_media_command(
    ivr_media_command_t *command, ivr_media_command_t *received) {
    char worker_id[128];
    ivr_status_t status;
    ivr_mutex_lock(&g_reply_lock);
    g_command_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    status = ivr_control_adapter_send_media_command(
        g_adapter, command, worker_id, sizeof(worker_id));
    if (status != IVR_OK) return status;
    if (!wait_command(8000)) return IVR_ESTATE;
    return ivr_control_gateway_decode_media_command(
        g_codec, g_command, g_command_len, received);
}

void test_live_join_reply_idempotent_stale(void) {
    check_true(sync_worker("ws-join"));
    /* fresh room is version 1; join with the correct expected version */
    check_equal(send_join("mid-live-1", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(0));
    check_equal((uint64_t)(reply_u64("room_version")), (uint64_t)(2u));
    check_equal((uint64_t)(reply_u64("sequence")), (uint64_t)(1u));
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;
    check_equal((int)(participant_role_of(g_service, "call-42", &role)), (int)(0));
    check_equal((int)(role), (int)(TURBO_PARTICIPANT_ROLE_CUSTOMER));

    /* same message_id retransmitted: dedup replays, never re-applies */
    g_reply_ready = 0;
    check_equal(send_join("mid-live-1", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(0));
    check_equal((uint64_t)(reply_u64("room_version")), (uint64_t)(2u));
    check_equal((uint64_t)(reply_u64("sequence")), (uint64_t)(1u));

    /* stale expected version: rejected without mutating the room */
    g_reply_ready = 0;
    check_equal(send_join("mid-live-2", 99), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_EVERSION));
    turbo_room_summary_t summary;
    check_equal((int)(turbo_room_service_get_room_summary(
                                 g_service, "room-42", &summary)), (int)(0));
    check_equal((uint64_t)((uint64_t)summary.version), (uint64_t)(2u));
}

static ivr_status_t send_test_media_result(
    ivr_control_gateway_t *gateway, const ivr_media_command_t *command,
    int status, const char *code, const char *message) {
    ivr_media_command_result_t result;
    ivr_media_result_init(&result, command);
    result.status_code = status;
    snprintf(result.error_code, sizeof(result.error_code), "%s", code);
    snprintf(result.error_message, sizeof(result.error_message), "%s", message);
    return ivr_control_gateway_send_media_result(gateway, IVR_MEDIA_RESULT_OUTCOME, &result);
}

/* Acceptance and owner settlement are separate; wait for both, not just
   the callback's counter, before issuing another command. */
static int wait_media_results(int count) {
    for (int i = 0; i < 200; ++i) {
        if (atomic_load(&g_media_result_calls) >= count) {
            ivr_control_adapter_stats_t stats;
            ivr_control_adapter_get_stats(g_adapter, &stats);
            if (stats.pending_media_results == 0u) return 1;
        }
        ivr_thread_sleep_ms(20);
    }
    return 0;
}

static void test_dialog_media_route_close(ivr_status_t close_result) {
    ivr_media_command_t command;
    ivr_media_command_t received;
    ivr_control_worker_snapshot_t worker;
    ivr_control_adapter_stats_t stats;
    char worker_id[128];

    ivr_worker_status_view_t status = {
        .instance_id = "media-instance", .connection_generation = 1u,
        .max_sessions = 1u, .lease_duration_ms = 15000u,
        .capabilities = "control_ws,ivr,dispatch-v2,health.ready",
        .health_generation = 1u, .health_ready = 1
    };
    check_equal(ivr_control_gateway_send_worker_sync_v2(
        g_gateway, "ws-media-route", &status), IVR_OK);
    check_true(wait_reply(8000));
    check_equal(worker_reply_i32("status_code"), IVR_OK);

    memset(&command, 0, sizeof(command));
    command.kind = IVR_MEDIA_COMMAND_SESSION_OPEN;
    snprintf(command.message_id, sizeof(command.message_id),
             "iris-command-media-route");
    snprintf(command.tenant_id, sizeof(command.tenant_id), "tenant-a");
    snprintf(command.provider_session_id, sizeof(command.provider_session_id),
             "iris-session-media-route");
    snprintf(command.dialog_id, sizeof(command.dialog_id),
             "dialog-media-route");
    snprintf(command.room_id, sizeof(command.room_id), "room-42");
    snprintf(command.call_id, sizeof(command.call_id), "call-42");
    command.call_generation = 1;
    command.operation_generation = 7;
    command.deadline_timeout_ms = 5000;

    snprintf(command.publisher_id, sizeof(command.publisher_id), "prompt-publisher");
    snprintf(command.publish_token, sizeof(command.publish_token), "test.publisher.token");
    check_equal(ivr_control_adapter_send_media_command(g_adapter, &command, worker_id,
                                                       sizeof(worker_id)), IVR_EAUTH);
    command.publisher_id[0] = '\0';
    command.publish_token[0] = '\0';

    ivr_mutex_lock(&g_reply_lock);
    g_command_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_OK);
    check_equal(worker_id, "ivr-worker-test");
    check_equal(command.worker_id, "");
    check_true(wait_command(8000));
    check_equal(ivr_control_gateway_decode_media_command(
                                  g_codec, g_command, g_command_len, &received), IVR_OK);
    check_equal(received.worker_id, "ivr-worker-test");
    check_equal(received.message_id, command.message_id);
    check_equal((uint64_t)(received.operation_generation), (uint64_t)(command.operation_generation));
    check_equal(send_test_media_result(
                                  g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(1));
    check_equal((int)(atomic_load(&g_media_result_calls)), (int)(1));
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(1u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(0u));

    status.active_sessions = 1u;
    status.health_ready = 0;
    status.health_generation = 2u;
    status.capabilities = "control_ws,ivr,dispatch-v2";
    ivr_mutex_lock(&g_reply_lock);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ivr_control_gateway_send_worker_heartbeat(
        g_gateway, "heartbeat-media-full", &status), IVR_OK);
    check_true(wait_reply(8000));
    check_equal(worker_reply_i32("status_code"), IVR_OK);
    check_equal(ivr_control_adapter_get_worker(g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.state, IVR_CONTROL_WORKER_SYNCED);
    ivr_media_command_t extra;
    make_live_media_command(&extra, IVR_MEDIA_COMMAND_SESSION_OPEN, "session-over-capacity", 1u);
    check_equal(ivr_control_adapter_send_media_command(g_adapter, &extra, worker_id,
                                                       sizeof(worker_id)), IVR_ESTATE);

    command.kind = IVR_MEDIA_COMMAND_PLAY;
    snprintf(command.message_id, sizeof(command.message_id),
             "iris-command-media-play");
    command.operation_generation = 8;
    snprintf(command.text, sizeof(command.text), "text:Welcome");
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_ESTATE);
    snprintf(command.text, sizeof(command.text), "Welcome");
    ivr_mutex_lock(&g_reply_lock);
    g_command_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_OK);
    check_true(wait_command(8000));
    check_equal(ivr_control_gateway_decode_media_command(
                                  g_codec, g_command, g_command_len, &received), IVR_OK);
    check_equal((int)(received.kind), (int)(IVR_MEDIA_COMMAND_PLAY));
    check_equal(received.dialog_id, "dialog-media-route");

    snprintf(command.worker_id, sizeof(command.worker_id), "spoofed-worker");
    check_equal(ivr_control_adapter_send_media_command(
                                     g_adapter, &command, worker_id,
                                     sizeof(worker_id)), IVR_EINVAL);
    command.worker_id[0] = '\0';
    snprintf(command.call_id, sizeof(command.call_id), "unknown-call");
    check_equal(ivr_control_adapter_send_media_command(
                                     g_adapter, &command, worker_id,
                                     sizeof(worker_id)), IVR_ESTALE);

    snprintf(command.call_id, sizeof(command.call_id), "call-42");
    command.kind = IVR_MEDIA_COMMAND_SESSION_CLOSE;
    snprintf(command.message_id, sizeof(command.message_id),
             "iris-command-media-close");
    command.operation_generation = 9;
    command.text[0] = '\0';
    snprintf(command.reason, sizeof(command.reason), "completed");
    /* A close cannot overwrite a still outstanding play command. */
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_EBUSY);
    check_equal(send_test_media_result(
                                  g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(2));
    check_equal(atomic_load(&g_media_result_calls), 2);
    ivr_mutex_lock(&g_reply_lock);
    g_command_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_OK);
    check_true(wait_command(8000));
    check_equal(ivr_control_gateway_decode_media_command(
                                  g_codec, g_command, g_command_len, &received), IVR_OK);
    check_equal((int)(received.kind), (int)(IVR_MEDIA_COMMAND_SESSION_CLOSE));
    /* Same message ID, wrong generation: the genuine close remains pending. */
    ivr_control_adapter_get_stats(g_adapter, &stats);
    const uint64_t rejects = stats.bridge.media_result_rejects;
    ivr_media_command_t stale = received;
    stale.operation_generation--;
    check_equal(send_test_media_result(
                                  g_gateway, &stale, IVR_OK, "", ""), IVR_OK);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.bridge.media_result_rejects > rejects) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.bridge.media_result_rejects, rejects + 1u);
    check_equal(atomic_load(&g_media_result_calls), 2);
    check_equal(stats.dialogs, (uint32_t)1u);
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.active_sessions, (uint32_t)1u);
    /* The typed transport result is real and correlated, but the application
       queue is full. The route must own the exact outcome until acceptance. */
    atomic_store(&g_media_result_admission, IVR_ENOSPC);
    const int attempts = atomic_load(&g_media_result_attempts);
    check_equal(send_test_media_result(
                                  g_gateway, &received, close_result,
                                  close_result == IVR_OK ? "" : "media.detach_unconfirmed",
                                  close_result == IVR_OK ? "" : "remote detach unconfirmed"), IVR_OK);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.pending_media_results == 1u &&
            atomic_load(&g_media_result_attempts) > attempts) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.pending_media_results, (uint32_t)1u);
    check_equal(stats.dialogs, (uint32_t)1u);
    check_equal(atomic_load(&g_media_result_calls), 2);
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.active_sessions, (uint32_t)0u);
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_EBUSY);
    /* A conflicting duplicate may not replace the retained terminal. */
    const ivr_status_t conflict = close_result == IVR_OK ? IVR_ESTATE : IVR_OK;
    check_equal(send_test_media_result(
                    g_gateway, &received, conflict, "conflict", "conflict"), IVR_OK);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.bridge.media_result_rejects > rejects + 1u) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.bridge.media_result_rejects, rejects + 2u);
    check_equal(atomic_load(&g_media_result_calls), 2);
    /* Loss of the worker after receipt must not overwrite a known outcome. */
    atomic_store(&g_live_clock_offset_ms, 20000u);
    ivr_control_adapter_poll(g_adapter);
    check_equal(atomic_load(&g_media_event_calls), 0);
    check_equal(atomic_load(&g_media_result_calls), 2);
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal(stats.pending_media_results, (uint32_t)1u);
    atomic_store(&g_media_result_admission, IVR_OK);
    ivr_control_adapter_poll(g_adapter);
    check_true(wait_media_results(3));
    check_equal(atomic_load(&g_last_media_result_generation), (uint64_t)9u);
    check_equal(atomic_load(&g_media_event_calls), 0);
    check_equal((int)(atomic_load(&g_media_result_calls)), (int)(3));
    check_equal(atomic_load(&g_last_media_result_status), (int)close_result);
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(0u));
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint32_t)(stats.dialogs), (uint32_t)(0u));
    check_equal((uint32_t)(stats.dialog_high_water), (uint32_t)(1u));
    /* A contradictory terminal remains rejected after retirement. The
       exact same result, in contrast, can receive its wire receipt again. */
    check_equal(send_test_media_result(
                    g_gateway, &received, conflict, "conflict", "conflict"), IVR_OK);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.bridge.media_result_rejects > rejects + 2u) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.bridge.media_result_rejects, rejects + 3u);
    check_equal(atomic_load(&g_media_result_calls), 3);
    const uint64_t replays = stats.bridge.media_result_receipt_replays;
    check_equal(send_test_media_result(
                                  g_gateway, &received, close_result,
                                  close_result == IVR_OK ? "" : "media.detach_unconfirmed",
                                  close_result == IVR_OK ? "" : "remote detach unconfirmed"), IVR_OK);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.bridge.media_result_receipt_replays > replays) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.bridge.media_result_receipt_replays, replays + 1u);
    check_equal(atomic_load(&g_media_result_calls), 3);
    snprintf(command.message_id, sizeof(command.message_id), "iris-close-repeat");
    command.operation_generation++;
    check_equal(ivr_control_adapter_send_media_command(
                                  g_adapter, &command, worker_id,
                                  sizeof(worker_id)), IVR_ENOTFOUND);
}

void test_dialog_start_creates_media_route_for_following_commands(void) {
    test_dialog_media_route_close(IVR_OK);
}

void test_dialog_close_failure_is_forwarded_without_reactivating_route(void) {
    test_dialog_media_route_close(IVR_EDETACH_UNCONFIRMED);
}

void test_media_cancel_tracks_the_exact_active_input(void) {
    ivr_media_command_t command;
    ivr_media_command_t received;
    char worker_id[128];

    check_true(sync_media_worker_v2("ws-input-fence"));

    make_live_media_command(&command, IVR_MEDIA_COMMAND_SESSION_OPEN,
                            "input-fence-open", 1);
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(send_test_media_result(
                                  g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(1));
    check_equal((int)(atomic_load(&g_media_result_calls)), (int)(1));

    make_live_media_command(&command, IVR_MEDIA_COMMAND_INPUT_START,
                            "input-fence-start", 2);
    snprintf(command.input_id, sizeof(command.input_id), "input-current");
    command.input_generation = 7;
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(received.input_id, "input-current");
    check_equal((uint64_t)(received.input_generation), (uint64_t)(7));
    check_equal(send_test_media_result(
                                  g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(2));
    check_equal((int)(atomic_load(&g_media_result_calls)), (int)(2));

    make_live_media_command(&command, IVR_MEDIA_COMMAND_CANCEL,
                            "input-fence-cancel", 3);
    command.input_generation = 7;
    snprintf(command.input_id, sizeof(command.input_id), "input-old");
    check_equal(ivr_control_adapter_send_media_command(
                                     g_adapter, &command,
                                     worker_id,
                                     sizeof(worker_id)), IVR_ESTALE);
    snprintf(command.input_id, sizeof(command.input_id), "input-current");
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(received.input_id, "input-current");
    check_equal((uint64_t)(received.input_generation), (uint64_t)(7));
    check_equal(send_test_media_result(
                                  g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(3));
    check_equal((int)(atomic_load(&g_media_result_calls)), (int)(3));
    check_equal(ivr_control_adapter_send_media_command(
                                        g_adapter, &command,
                                        worker_id,
                                        sizeof(worker_id)), IVR_ENOTFOUND);

    snprintf(command.dialog_id, sizeof(command.dialog_id), "dialog-missing");
    check_equal(ivr_control_adapter_send_media_command(
                                        g_adapter, &command,
                                        worker_id,
                                        sizeof(worker_id)), IVR_ENOTFOUND);
}

void test_worker_inventory_page_is_epoch_fenced_by_adapter(void) {
    ivr_worker_inventory_request_t request;
    ivr_worker_inventory_request_t received;
    ivr_worker_inventory_envelope_t page;
    ivr_control_adapter_stats_t stats;

    check_true(sync_media_worker_v2("ws-inventory-route"));
    memset(&request, 0, sizeof(request));
    snprintf(request.message_id, sizeof(request.message_id),
             "inventory-adapter-1");
    snprintf(request.worker_id, sizeof(request.worker_id),
             "ivr-worker-test");
    request.query.inventory_version = IVR_WORKER_INVENTORY_VERSION;
    request.query.limit = 1;
    ivr_mutex_lock(&g_reply_lock);
    g_command_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ivr_control_adapter_request_inventory(g_adapter,
                                                        &request), IVR_OK);
    check_true(wait_command(8000));
    check_equal(ivr_control_gateway_decode_inventory_query(
                          g_codec, g_command, g_command_len, &received), IVR_OK);

    memset(&page, 0, sizeof(page));
    snprintf(page.message_id, sizeof(page.message_id), "%s",
             received.message_id);
    snprintf(page.worker_id, sizeof(page.worker_id), "%s",
             received.worker_id);
    page.status_code = IVR_OK;
    page.page.inventory_version = IVR_WORKER_INVENTORY_VERSION;
    page.page.revision = 4;
    page.page.total_active = 1;
    page.page.count = 1;
    snprintf(page.page.records[0].worker_id,
             sizeof(page.page.records[0].worker_id), "ivr-worker-test");
    snprintf(page.page.records[0].worker_instance_id,
             sizeof(page.page.records[0].worker_instance_id),
             "stale-instance");
    page.page.records[0].worker_epoch = 1;
    snprintf(page.page.records[0].tenant_id,
             sizeof(page.page.records[0].tenant_id), "tenant-a");
    snprintf(page.page.records[0].provider_session_id,
             sizeof(page.page.records[0].provider_session_id), "session-a");
    snprintf(page.page.records[0].dialog_id,
             sizeof(page.page.records[0].dialog_id), "dialog-a");
    snprintf(page.page.records[0].room_id,
             sizeof(page.page.records[0].room_id), "room-42");
    snprintf(page.page.records[0].call_id,
             sizeof(page.page.records[0].call_id), "call-42");
    page.page.records[0].call_generation = 1;
    page.page.records[0].state = IVR_WORKER_RESOURCE_ACTIVE;
    page.page.records[0].rebindable = 1;
    check_equal(ivr_control_gateway_send_inventory_page(g_gateway,
                                                             &page), IVR_OK);
    ivr_thread_sleep_ms(200);
    check_equal((int)(atomic_load(&g_inventory_page_calls)), (int)(0));
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint64_t)(stats.bridge.inventory_page_rejects), (uint64_t)(1));

    snprintf(page.page.records[0].worker_instance_id,
             sizeof(page.page.records[0].worker_instance_id),
             "media-instance");
    check_equal(ivr_control_gateway_send_inventory_page(g_gateway,
                                                             &page), IVR_OK);
    for (int i = 0; i < 200 &&
                    atomic_load(&g_inventory_page_calls) == 0;
         ++i) {
        ivr_thread_sleep_ms(20);
    }
    check_equal((int)(atomic_load(&g_inventory_page_calls)), (int)(1));
    check_equal(g_last_inventory_page.page.records[0]
                                 .provider_session_id, "session-a");
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint64_t)(stats.bridge.inventory_pages), (uint64_t)(1));
}

static ivr_media_event_t snapshot_media_event(void) {
    ivr_mutex_lock(&g_reply_lock);
    const ivr_media_event_t event = g_last_media_event;
    ivr_mutex_unlock(&g_reply_lock);
    return event;
}

static void test_worker_loss_reconciliation(int pending_close) {
    ivr_media_command_t command;
    ivr_media_command_t received;
    ivr_control_worker_snapshot_t worker;
    ivr_control_adapter_stats_t stats;

    check_true(sync_media_worker_v2("ws-dialog-worker-loss"));
    make_live_media_command(&command, IVR_MEDIA_COMMAND_SESSION_OPEN,
                            "iris-command-worker-loss-open", 1u);
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(send_test_media_result(g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(1));
    if (pending_close) {
        make_live_media_command(&command, IVR_MEDIA_COMMAND_SESSION_CLOSE,
                                "close-\"unknown", 2u);
        snprintf(command.reason, sizeof(command.reason), "disconnect");
        check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
        /* No result is supplied: neither worker loss nor inventory absence
           authorizes a synthesized close success. */
    }

    atomic_store(&g_media_event_result, IVR_ENOSPC);
    atomic_store(&g_live_clock_offset_ms, 20000u);
    ivr_control_adapter_poll(g_adapter);
    for (int i = 0; i < 200 && atomic_load(&g_media_event_calls) == 0; ++i)
        ivr_thread_sleep_ms(20);
    check_true(atomic_load(&g_media_event_calls) >= 1);
    const ivr_media_event_t original = snapshot_media_event();
    check_equal(original.event_type, "provider.media.worker_lost");
    check_equal(original.tenant_id, command.tenant_id);
    check_equal(original.provider_session_id, command.provider_session_id);
    check_equal(original.dialog_id, command.dialog_id);
    check_equal(original.call_id, command.call_id);
    check_equal(original.call_generation, command.call_generation);
    check_true(original.event_id[0] != '\0');
    check_true(original.occurred_at_ms != 0u);
    check_not_null(strstr(original.payload_json, "\"worker_instance_id\":\"media-instance\""));
    check_not_null(strstr(original.payload_json, "\"worker_epoch\":1"));
    if (pending_close) {
        check_not_null(strstr(original.payload_json, "\"operation_outcome\":\"unknown\""));
        check_not_null(strstr(original.payload_json, "\"operation_message_id\":\"close-\\\"unknown\""));
        check_not_null(strstr(original.payload_json, "\"operation_generation\":2"));
        char kind[64];
        snprintf(kind, sizeof(kind), "\"operation_kind\":%u",
                 (unsigned)IVR_MEDIA_COMMAND_SESSION_CLOSE);
        check_not_null(strstr(original.payload_json, kind));
    } else {
        check_null(strstr(original.payload_json, "\"operation_outcome\""));
    }
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal(stats.dialogs, (uint32_t)1u);
    check_equal(atomic_load(&g_media_event_accepted), 0);

    /* Same worker incarnation registers a new epoch and reports zero live
       resources. The old fact is still owned by the old route. */
    check_true(sync_media_worker_epoch("ws-dialog-reconcile", 2u, 0u, 0u));
    check_equal(ivr_control_adapter_get_worker(g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.connection_generation, (uint64_t)2u);
    check_equal(worker.active_sessions, (uint32_t)0u);
    check_true(worker.requires_reconcile);
    check_equal(worker.state, IVR_CONTROL_WORKER_RECONCILING);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                    g_adapter, "ivr-worker-test", "media-instance", 2u), IVR_ESTATE);
    if (pending_close) {
        const uint64_t rejects = stats.bridge.media_result_rejects;
        check_equal(send_test_media_result(g_gateway, &received, IVR_OK, "", ""), IVR_OK);
        for (int i = 0; i < 200; ++i) {
            ivr_control_adapter_get_stats(g_adapter, &stats);
            if (stats.bridge.media_result_rejects > rejects) break;
            ivr_thread_sleep_ms(20);
        }
        check_equal(stats.bridge.media_result_rejects, rejects + 1u);
        check_equal(atomic_load(&g_media_result_calls), 1);
    }

    atomic_store(&g_media_event_result, IVR_OK);
    ivr_control_adapter_poll(g_adapter);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.dialogs == 0u) break;
        ivr_thread_sleep_ms(20);
    }
    const ivr_media_event_t accepted = snapshot_media_event();
    check_equal(accepted.event_id, original.event_id);
    check_equal(accepted.payload_json, original.payload_json);
    check_equal(accepted.occurred_at_ms, original.occurred_at_ms);
    check_equal(stats.dialogs, (uint32_t)0u);
    check_equal(atomic_load(&g_media_event_accepted), 1);
    check_equal(atomic_load(&g_media_result_calls), 1);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                    g_adapter, "ivr-worker-test", "media-instance", 2u), IVR_OK);
    check_true(ivr_control_adapter_worker_registered(g_adapter, "ivr-worker-test"));
    check_equal(ivr_control_adapter_get_worker(g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.active_sessions, (uint32_t)0u);
}

void test_worker_loss_persists_fact_before_releasing_dialog_route(void) {
    test_worker_loss_reconciliation(0);
}

void test_unresolved_close_fences_zero_resource_reconnect(void) {
    test_worker_loss_reconciliation(1);
}

void test_rebound_route_remains_live_while_reconciling(void) {
    ivr_worker_inventory_record_t record;
    memset(&record, 0, sizeof(record));
    check_true(sync_media_worker_epoch("ws-rebind-active", 1u, 1u, 0u));
    snprintf(record.worker_id, sizeof(record.worker_id), "ivr-worker-test");
    snprintf(record.worker_instance_id, sizeof(record.worker_instance_id), "media-instance");
    snprintf(record.tenant_id, sizeof(record.tenant_id), "tenant-a");
    snprintf(record.provider_session_id, sizeof(record.provider_session_id), "session-rebind");
    snprintf(record.dialog_id, sizeof(record.dialog_id), "dialog-rebind");
    snprintf(record.room_id, sizeof(record.room_id), "room-42");
    snprintf(record.call_id, sizeof(record.call_id), "call-42");
    record.worker_epoch = 1u;
    record.call_generation = 1u;
    record.operation_generation = 5u;
    record.state = IVR_WORKER_RESOURCE_ACTIVE;
    record.rebindable = 1;
    check_equal(ivr_control_adapter_rebind_dialog(g_adapter, &record), IVR_OK);
    ivr_control_adapter_poll(g_adapter);
    ivr_control_adapter_stats_t stats;
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal(stats.dialogs, (uint32_t)1u);
    check_equal(atomic_load(&g_media_event_calls), 0);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                    g_adapter, "ivr-worker-test", "media-instance", 1u), IVR_OK);
}

/* Capture a real typed receipt from the CHTTP WebSocket. */
static void reset_recovery_reply(void) {
    ivr_mutex_lock(&g_reply_lock);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
}

static int receive_recovered_receipt(ivr_media_command_result_t *receipt) {
    if (!wait_reply(8000)) return 0;
    ivr_mutex_lock(&g_reply_lock);
    const ivr_status_t status = ivr_media_result_decode(
        g_codec, IVR_MEDIA_RESULT_RECOVERED_RECEIPT,
        g_reply, g_reply_len, receipt);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    return status == IVR_OK;
}

static int wait_media_rejects(uint64_t count) {
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_stats_t stats;
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.bridge.media_result_rejects >= count) return 1;
        ivr_thread_sleep_ms(20);
    }
    return 0;
}

void test_recovered_result_is_owner_admitted_across_epochs(void) {
    ivr_media_command_t command, received;
    ivr_media_result_outbox_t outbox = {0};
    ivr_media_command_result_t *slot = NULL;
    ivr_media_command_result_t observation, receipt;
    ivr_control_worker_snapshot_t worker;
    ivr_control_adapter_stats_t stats;

    check_true(sync_media_worker_v2("ws-recovery-origin"));
    make_live_media_command(&command, IVR_MEDIA_COMMAND_SESSION_OPEN,
                            "recovery-open", 1u);
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(send_test_media_result(g_gateway, &received, IVR_OK, "", ""), IVR_OK);
    check_true(wait_media_results(1));

    make_live_media_command(&command, IVR_MEDIA_COMMAND_SESSION_CLOSE,
                            "recovery-close", 2u);
    snprintf(command.reason, sizeof(command.reason), "disconnect");
    check_equal(send_and_decode_media_command(&command, &received), IVR_OK);
    check_equal(ivr_media_result_outbox_reserve(&outbox, 1u, &received, &slot), IVR_OK);
    slot->status_code = IVR_EDETACH_UNCONFIRMED;
    snprintf(slot->error_code, sizeof(slot->error_code), "media.detach_unconfirmed");
    snprintf(slot->error_message, sizeof(slot->error_message), "remote stop unknown");
    /* Model a completed effect whose normal result did not reach RoomService.
       Epoch changes are delivered through the real worker.sync wire path. */
    atomic_store(&g_media_event_result, IVR_ENOSPC);
    check_true(sync_media_worker_epoch("ws-recovery-epoch2", 2u, 0u, 1u));
    check_equal(ivr_control_adapter_get_worker(g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_true(worker.requires_reconcile);
    check_equal(worker.pending_recovery_results, (uint32_t)1u);
    check_equal(worker.state, IVR_CONTROL_WORKER_RECONCILING);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                g_adapter, "ivr-worker-test", "media-instance", 2u), IVR_ESTATE);

    ivr_control_adapter_poll(g_adapter);
    check_equal(ivr_media_result_outbox_recovery_head(&outbox, 2u,
                "media-instance", &observation), IVR_OK);
    ivr_control_adapter_get_stats(g_adapter, &stats);
    uint64_t rejects = stats.bridge.media_result_rejects;
    reset_recovery_reply();
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &observation), IVR_OK);
    check_true(wait_media_rejects(++rejects));
    check_equal(atomic_load(&g_recovery_attempts), 0);
    check_equal(outbox.count, (size_t)1u);

    atomic_store(&g_media_event_result, IVR_OK);
    ivr_control_adapter_poll(g_adapter);
    for (int i = 0; i < 200; ++i) {
        ivr_control_adapter_get_stats(g_adapter, &stats);
        if (stats.dialogs == 0u) break;
        ivr_thread_sleep_ms(20);
    }
    check_equal(stats.dialogs, (uint32_t)0u);
    check_equal(atomic_load(&g_media_event_accepted), 1);

    /* Wrong worker incarnation/epoch cannot be admitted or acknowledged. */
    ivr_media_command_result_t wrong = observation;
    snprintf(wrong.worker_instance_id, sizeof(wrong.worker_instance_id), "wrong-instance");
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &wrong), IVR_OK);
    check_true(wait_media_rejects(++rejects));
    wrong = observation;
    wrong.delivery_epoch = 3u;
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &wrong), IVR_OK);
    check_true(wait_media_rejects(++rejects));
    check_equal(atomic_load(&g_recovery_attempts), 0);

    /* The observer may be FULL. No receipt or operation completion follows. */
    atomic_store(&g_recovery_admission, IVR_ENOSPC);
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &observation), IVR_OK);
    check_true(wait_media_rejects(++rejects));
    check_equal(atomic_load(&g_recovery_attempts), 1);
    check_equal(atomic_load(&g_recovery_accepted), 0);
    check_equal(atomic_load(&g_media_result_calls), 1);
    ivr_mutex_lock(&g_reply_lock);
    const int unexpected_receipt = g_reply_ready;
    ivr_mutex_unlock(&g_reply_lock);
    check_false(unexpected_receipt);

    atomic_store(&g_recovery_admission, IVR_OK);
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &observation), IVR_OK);
    check_true(receive_recovered_receipt(&receipt));
    check_true(ivr_media_recovery_equal(&receipt, &observation));
    check_equal(receipt.delivery_epoch, (uint64_t)2u);
    check_equal(atomic_load(&g_recovery_accepted), 1);
    check_equal(atomic_load(&g_recovery_attempts), 2);

    /* The sender does not consume that receipt; a further connection epoch
       must retain the same original fact, not re-enter the owner callback. */
    check_true(sync_media_worker_epoch("ws-recovery-epoch3", 3u, 0u, 1u));
    check_equal(ivr_media_result_outbox_recovery_head(&outbox, 3u,
                "media-instance", &observation), IVR_OK);
    check_equal(ivr_media_result_outbox_accept_recovery(&outbox, 3u,
                "media-instance", &receipt), IVR_ESTALE);
    reset_recovery_reply();
    check_equal(ivr_control_gateway_send_media_result(g_gateway,
                IVR_MEDIA_RESULT_RECOVERED, &observation), IVR_OK);
    check_true(receive_recovered_receipt(&receipt));
    check_equal(receipt.delivery_epoch, (uint64_t)3u);
    check_equal(receipt.origin_epoch, (uint64_t)1u);
    check_equal(receipt.status_code, IVR_EDETACH_UNCONFIRMED);
    check_equal(atomic_load(&g_recovery_attempts), 2);
    check_equal(atomic_load(&g_recovery_accepted), 1);
    check_equal(ivr_media_result_outbox_accept_recovery(&outbox, 3u,
                "media-instance", &receipt), IVR_OK);
    check_equal(outbox.count, (size_t)0u);
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                g_adapter, "ivr-worker-test", "media-instance", 3u), IVR_ESTATE);
    check_true(sync_media_worker_epoch("ws-recovery-empty", 3u, 0u, 0u));
    check_equal(ivr_control_adapter_complete_worker_reconcile(
                g_adapter, "ivr-worker-test", "media-instance", 3u), IVR_OK);
    check_true(ivr_control_adapter_worker_registered(g_adapter, "ivr-worker-test"));
    check_equal(atomic_load(&g_media_result_calls), 1);
    check_equal(ivr_control_adapter_get_worker(g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal(worker.active_sessions, (uint32_t)0u);
    check_equal(worker.pending_recovery_results, (uint32_t)0u);
}

void test_live_join_is_independent_from_ivr_worker_availability(void) {
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;

    check_equal(send_join("mid-no-worker", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_OK));
    check_equal((int)(participant_role_of(g_service, "call-42", &role)), (int)(0));
    check_equal((int)(role), (int)(TURBO_PARTICIPANT_ROLE_CUSTOMER));
    turbo_room_summary_t summary;
    check_equal((int)(turbo_room_service_get_room_summary(
                                 g_service, "room-42", &summary)), (int)(0));
    check_equal((uint64_t)((uint64_t)summary.version), (uint64_t)(2u));
    check_equal((int)(g_prepare_calls), (int)(0));
}

void test_pending_dispatch_reservation_blocks_capacity(void) {
    check_true(sync_worker("ws-capacity"));
    check_equal(send_join("mid-capacity-1", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_OK));

    /* No worker ACK is sent in this adapter test, so the single V1 slot stays
       reserved and a second attempt cannot overbook it. */
    check_equal(send_join("mid-capacity-2", 2), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_ESTATE));
    ivr_control_worker_snapshot_t worker;
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(0u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(1u));
}

void test_heartbeat_updates_active_without_overwriting_room_reservation(void) {
    ivr_worker_status_view_t status;
    memset(&status, 0, sizeof(status));
    status.instance_id = "heartbeat-instance";
    status.connection_generation = 9;
    status.max_sessions = 3;
    status.lease_duration_ms = 15000;
    status.capabilities = "turboxml,control_ws,dispatch-v2,health.ready";

    g_reply_ready = 0;
    check_equal(ivr_control_gateway_send_worker_sync_v2(
                                  g_gateway, "ws-v2-heartbeat", &status), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(worker_reply_i32("status_code")), (int)(IVR_OK));

    check_equal(send_join("mid-heartbeat-reservation", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_OK));

    ivr_control_worker_snapshot_t worker;
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(0u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(1u));

    status.active_sessions = 1;
    g_reply_ready = 0;
    check_equal(ivr_control_gateway_send_worker_heartbeat(
                                  g_gateway, "heartbeat-valid", &status), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(worker_reply_i32("status_code")), (int)(IVR_OK));
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(1u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(1u));

    status.reserved_sessions = 1;
    g_reply_ready = 0;
    check_equal(ivr_control_gateway_send_worker_heartbeat(
                                  g_gateway, "heartbeat-invalid", &status), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(worker_reply_i32("status_code")), (int)(IVR_EINVAL));
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(1u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(1u));
}

void test_dispatch_deadline_releases_pending_reservation(void) {
    check_true(sync_worker("ws-deadline"));
    check_equal(send_join("mid-deadline-1", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_OK));

    ivr_control_adapter_stats_t stats;
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint32_t)(stats.assignments), (uint32_t)(1u));
    check_equal((uint32_t)(stats.assignment_high_water), (uint32_t)(1u));
    check_equal((uint32_t)(stats.bridge.request_queue_capacity), (uint32_t)(8u));

    ivr_control_assignment_t assignment;
    check_equal(ivr_control_adapter_get_assignment(
                                  g_adapter, "dispatch-mid-deadline-1",
                                  &assignment), IVR_OK);
    check_equal((int)(assignment.state), (int)(IVR_CONTROL_ASSIGNMENT_PENDING));
    ivr_thread_sleep_ms(800);
    check_equal(ivr_control_adapter_get_assignment(
                                  g_adapter, "dispatch-mid-deadline-1",
                                  &assignment), IVR_OK);
    check_equal((int)(assignment.state), (int)(IVR_CONTROL_ASSIGNMENT_REJECTED));
    check_equal((int)(assignment.status_code), (int)(IVR_ECLOSED));
    check_equal(assignment.error_code, "dispatch_timeout");

    ivr_control_worker_snapshot_t worker;
    check_equal(ivr_control_adapter_get_worker(
                                  g_adapter, "ivr-worker-test", &worker), IVR_OK);
    check_equal((uint32_t)(worker.active_sessions), (uint32_t)(0u));
    check_equal((uint32_t)(worker.reserved_sessions), (uint32_t)(0u));
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint64_t)(stats.dispatch_timeout_total), (uint64_t)(1u));
    check_equal((uint32_t)(stats.assignment_high_water), (uint32_t)(1u));
    ivr_control_adapter_poll(g_adapter);
    ivr_control_adapter_get_stats(g_adapter, &stats);
    check_equal((uint64_t)(stats.dispatch_timeout_total), (uint64_t)(1u));
}

void test_media_prepare_failure_compensates_join_and_sequence(void) {
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;
    check_true(sync_worker("ws-media-fail"));
    g_prepare_result = IVR_ESTATE;

    check_equal(send_join("mid-media-retry", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_ESTATE));
    check_equal((int)(participant_role_of(g_service, "call-42", &role)), (int)(-1));
    check_equal((int)(g_prepare_calls), (int)(1));

    g_prepare_result = IVR_OK;
    check_equal(send_join("mid-media-retry", 0), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(0));
    check_equal((uint64_t)(reply_u64("sequence")), (uint64_t)(1u));
    check_equal((int)(participant_role_of(g_service, "call-42", &role)), (int)(0));
    check_equal((int)(role), (int)(TURBO_PARTICIPANT_ROLE_CUSTOMER));
    check_equal((int)(g_prepare_calls), (int)(2));
}

void test_live_worker_sync_registration(void) {
    check_true(sync_worker("ws"));
    /* the worker is now registered with the authoritative aggregate */
    check_true(ivr_control_adapter_worker_registered(g_adapter,
                                                       "ivr-worker-test"));
}

void test_worker_disconnect_invalidates_live_registration(void) {
    check_true(sync_worker("ws-disconnect"));
    check_true(ivr_control_adapter_worker_registered(g_adapter,
                                                       "ivr-worker-test"));

    ivr_control_gateway_destroy(g_gateway);
    g_gateway = NULL;
    for (int i = 0; i < 200 &&
                    ivr_control_adapter_worker_registered(g_adapter,
                                                      "ivr-worker-test");
         i++) {
        ivr_thread_sleep_ms(20);
    }
    check_false(ivr_control_adapter_worker_registered(g_adapter,
                                                        "ivr-worker-test"));

    ivr_control_gateway_config_t config;
    memset(&config, 0, sizeof(config));
    config.worker_id = "ivr-worker-replacement";
    config.host = "127.0.0.1";
    config.port = TEST_CONTROL_WS_PORT;
    config.timeout_ms = 5000;
    config.on_reply = on_reply_cb;
    check_equal(ivr_control_gateway_create(&config, &g_ops, &g_gateway), IVR_OK);
    check_equal(ivr_control_gateway_start(g_gateway), IVR_OK);
    ivr_thread_sleep_ms(800);
    check_true(sync_worker("ws-reconnect"));
    check_false(ivr_control_adapter_worker_registered(g_adapter,
                                                        "ivr-worker-test"));
    check_true(ivr_control_adapter_worker_registered(
        g_adapter, "ivr-worker-replacement"));
    check_equal(send_join("mid-reconnect", 1), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(0));
}

void test_worker_sync_unconnected_identity_rejected(void) {
    /* a client claiming an identity with no live connection is rejected and
       never appears in the authoritative worker registry */
    ivr_control_gateway_config_t acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.worker_id = "attacker-1";
    acfg.host = "127.0.0.1";
    acfg.port = TEST_CONTROL_WS_PORT;
    acfg.timeout_ms = 5000;
    acfg.on_reply = on_reply_cb;
    ivr_command_gateway_ops_t aops;
    ivr_control_gateway_t *attacker = NULL;
    check_equal(ivr_control_gateway_create(&acfg, &aops, &attacker), IVR_OK);
    check_equal(ivr_control_gateway_start(attacker), IVR_OK);
    ivr_thread_sleep_ms(800);

    uint8_t frame[4096];
    size_t len = 0;
    check_equal(ivr_control_gateway_encode_worker_sync(
                          g_codec, "ws-spoof", "ghost-worker", frame,
                          sizeof(frame), &len), IVR_OK);
    g_reply_ready = 0;
    check_equal(ivr_control_gateway_send_frame(attacker, frame, len), IVR_OK);
    check_true(wait_reply(8000));
    check_false(ivr_control_adapter_worker_registered(g_adapter,
                                                        "ghost-worker"));

    /* the real worker (connected as its claimed id) registers fine */
    {
        int replied = 0;
        for (int attempt = 0; attempt < 20 && !replied; ++attempt) {
            char message_id[32];
            snprintf(message_id, sizeof(message_id), "ws-ok-%d", attempt);
            g_reply_ready = 0;
            check_equal(ivr_control_gateway_send_worker_sync(
                            g_gateway, message_id), IVR_OK);
            replied = wait_reply(250);
        }
        check_true(replied);
    }
    check_true(ivr_control_adapter_worker_registered(g_adapter,
                                                       "ivr-worker-test"));

    ivr_control_gateway_destroy(attacker);
}


/* P0-04.4: command authorization over tenant/room/call scope. A connected
   worker cannot bypass the configured ACL; a denied command never changes the
   authoritative room version. */
void test_apply_acl_scope_denies_cross_tenant_room_call(void) {
    turbo_room_service_t *service = turbo_room_service_create();
    check_not_null(service);
    turbo_room_config_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.room_id = "acme/room-1";
    rcfg.room_type = TURBO_ROOM_TYPE_CONFERENCE;
    check_equal((int)(turbo_room_service_create_room(service, &rcfg)), (int)(0));
    rcfg.room_id = "acme/room-2";
    check_equal((int)(turbo_room_service_create_room(service, &rcfg)), (int)(0));
    rcfg.room_id = "other/room-2";
    check_equal((int)(turbo_room_service_create_room(service, &rcfg)), (int)(0));

    ivr_control_worker_acl_entry_t acl = {
        "ivr-worker-test", "acme", "acme/room-1,acme/room-2", "call-1,call-2",
        "conference-greeting"};
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_port = 0; /* host logic only */
    cfg.worker_acls = &acl;
    cfg.worker_acl_count = 1;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &cfg, &adapter), IVR_OK);

    ivr_room_command_t cmd;
    ivr_room_command_result_t result;

    /* in-scope tenant + room + call: applied (room version advances) */
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.message_id, sizeof(cmd.message_id), "mid-ok");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ivr-worker-test");
    snprintf(cmd.room_id, sizeof(cmd.room_id), "acme/room-1");
    snprintf(cmd.call_id, sizeof(cmd.call_id), "call-1");
    cmd.call_generation = 1;
    snprintf(cmd.command, sizeof(cmd.command), "conference.join");
    snprintf(cmd.participant_role, sizeof(cmd.participant_role), "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(0));
    check_equal((uint64_t)(result.room_version), (uint64_t)(2u));

    /* cross-tenant room: denied, room version unchanged */
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.message_id, sizeof(cmd.message_id), "mid-cross");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ivr-worker-test");
    snprintf(cmd.room_id, sizeof(cmd.room_id), "other/room-2");
    snprintf(cmd.call_id, sizeof(cmd.call_id), "call-9");
    cmd.call_generation = 1;
    snprintf(cmd.command, sizeof(cmd.command), "conference.join");
    snprintf(cmd.participant_role, sizeof(cmd.participant_role), "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EAUTH));
    check_equal((uint64_t)(result.room_version), (uint64_t)(1u));
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;
    check_equal((int)(participant_role_of(service, "call-9", &role)), (int)(-1));

    /* out-of-scope room (same tenant, not listed): denied */
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.message_id, sizeof(cmd.message_id), "mid-room");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ivr-worker-test");
    snprintf(cmd.room_id, sizeof(cmd.room_id), "acme/room-3");
    snprintf(cmd.call_id, sizeof(cmd.call_id), "call-1");
    cmd.call_generation = 1;
    snprintf(cmd.command, sizeof(cmd.command), "conference.join");
    snprintf(cmd.participant_role, sizeof(cmd.participant_role), "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EAUTH));

    /* out-of-scope call: denied */
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.message_id, sizeof(cmd.message_id), "mid-call");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ivr-worker-test");
    snprintf(cmd.room_id, sizeof(cmd.room_id), "acme/room-1");
    snprintf(cmd.call_id, sizeof(cmd.call_id), "call-99");
    cmd.call_generation = 1;
    snprintf(cmd.command, sizeof(cmd.command), "conference.join");
    snprintf(cmd.participant_role, sizeof(cmd.participant_role), "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EAUTH));

    /* unlisted worker: denied (fail closed when an ACL is configured) */
    memset(&cmd, 0, sizeof(cmd));
    snprintf(cmd.message_id, sizeof(cmd.message_id), "mid-unlisted");
    snprintf(cmd.worker_id, sizeof(cmd.worker_id), "ghost-worker");
    snprintf(cmd.room_id, sizeof(cmd.room_id), "acme/room-1");
    snprintf(cmd.call_id, sizeof(cmd.call_id), "call-1");
    cmd.call_generation = 1;
    snprintf(cmd.command, sizeof(cmd.command), "conference.join");
    snprintf(cmd.participant_role, sizeof(cmd.participant_role), "caller");
    memset(&result, 0, sizeof(result));
    check_equal(ivr_control_adapter_apply(adapter, &cmd, &result), IVR_OK);
    check_equal((int)(result.status_code), (int)(IVR_EAUTH));

    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

/* P0-04.4: live command path also enforces the ACL before any dispatch or
   mutation; the worker cannot register under a scope it is not granted. */
void test_live_acl_blocks_out_of_scope_join(void) {
    /* Self-contained: this test creates its own service/adapter/gateway, so
       it must use a port distinct from the setUp adapter on TEST_CONTROL_WS_PORT. */
    turbo_room_service_t *service = make_service_with_room();
    check_not_null(service);
    ivr_control_worker_acl_entry_t acl = {
        "ivr-worker-test", "acme", "acme/room-1", "*", "conference-greeting"};
    ivr_control_adapter_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_host = "127.0.0.1";
    cfg.bind_port = TEST_CONTROL_WS_PORT + 1;
    cfg.timeout_ms = 5000;
    cfg.queue_capacity = 8;
    cfg.dedup_capacity = 8;
    cfg.worker_capacity = 1;
    cfg.dispatch_deadline_ms = 500;
    cfg.worker_acls = &acl;
    cfg.worker_acl_count = 1;
    cfg.media.prepare_caller_audio = test_prepare_caller_audio;
    cfg.media.release_caller_audio = test_release_caller_audio;
    ivr_control_adapter_t *adapter = NULL;
    check_equal(ivr_control_adapter_create(service, &cfg, &adapter), IVR_OK);
    check_equal(ivr_control_adapter_start(adapter), IVR_OK);

    ivr_control_gateway_config_t gcfg;
    memset(&gcfg, 0, sizeof(gcfg));
    gcfg.worker_id = "ivr-worker-test";
    gcfg.host = "127.0.0.1";
    gcfg.port = TEST_CONTROL_WS_PORT + 1;
    gcfg.timeout_ms = 5000;
    gcfg.on_reply = on_reply_cb;
    ivr_command_gateway_ops_t ops;
    ivr_control_gateway_t *gateway = NULL;
    check_equal(ivr_control_gateway_create(&gcfg, &ops,
                                                        &gateway), IVR_OK);
    check_equal(ivr_control_gateway_start(gateway), IVR_OK);
    ivr_thread_sleep_ms(800);

    /* register the worker (connected identity == claimed identity) */
    {
        int synced = 0;
        for (int attempt = 0; attempt < 20 && !synced; attempt++) {
            char mid[64];
            snprintf(mid, sizeof(mid), "ws-acl-%d", attempt);
            ivr_mutex_lock(&g_reply_lock);
            g_reply_ready = 0;
            ivr_mutex_unlock(&g_reply_lock);
            if (ivr_control_gateway_send_worker_sync(gateway, mid) != IVR_OK) {
                continue;
            }
            if (wait_reply(8000)) {
                synced = worker_reply_i32("status_code") == 0;
            }
        }
        check_true(synced);
    }
    check_true(ivr_control_adapter_worker_registered(adapter,
                                                       "ivr-worker-test"));

    /* join "room-42" is outside the worker scope: EAUTH, room unchanged */
    static ivr_bytes_view_t type = {"conference.join", 15};
    static ivr_bytes_view_t room = {"room-42", 7};
    static ivr_bytes_view_t call = {"call-42", 7};
    static ivr_bytes_view_t args = {"{}", 2};
    ivr_command_view_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.message_id.data = "mid-acl-1";
    cmd.message_id.size = strlen(cmd.message_id.data);
    cmd.command_type = type;
    cmd.call.room_id = room;
    cmd.call.call_id = call;
    cmd.call.call_generation = 1;
    cmd.call.expected_room_version = 1;
    cmd.args_json = args;
    ivr_mutex_lock(&g_reply_lock);
    g_reply_ready = 0;
    ivr_mutex_unlock(&g_reply_lock);
    check_equal(ops.submit_copy(ops.context, &cmd), IVR_OK);
    check_true(wait_reply(8000));
    check_equal((int)(reply_i32("status_code")), (int)(IVR_EAUTH));
    check_equal((uint64_t)(reply_u64("room_version")), (uint64_t)(1u));
    turbo_participant_role_t role = TURBO_PARTICIPANT_ROLE_GUEST;
    check_equal((int)(participant_role_of(service, "call-42", &role)), (int)(-1));

    ivr_control_gateway_destroy(gateway);
    ivr_control_adapter_stop(adapter);
    ivr_control_adapter_destroy(adapter);
    turbo_room_service_destroy(service);
}

spec("test_ivr_control_adapter") {
  before_each() { setUp(); }
  after_each() { tearDown(); }

  it("test_apply_join_leave_snapshot") { test_apply_join_leave_snapshot(); };
  it("test_apply_room_missing") { test_apply_room_missing(); };
  it("test_apply_worker_sync") { test_apply_worker_sync(); };
  it("test_worker_v2_lease_heartbeat_and_stale_generation") { test_worker_v2_lease_heartbeat_and_stale_generation(); };
  it("test_worker_v2_higher_generation_reconnect_requires_reconcile") { test_worker_v2_higher_generation_reconnect_requires_reconcile(); };
  it("test_v2_worker_without_active_health_capability_is_not_ready") { test_v2_worker_without_active_health_capability_is_not_ready(); };
  it("test_fresh_registry_requires_fenced_reconcile_for_active_worker") { test_fresh_registry_requires_fenced_reconcile_for_active_worker(); };
  it("test_live_join_is_independent_from_ivr_worker_availability") { test_live_join_is_independent_from_ivr_worker_availability(); };
  it("test_live_join_reply_idempotent_stale") { test_live_join_reply_idempotent_stale(); };
  it("test_dialog_start_creates_media_route_for_following_commands") { test_dialog_start_creates_media_route_for_following_commands(); };
  it("test_dialog_close_failure_is_forwarded_without_reactivating_route") { test_dialog_close_failure_is_forwarded_without_reactivating_route(); };
  it("test_media_cancel_tracks_the_exact_active_input") { test_media_cancel_tracks_the_exact_active_input(); };
  it("test_worker_inventory_page_is_epoch_fenced_by_adapter") { test_worker_inventory_page_is_epoch_fenced_by_adapter(); };
  it("test_worker_loss_persists_fact_before_releasing_dialog_route") { test_worker_loss_persists_fact_before_releasing_dialog_route(); };
  it("test_unresolved_close_fences_zero_resource_reconnect") { test_unresolved_close_fences_zero_resource_reconnect(); };
  it("test_rebound_route_remains_live_while_reconciling") { test_rebound_route_remains_live_while_reconciling(); };
  it("test_recovered_result_is_owner_admitted_across_epochs") { test_recovered_result_is_owner_admitted_across_epochs(); };
  it("test_live_worker_sync_registration") { test_live_worker_sync_registration(); };
  it("test_worker_disconnect_invalidates_live_registration") { test_worker_disconnect_invalidates_live_registration(); };
  it("test_worker_sync_unconnected_identity_rejected") { test_worker_sync_unconnected_identity_rejected(); };
  it("test_apply_acl_scope_denies_cross_tenant_room_call") { test_apply_acl_scope_denies_cross_tenant_room_call(); };
  it("test_live_acl_blocks_out_of_scope_join") { test_live_acl_blocks_out_of_scope_join(); };
}
