#include "../../../../internal/turbo_bind_fields.h"
#include "ivr_control_gateway.h"
#include "ivr_internal.h"
#include "ivr_frame.h"
#include "ivr_thread.h"
#include "ivr_control_ws.h"
#include "turbomedia_ivr_v2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IVR_INVENTORY_WIRE_JSON_CAPACITY (128u * 1024u)
#define IVR_INVENTORY_WIRE_FRAME_CAPACITY                              \
    (IVR_FRAME_HEADER_SIZE + IVR_INVENTORY_WIRE_JSON_CAPACITY)

struct ivr_control_gateway_s {
    ivr_control_ws_client_t *endpoint;
    ivr_mutex_t codec_lock;
    DataBind *codec;
    char worker_id[128];
    ivr_command_gateway_ops_t ops;
    void (*on_reply)(void *ctx, const uint8_t *frame, size_t len);
    void *reply_ctx;
    void (*on_connection)(void *ctx, int connected);
    void *connection_ctx;
    uint64_t sent_count;
    uint64_t rejected_count;
};

static int control_ws_gateway_send_payload(ivr_control_gateway_t *gateway,
                                       const uint8_t *payload,
                                       size_t payload_size) {
    if (!gateway || !gateway->endpoint || !payload || payload_size == 0u) {
        return IVR_EINVAL;
    }
    return ivr_control_ws_client_send_copy(gateway->endpoint, payload,
                                            payload_size);
}

/* ------------------------------------------------------------------ */
/* command -> RoomService schema message mapping                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *command;
    const char *type_name;
    uint16_t type_id;
    const char *participant_role; /* NULL when the message has no role */
    int has_expected_version;     /* message schema carries expected_room_version */
} ivr_cmd_map_t;

static const ivr_cmd_map_t kCmdMap[] = {
    {"conference.join", "ConferenceJoinCommandV1",
     IVR_TYPE_CONFERENCE_JOIN_COMMAND_V1, "caller", 1},
    {"conference.leave", "ConferenceLeaveCommandV1",
     IVR_TYPE_CONFERENCE_LEAVE_COMMAND_V1, NULL, 1},
    {"get_snapshot", "GetSnapshotCommandV1",
     IVR_TYPE_GET_SNAPSHOT_COMMAND_V1, NULL, 0},
};
#define IVR_CMD_MAP_COUNT (sizeof(kCmdMap) / sizeof(kCmdMap[0]))

static const ivr_cmd_map_t *ivr_cmd_map_find(const char *command) {
    for (size_t i = 0; i < IVR_CMD_MAP_COUNT; i++) {
        if (strcmp(kCmdMap[i].command, command) == 0) {
            return &kCmdMap[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* frame encoding (pure, testable without a peer)                      */
/* ------------------------------------------------------------------ */

static const char *view_text(const ivr_bytes_view_t *view) {
    return (view && view->data) ? view->data : "";
}

static size_t view_len(const ivr_bytes_view_t *view) {
    return (view && view->data) ? view->size : 0;
}

static int ivr_build_command_json(const ivr_cmd_map_t *map, char *buf,
                                  size_t cap, const ivr_command_view_t *cmd,
                                  const char *worker_id) {
    char num[32];
    ivr_json_builder_t jb;
    ivr_json_builder_init(&jb, buf, cap);
    ivr_json_builder_raw(&jb, "{\"message_id\":");
    ivr_json_builder_string(&jb, view_text(&cmd->message_id),
                            view_len(&cmd->message_id));
    ivr_json_builder_raw(&jb, ",\"worker_id\":");
    ivr_json_builder_string(&jb, worker_id, strlen(worker_id));
    ivr_json_builder_raw(&jb, ",\"room_id\":");
    ivr_json_builder_string(&jb, view_text(&cmd->call.room_id),
                            view_len(&cmd->call.room_id));
    ivr_json_builder_raw(&jb, ",\"call_id\":");
    ivr_json_builder_string(&jb, view_text(&cmd->call.call_id),
                            view_len(&cmd->call.call_id));
    ivr_json_builder_raw(&jb, ",\"call_generation\":");
    snprintf(num, sizeof(num), "%llu",
             (unsigned long long)cmd->call.call_generation);
    ivr_json_builder_raw(&jb, num);
    if (map->has_expected_version) {
        ivr_json_builder_raw(&jb, ",\"expected_room_version\":");
        snprintf(num, sizeof(num), "%llu",
                 (unsigned long long)cmd->call.expected_room_version);
        ivr_json_builder_raw(&jb, num);
    }
    if (map->participant_role) {
        ivr_json_builder_raw(&jb, ",\"participant_role\":\"caller\"");
    }
    ivr_json_builder_raw(&jb, "}");
    return ivr_json_builder_ok(&jb) ? 0 : -1;
}

ivr_status_t ivr_control_gateway_encode_command(
    DataBind *codec, const ivr_command_view_t *command, const char *worker_id,
    uint8_t *frame, size_t frame_cap, size_t *out_len) {
    if (!codec || !command || !worker_id || !frame || !out_len) {
        return IVR_EINVAL;
    }
    *out_len = 0;
    const ivr_cmd_map_t *map = ivr_cmd_map_find(view_text(&command->command_type));
    if (!map) {
        /* worker-local intent (rtc.*, accept, disconnect): not a RoomService
           command, so it must not be sent on the WebSocket control channel */
        return IVR_ESTATE;
    }
    char json[1024];
    if (ivr_build_command_json(map, json, sizeof(json), command, worker_id) != 0) {
        return IVR_ENOSPC;
    }
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(codec, map->type_name, DATA_BIND_FORMAT_JSON, json, strlen(json), NULL,
                                   &obj, &err) != DATA_BIND_OK) {
        return IVR_EINVAL;
    }
    uint8_t *bin = NULL;
    size_t bin_len = 0;
    if (data_bind_object_serialize_bin(codec, obj, &bin, &bin_len, &err) !=
        DATA_BIND_OK) {
        data_bind_object_free(obj);
        return IVR_ESTATE;
    }
    data_bind_object_free(obj);
    if (IVR_FRAME_HEADER_SIZE + bin_len > frame_cap) {
        data_bind_binary_free(bin);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = IVR_KIND_COMMAND;
    info.schema_type_id = map->type_id;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(bin);
        return IVR_EINVAL;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, bin, bin_len);
    *out_len = IVR_FRAME_HEADER_SIZE + bin_len;
    data_bind_binary_free(bin);
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_encode_worker_sync(
    DataBind *codec, const char *message_id, const char *worker_id,
    uint8_t *frame, size_t frame_cap, size_t *out_len) {
    if (!codec || !message_id || !worker_id || !frame || !out_len) {
        return IVR_EINVAL;
    }
    *out_len = 0;
    char json[512];
    ivr_json_builder_t jb;
    ivr_json_builder_init(&jb, json, sizeof(json));
    ivr_json_builder_raw(&jb, "{\"message_id\":");
    ivr_json_builder_string(&jb, message_id, strlen(message_id));
    ivr_json_builder_raw(&jb, ",\"worker_id\":");
    ivr_json_builder_string(&jb, worker_id, strlen(worker_id));
    ivr_json_builder_raw(&jb, "}");
    if (!ivr_json_builder_ok(&jb)) {
        return IVR_ENOSPC;
    }
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(codec, "WorkerSyncCommandV1", DATA_BIND_FORMAT_JSON, json,
                                   strlen(json), NULL, &obj, &err) != DATA_BIND_OK) {
        return IVR_EINVAL;
    }
    uint8_t *bin = NULL;
    size_t bin_len = 0;
    if (data_bind_object_serialize_bin(codec, obj, &bin, &bin_len, &err) !=
        DATA_BIND_OK) {
        data_bind_object_free(obj);
        return IVR_ESTATE;
    }
    data_bind_object_free(obj);
    if (IVR_FRAME_HEADER_SIZE + bin_len > frame_cap) {
        data_bind_binary_free(bin);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = IVR_KIND_COMMAND;
    info.schema_type_id = IVR_TYPE_WORKER_SYNC_COMMAND_V1;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(bin);
        return IVR_EINVAL;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, bin, bin_len);
    *out_len = IVR_FRAME_HEADER_SIZE + bin_len;
    data_bind_binary_free(bin);
    return IVR_OK;
}

static ivr_status_t ivr_control_gateway_encode_worker_status(
    DataBind *codec, const char *type_name, uint16_t type_id,
    const char *message_id, const char *worker_id,
    const ivr_worker_status_view_t *status, uint8_t *frame, size_t frame_cap,
    size_t *out_len) {
    char json[1024];
    char number[32];
    uint64_t health_generation;
    int health_ready;
    ivr_json_builder_t jb;
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    uint8_t *bin = NULL;
    size_t bin_len = 0;

    if (!codec || !type_name || !message_id || !worker_id || !status ||
        !frame || !out_len) {
        return IVR_EINVAL;
    }
    *out_len = 0;
    if (!status->instance_id || status->instance_id[0] == '\0' ||
        status->connection_generation == 0 || status->max_sessions == 0 ||
        status->lease_duration_ms == 0 ||
        status->active_sessions > status->max_sessions ||
        status->pending_recovery_results > IVR_MEDIA_RESULT_OUTBOX_CAPACITY ||
        status->reserved_sessions >
            status->max_sessions - status->active_sessions ||
        (status->draining != 0 && status->draining != 1) ||
        (status->health_ready != 0 && status->health_ready != 1)) {
        return IVR_EINVAL;
    }
    ivr_json_builder_init(&jb, json, sizeof(json));
    ivr_json_builder_raw(&jb, "{\"message_id\":");
    ivr_json_builder_string_cstr(&jb, message_id);
    ivr_json_builder_raw(&jb, ",\"worker_id\":");
    ivr_json_builder_string_cstr(&jb, worker_id);
    ivr_json_builder_raw(&jb, ",\"instance_id\":");
    ivr_json_builder_string_cstr(&jb, status->instance_id);
    ivr_json_builder_raw(&jb, ",\"connection_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)status->connection_generation);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"max_sessions\":");
    snprintf(number, sizeof(number), "%u", status->max_sessions);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"active_sessions\":");
    snprintf(number, sizeof(number), "%u", status->active_sessions);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"reserved_sessions\":");
    snprintf(number, sizeof(number), "%u", status->reserved_sessions);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"pending_recovery_results\":");
    snprintf(number, sizeof(number), "%u", status->pending_recovery_results);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"lease_duration_ms\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)status->lease_duration_ms);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"draining\":");
    ivr_json_builder_raw(&jb, status->draining ? "true" : "false");
    ivr_json_builder_raw(&jb, ",\"health_generation\":");
    health_generation = status->health_generation ? status->health_generation : 1u;
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)health_generation);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"health_ready\":");
    health_ready = status->pending_recovery_results == 0u &&
                   (status->health_ready ||
                    (status->capabilities &&
                     strstr(status->capabilities, "health.ready") != NULL));
    ivr_json_builder_raw(&jb, health_ready ? "true" : "false");
    ivr_json_builder_raw(&jb, ",\"capabilities\":");
    ivr_json_builder_string_cstr(
        &jb, status->capabilities ? status->capabilities : "");
    ivr_json_builder_raw(&jb, "}");
    if (!ivr_json_builder_ok(&jb)) {
        return IVR_ENOSPC;
    }
    if (data_bind_object_from(codec, type_name, DATA_BIND_FORMAT_JSON, json, strlen(json), NULL, &obj,
                                   &err) != DATA_BIND_OK) {
        return IVR_EINVAL;
    }
    if (data_bind_object_serialize_bin(codec, obj, &bin, &bin_len, &err) !=
        DATA_BIND_OK) {
        data_bind_object_free(obj);
        return IVR_ESTATE;
    }
    data_bind_object_free(obj);
    if (IVR_FRAME_HEADER_SIZE + bin_len > frame_cap) {
        data_bind_binary_free(bin);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = IVR_KIND_COMMAND;
    info.schema_type_id = type_id;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(bin);
        return IVR_EINVAL;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, bin, bin_len);
    *out_len = IVR_FRAME_HEADER_SIZE + bin_len;
    data_bind_binary_free(bin);
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_encode_worker_sync_v2(
    DataBind *codec, const char *message_id, const char *worker_id,
    const ivr_worker_status_view_t *status, uint8_t *frame, size_t frame_cap,
    size_t *out_len) {
    return ivr_control_gateway_encode_worker_status(
        codec, "WorkerSyncCommandV2", IVR_TYPE_WORKER_SYNC_COMMAND_V2,
        message_id, worker_id, status, frame, frame_cap, out_len);
}

ivr_status_t ivr_control_gateway_encode_worker_heartbeat(
    DataBind *codec, const char *message_id, const char *worker_id,
    const ivr_worker_status_view_t *status, uint8_t *frame, size_t frame_cap,
    size_t *out_len) {
    return ivr_control_gateway_encode_worker_status(
        codec, "WorkerHeartbeatV1", IVR_TYPE_WORKER_HEARTBEAT_V1, message_id,
        worker_id, status, frame, frame_cap, out_len);
}

static const char *dispatch_field(const DataBindValue *root,
                                  const char *field) {
    const DataBindValue *v = data_bind_value_get(root, field);
    const char *s = v ? tm_bind_string(v) : NULL;
    return s ? s : "";
}

static uint64_t dispatch_u64(const DataBindValue *root, const char *field) {
    const DataBindValue *v = data_bind_value_get(root, field);
    return v ? tm_bind_uint64(v) : 0;
}

static int dispatch_i32(const DataBindValue *root, const char *field) {
    const DataBindValue *v = data_bind_value_get(root, field);
    return v ? tm_bind_int32(v) : 0;
}

static int copy_schema_string(const DataBindValue *root, const char *field,
                              char *out, size_t out_size, int required) {
    const char *value = dispatch_field(root, field);
    size_t size = strlen(value);
    if (!out || out_size == 0 || size >= out_size || (required && size == 0)) {
        return -1;
    }
    memcpy(out, value, size + 1);
    return 0;
}

static ivr_status_t encode_typed_frame(
    DataBind *codec, const char *type_name, uint16_t type_id, uint8_t kind,
    const char *json, uint8_t *frame, size_t frame_capacity,
    size_t *out_size) {
    DataBindError error = DATA_BIND_ERROR_INIT;
    DataBindObject *object = NULL;
    uint8_t *binary = NULL;
    size_t binary_size = 0;

    if (!codec || !type_name || !json || !frame || !out_size ||
        frame_capacity < IVR_FRAME_HEADER_SIZE) {
        return IVR_EINVAL;
    }
    *out_size = 0;
    if (data_bind_object_from(codec, type_name, DATA_BIND_FORMAT_JSON, json, strlen(json), NULL,
                                   &object, &error) != DATA_BIND_OK ||
        data_bind_object_serialize_bin(codec, object, &binary, &binary_size,
                                       &error) != DATA_BIND_OK) {
        data_bind_object_free(object);
        return IVR_ESTATE;
    }
    data_bind_object_free(object);
    if (binary_size > frame_capacity - IVR_FRAME_HEADER_SIZE) {
        data_bind_binary_free(binary);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = kind;
    info.schema_type_id = type_id;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(binary);
        return IVR_ESTATE;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, binary, binary_size);
    *out_size = IVR_FRAME_HEADER_SIZE + binary_size;
    data_bind_binary_free(binary);
    return IVR_OK;
}

int ivr_media_prompt_open_valid(const ivr_media_command_t *command) {
    if (command->kind != IVR_MEDIA_COMMAND_SESSION_OPEN || !command->publisher_id[0] ||
        !command->publish_token[0] ||
        !memchr(command->publisher_id, '\0', sizeof(command->publisher_id)) ||
        !memchr(command->publish_token, '\0', sizeof(command->publish_token)) ||
        !memchr(command->call_id, '\0', sizeof(command->call_id))) return 0;
    return strcmp(command->publisher_id, command->call_id) != 0;
}

ivr_status_t ivr_control_gateway_decode_media_command(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_media_command_t *out) {
    ivr_frame_info_t info;
    DataBindError error = DATA_BIND_ERROR_INIT;
    DataBindObject *object = NULL;
    const DataBindValue *root;
    const char *type_name;

    if (!codec || !frame || !out) {
        return IVR_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (ivr_frame_decode(frame, len, &info) != IVR_OK ||
        info.kind != IVR_KIND_COMMAND || info.format != IVR_FMT_BIN) {
        return IVR_ESTATE;
    }
    switch (info.schema_type_id) {
        case IVR_TYPE_MEDIA_SESSION_OPEN_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_SESSION_OPEN;
            type_name = "MediaSessionOpenCommandV1";
            break;
        case IVR_TYPE_MEDIA_PROMPT_OPEN_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_SESSION_OPEN;
            type_name = "MediaPromptOpenCommandV1";
            break;
        case IVR_TYPE_MEDIA_PLAY_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_PLAY;
            type_name = "MediaPlayCommandV1";
            break;
        case IVR_TYPE_MEDIA_INPUT_START_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_INPUT_START;
            type_name = "MediaInputStartCommandV1";
            break;
        case IVR_TYPE_MEDIA_INPUT_STOP_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_INPUT_STOP;
            type_name = "MediaInputStopCommandV1";
            break;
        case IVR_TYPE_MEDIA_CANCEL_COMMAND_V2:
            out->kind = IVR_MEDIA_COMMAND_CANCEL;
            type_name = "MediaCancelCommandV2";
            break;
        case IVR_TYPE_MEDIA_SESSION_CLOSE_COMMAND_V1:
            out->kind = IVR_MEDIA_COMMAND_SESSION_CLOSE;
            type_name = "MediaSessionCloseCommandV1";
            break;
        default:
            return IVR_ESTATE;
    }
    if (data_bind_object_from(codec, type_name, DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  len - IVR_FRAME_HEADER_SIZE, NULL, &object,
                                  &error) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    root = data_bind_object_value(object);
    if (copy_schema_string(root, "message_id", out->message_id,
                           sizeof(out->message_id), 1) != 0 ||
        copy_schema_string(root, "tenant_id", out->tenant_id,
                           sizeof(out->tenant_id), 1) != 0 ||
        copy_schema_string(root, "provider_session_id",
                           out->provider_session_id,
                           sizeof(out->provider_session_id), 1) != 0 ||
        copy_schema_string(root, "dialog_id", out->dialog_id,
                           sizeof(out->dialog_id), 1) != 0 ||
        copy_schema_string(root, "worker_id", out->worker_id,
                           sizeof(out->worker_id), 1) != 0 ||
        copy_schema_string(root, "room_id", out->room_id,
                           sizeof(out->room_id), 1) != 0 ||
        copy_schema_string(root, "call_id", out->call_id,
                           sizeof(out->call_id), 1) != 0) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    out->call_generation = dispatch_u64(root, "call_generation");
    out->operation_generation = dispatch_u64(root, "operation_generation");
    out->deadline_timeout_ms = dispatch_u64(root, "deadline_timeout_ms");
    if (info.schema_type_id == IVR_TYPE_MEDIA_PROMPT_OPEN_COMMAND_V1 &&
        (copy_schema_string(root, "publisher_id", out->publisher_id, sizeof(out->publisher_id), 1) != 0 ||
         copy_schema_string(root, "publish_token", out->publish_token, sizeof(out->publish_token), 1) != 0 ||
         !ivr_media_prompt_open_valid(out))) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    if (out->kind == IVR_MEDIA_COMMAND_PLAY &&
        copy_schema_string(root, "text", out->text, sizeof(out->text), 1) != 0) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    if ((out->kind == IVR_MEDIA_COMMAND_INPUT_START ||
         out->kind == IVR_MEDIA_COMMAND_INPUT_STOP ||
         out->kind == IVR_MEDIA_COMMAND_CANCEL) &&
        (copy_schema_string(root, "input_id", out->input_id,
                            sizeof(out->input_id), 1) != 0 ||
         (out->input_generation = dispatch_u64(root, "input_generation")) == 0)) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    if (out->kind == IVR_MEDIA_COMMAND_SESSION_CLOSE &&
        copy_schema_string(root, "reason", out->reason, sizeof(out->reason),
                           0) != 0) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    data_bind_object_free(object);
    if (out->call_generation == 0 || out->operation_generation == 0 ||
        out->deadline_timeout_ms == 0) {
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_decode_dispatch(DataBind *codec,
                                                const uint8_t *frame,
                                                size_t len,
                                                ivr_call_dispatch_t *out) {
    if (!codec || !frame || !out) {
        return IVR_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    ivr_frame_info_t info;
    if (ivr_frame_decode(frame, len, &info) != IVR_OK) {
        return IVR_ESTATE;
    }
    if (info.kind != IVR_KIND_COMMAND ||
        (info.schema_type_id != IVR_TYPE_CALL_DISPATCH_COMMAND_V1 &&
         info.schema_type_id != IVR_TYPE_CALL_DISPATCH_COMMAND_V2)) {
        return IVR_ESTATE; /* not a dispatch command */
    }
    const char *type_name =
        info.schema_type_id == IVR_TYPE_CALL_DISPATCH_COMMAND_V2
            ? "CallDispatchCommandV2"
            : "CallDispatchCommandV1";
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(codec, type_name, DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    const DataBindValue *root = data_bind_object_value(obj);
    out->wire_version =
        info.schema_type_id == IVR_TYPE_CALL_DISPATCH_COMMAND_V2 ? 2u : 1u;
    snprintf(out->message_id, sizeof(out->message_id), "%s",
             dispatch_field(root, "message_id"));
    snprintf(out->worker_id, sizeof(out->worker_id), "%s",
             dispatch_field(root, "worker_id"));
    snprintf(out->room_id, sizeof(out->room_id), "%s",
             dispatch_field(root, "room_id"));
    snprintf(out->call_id, sizeof(out->call_id), "%s",
             dispatch_field(root, "call_id"));
    out->call_generation = dispatch_u64(root, "call_generation");
    out->expected_room_version = dispatch_u64(root, "expected_room_version");
    snprintf(out->content_package, sizeof(out->content_package), "%s",
             dispatch_field(root, "content_package"));
    if (out->wire_version == 2u) {
        snprintf(out->assignment_id, sizeof(out->assignment_id), "%s",
                 dispatch_field(root, "assignment_id"));
        snprintf(out->attempt_id, sizeof(out->attempt_id), "%s",
                 dispatch_field(root, "attempt_id"));
        snprintf(out->worker_instance_id,
                 sizeof(out->worker_instance_id), "%s",
                 dispatch_field(root, "worker_instance_id"));
        out->worker_connection_generation =
            dispatch_u64(root, "worker_connection_generation");
        snprintf(out->content_version, sizeof(out->content_version), "%s",
                 dispatch_field(root, "content_version"));
        out->deadline_timeout_ms =
            dispatch_u64(root, "deadline_timeout_ms");
    }
    data_bind_object_free(obj);
    if (!out->message_id[0] || !out->worker_id[0] || !out->room_id[0] ||
        !out->call_id[0] || out->call_generation == 0 ||
        !out->content_package[0] ||
        (out->wire_version == 2u &&
         (!out->assignment_id[0] || !out->attempt_id[0] ||
          !out->worker_instance_id[0] ||
          out->worker_connection_generation == 0 ||
          out->deadline_timeout_ms == 0))) {
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    return IVR_OK;
}

int ivr_control_gateway_dispatch_deadline_ok(
    const ivr_call_dispatch_t *dispatch, uint64_t received_at_ms,
    uint64_t now_ms) {
    uint64_t elapsed;
    if (!dispatch || dispatch->deadline_timeout_ms == 0) {
        return 0;
    }
    if (now_ms < received_at_ms) {
        /* Clock went backwards on the same clock source: fail closed. */
        return 0;
    }
    elapsed = now_ms - received_at_ms;
    return elapsed < dispatch->deadline_timeout_ms;
}

ivr_status_t ivr_control_gateway_decode_release(DataBind *codec,
                                               const uint8_t *frame,
                                               size_t len,
                                               ivr_call_release_t *out) {
    ivr_frame_info_t info;
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (!codec || !frame || !out) {
        return IVR_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (ivr_frame_decode(frame, len, &info) != IVR_OK ||
        info.kind != IVR_KIND_COMMAND ||
        info.schema_type_id != IVR_TYPE_CALL_RELEASE_COMMAND_V1 ||
        data_bind_object_from(codec, "CallReleaseCommandV1", DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    const DataBindValue *root = data_bind_object_value(obj);
    snprintf(out->message_id, sizeof(out->message_id), "%s",
             dispatch_field(root, "message_id"));
    snprintf(out->worker_id, sizeof(out->worker_id), "%s",
             dispatch_field(root, "worker_id"));
    snprintf(out->room_id, sizeof(out->room_id), "%s",
             dispatch_field(root, "room_id"));
    snprintf(out->call_id, sizeof(out->call_id), "%s",
             dispatch_field(root, "call_id"));
    out->call_generation = dispatch_u64(root, "call_generation");
    snprintf(out->reason, sizeof(out->reason), "%s",
             dispatch_field(root, "reason"));
    data_bind_object_free(obj);
    return IVR_OK;
}

static ivr_status_t ivr_control_gateway_encode_call_result(
    DataBind *codec, const char *type_name, uint16_t type_id,
    const char *message_id, const char *worker_id, const char *room_id,
    const char *call_id, uint64_t call_generation, int status_code,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len) {
    if (!codec || !type_name || !message_id || !worker_id || !room_id ||
        !call_id || !frame || !out_len) {
        return IVR_EINVAL;
    }
    *out_len = 0;
    char json[1024];
    char number[32];
    ivr_json_builder_t jb;
    ivr_json_builder_init(&jb, json, sizeof(json));
    ivr_json_builder_raw(&jb, "{\"message_id\":");
    ivr_json_builder_string_cstr(&jb, message_id);
    ivr_json_builder_raw(&jb, ",\"worker_id\":");
    ivr_json_builder_string_cstr(&jb, worker_id);
    ivr_json_builder_raw(&jb, ",\"room_id\":");
    ivr_json_builder_string_cstr(&jb, room_id);
    ivr_json_builder_raw(&jb, ",\"call_id\":");
    ivr_json_builder_string_cstr(&jb, call_id);
    ivr_json_builder_raw(&jb, ",\"call_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)call_generation);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"status_code\":");
    snprintf(number, sizeof(number), "%d", status_code);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"error_code\":");
    ivr_json_builder_string_cstr(&jb, error_code ? error_code : "");
    ivr_json_builder_raw(&jb, ",\"error_message\":");
    ivr_json_builder_string_cstr(&jb, error_message ? error_message : "");
    ivr_json_builder_raw(&jb, "}");
    if (!ivr_json_builder_ok(&jb)) {
        return IVR_ENOSPC;
    }
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(codec, type_name, DATA_BIND_FORMAT_JSON, json,
                                   strlen(json), NULL, &obj, &err) != DATA_BIND_OK) {
        return IVR_EINVAL;
    }
    uint8_t *bin = NULL;
    size_t bin_len = 0;
    if (data_bind_object_serialize_bin(codec, obj, &bin, &bin_len, &err) !=
        DATA_BIND_OK) {
        data_bind_object_free(obj);
        return IVR_ESTATE;
    }
    data_bind_object_free(obj);
    if (IVR_FRAME_HEADER_SIZE + bin_len > frame_cap) {
        data_bind_binary_free(bin);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = IVR_KIND_RESULT;
    info.schema_type_id = type_id;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(bin);
        return IVR_EINVAL;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, bin, bin_len);
    *out_len = IVR_FRAME_HEADER_SIZE + bin_len;
    data_bind_binary_free(bin);
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_encode_dispatch_result(
    DataBind *codec, const ivr_call_dispatch_t *dispatch, int status_code,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len) {
    if (!dispatch) {
        return IVR_EINVAL;
    }
    return ivr_control_gateway_encode_call_result(
        codec, "CallDispatchResultV1", IVR_TYPE_CALL_DISPATCH_RESULT_V1,
        dispatch->message_id, dispatch->worker_id, dispatch->room_id,
        dispatch->call_id, dispatch->call_generation, status_code, error_code,
        error_message, frame, frame_cap, out_len);
}

ivr_status_t ivr_control_gateway_encode_dispatch_result_v2(
    DataBind *codec, const ivr_call_dispatch_t *dispatch, int status_code,
    uint32_t active_sessions, uint32_t max_sessions,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len) {
    if (!codec || !dispatch || dispatch->wire_version != 2u ||
        !dispatch->assignment_id[0] || !dispatch->attempt_id[0] ||
        !dispatch->worker_instance_id[0] ||
        dispatch->worker_connection_generation == 0 || max_sessions == 0 ||
        active_sessions > max_sessions || !frame || !out_len) {
        return IVR_EINVAL;
    }
    *out_len = 0;
    char json[2048];
    char number[32];
    ivr_json_builder_t jb;
    ivr_json_builder_init(&jb, json, sizeof(json));
#define IVR_V2_RESULT_STRING(name, value)                                      \
    do {                                                                        \
        ivr_json_builder_raw(&jb, ",\"" name "\":");                        \
        ivr_json_builder_string_cstr(&jb, (value));                             \
    } while (0)
    ivr_json_builder_raw(&jb, "{\"message_id\":");
    ivr_json_builder_string_cstr(&jb, dispatch->message_id);
    IVR_V2_RESULT_STRING("assignment_id", dispatch->assignment_id);
    IVR_V2_RESULT_STRING("attempt_id", dispatch->attempt_id);
    IVR_V2_RESULT_STRING("worker_id", dispatch->worker_id);
    IVR_V2_RESULT_STRING("worker_instance_id", dispatch->worker_instance_id);
    ivr_json_builder_raw(&jb, ",\"worker_connection_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)dispatch->worker_connection_generation);
    ivr_json_builder_raw(&jb, number);
    IVR_V2_RESULT_STRING("room_id", dispatch->room_id);
    IVR_V2_RESULT_STRING("call_id", dispatch->call_id);
    ivr_json_builder_raw(&jb, ",\"call_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)dispatch->call_generation);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"status_code\":");
    snprintf(number, sizeof(number), "%d", status_code);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"active_sessions\":");
    snprintf(number, sizeof(number), "%u", active_sessions);
    ivr_json_builder_raw(&jb, number);
    ivr_json_builder_raw(&jb, ",\"max_sessions\":");
    snprintf(number, sizeof(number), "%u", max_sessions);
    ivr_json_builder_raw(&jb, number);
    IVR_V2_RESULT_STRING("error_code", error_code ? error_code : "");
    IVR_V2_RESULT_STRING("error_message", error_message ? error_message : "");
    ivr_json_builder_raw(&jb, "}");
#undef IVR_V2_RESULT_STRING
    if (!ivr_json_builder_ok(&jb)) {
        return IVR_ENOSPC;
    }
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    if (data_bind_object_from(codec, "CallDispatchResultV2", DATA_BIND_FORMAT_JSON, json,
                                   strlen(json), NULL, &obj, &err) != DATA_BIND_OK) {
        return IVR_EINVAL;
    }
    uint8_t *bin = NULL;
    size_t bin_len = 0;
    if (data_bind_object_serialize_bin(codec, obj, &bin, &bin_len, &err) !=
        DATA_BIND_OK) {
        data_bind_object_free(obj);
        return IVR_ESTATE;
    }
    data_bind_object_free(obj);
    if (IVR_FRAME_HEADER_SIZE + bin_len > frame_cap) {
        data_bind_binary_free(bin);
        return IVR_ENOSPC;
    }
    ivr_frame_info_t info;
    memset(&info, 0, sizeof(info));
    info.format = IVR_FMT_BIN;
    info.kind = IVR_KIND_RESULT;
    info.schema_type_id = IVR_TYPE_CALL_DISPATCH_RESULT_V2;
    info.schema_major = IVR_SCHEMA_MAJOR;
    info.schema_minor = IVR_SCHEMA_MINOR;
    if (ivr_frame_encode(frame, &info) != IVR_OK) {
        data_bind_binary_free(bin);
        return IVR_EINVAL;
    }
    memcpy(frame + IVR_FRAME_HEADER_SIZE, bin, bin_len);
    *out_len = IVR_FRAME_HEADER_SIZE + bin_len;
    data_bind_binary_free(bin);
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_encode_release_result(
    DataBind *codec, const ivr_call_release_t *release, int status_code,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len) {
    if (!release) {
        return IVR_EINVAL;
    }
    return ivr_control_gateway_encode_call_result(
        codec, "CallReleaseResultV1", IVR_TYPE_CALL_RELEASE_RESULT_V1,
        release->message_id, release->worker_id, release->room_id,
        release->call_id, release->call_generation, status_code, error_code,
        error_message, frame, frame_cap, out_len);
}

ivr_status_t ivr_control_gateway_send_dispatch_result(
    ivr_control_gateway_t *gateway, const ivr_call_dispatch_t *dispatch,
    int status_code, const char *error_code, const char *error_message) {
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4096u];
    size_t len = 0;
    if (!gateway || !gateway->endpoint || !dispatch) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    ivr_status_t encode_status = ivr_control_gateway_encode_dispatch_result(
        gateway->codec, dispatch, status_code, error_code, error_message,
        frame, sizeof(frame), &len);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (encode_status != IVR_OK) {
        return IVR_ESTATE;
    }
    return control_ws_gateway_send_payload(gateway, frame, len) == SALTS_OK
               ? IVR_OK
               : IVR_ENOSPC;
}

ivr_status_t ivr_control_gateway_send_dispatch_result_v2(
    ivr_control_gateway_t *gateway, const ivr_call_dispatch_t *dispatch,
    int status_code, uint32_t active_sessions, uint32_t max_sessions,
    const char *error_code, const char *error_message) {
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4096u];
    size_t len = 0;
    if (!gateway || !gateway->endpoint || !dispatch) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    ivr_status_t encode_status = ivr_control_gateway_encode_dispatch_result_v2(
        gateway->codec, dispatch, status_code, active_sessions,
        max_sessions, error_code, error_message, frame, sizeof(frame), &len);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (encode_status != IVR_OK) {
        return IVR_ESTATE;
    }
    return control_ws_gateway_send_payload(gateway, frame, len) == SALTS_OK
               ? IVR_OK
               : IVR_ENOSPC;
}

ivr_status_t ivr_control_gateway_send_release_result(
    ivr_control_gateway_t *gateway, const ivr_call_release_t *release,
    int status_code, const char *error_code, const char *error_message) {
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4096u];
    size_t len = 0;
    if (!gateway || !gateway->endpoint || !release) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    ivr_status_t encode_status = ivr_control_gateway_encode_release_result(
        gateway->codec, release, status_code, error_code, error_message,
        frame, sizeof(frame), &len);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (encode_status != IVR_OK) {
        return IVR_ESTATE;
    }
    return control_ws_gateway_send_payload(gateway, frame, len) == SALTS_OK
               ? IVR_OK
               : IVR_ENOSPC;
}

ivr_status_t ivr_control_gateway_decode_result(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_command_result_envelope_t *out) {
    ivr_frame_info_t info;
    DataBindError err = DATA_BIND_ERROR_INIT;
    DataBindObject *obj = NULL;
    const DataBindValue *root;

    if (!codec || !frame || !out) {
        return IVR_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (ivr_frame_decode(frame, len, &info) != IVR_OK ||
        info.kind != IVR_KIND_RESULT ||
        info.schema_type_id != IVR_TYPE_IVR_COMMAND_RESULT_V1) {
        return IVR_ESTATE;
    }
    if (data_bind_object_from(codec, "IvrCommandResultV1", DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  len - IVR_FRAME_HEADER_SIZE, NULL, &obj,
                                  &err) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    root = data_bind_object_value(obj);
    snprintf(out->message_id, sizeof(out->message_id), "%s",
             dispatch_field(root, "message_id"));
    snprintf(out->worker_id, sizeof(out->worker_id), "%s",
             dispatch_field(root, "worker_id"));
    snprintf(out->room_id, sizeof(out->room_id), "%s",
             dispatch_field(root, "room_id"));
    snprintf(out->call_id, sizeof(out->call_id), "%s",
             dispatch_field(root, "call_id"));
    out->call_generation = dispatch_u64(root, "call_generation");
    out->status_code = dispatch_i32(root, "status_code");
    out->room_version = dispatch_u64(root, "room_version");
    out->sequence = dispatch_u64(root, "sequence");
    snprintf(out->error_code, sizeof(out->error_code), "%s",
             dispatch_field(root, "error_code"));
    snprintf(out->error_message, sizeof(out->error_message), "%s",
             dispatch_field(root, "error_message"));
    data_bind_object_free(obj);
    return IVR_OK;
}

/* ------------------------------------------------------------------ */
/* WebSocket reply ingress                                              */
/* ------------------------------------------------------------------ */

static void control_ws_on_message(void *ctx, const uint8_t *message,
                              size_t message_size) {
    ivr_control_gateway_t *g = (ivr_control_gateway_t *)ctx;
    if (!g || !g->on_reply || !message || message_size == 0u) {
        return;
    }
    g->on_reply(g->reply_ctx, message, message_size);
}

static void control_ws_on_connection_state(void *ctx, int connected) {
    ivr_control_gateway_t *gateway = (ivr_control_gateway_t *)ctx;
    if (!gateway || !gateway->on_connection) return;
    gateway->on_connection(gateway->connection_ctx, connected);
}

/* ------------------------------------------------------------------ */
/* ivr_command_gateway_ops_t                                           */
/* ------------------------------------------------------------------ */

static ivr_status_t control_ws_submit_copy(void *context,
                                       const ivr_command_view_t *command) {
    ivr_control_gateway_t *g = (ivr_control_gateway_t *)context;
    if (!g || !g->endpoint || !command) {
        return IVR_EINVAL;
    }
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 64u * 1024u];
    size_t len = 0;
    ivr_mutex_lock(&g->codec_lock);
    ivr_status_t rc = ivr_control_gateway_encode_command(
        g->codec, command, g->worker_id, frame, sizeof(frame), &len);
    ivr_mutex_unlock(&g->codec_lock);
    if (rc != IVR_OK) {
        g->rejected_count++;
        return rc;
    }
    int send_rc = control_ws_gateway_send_payload(g, frame, len);
    if (send_rc != SALTS_OK) {
        g->rejected_count++;
        return IVR_ENOSPC;
    }
    g->sent_count++;
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_send_worker_sync(
    ivr_control_gateway_t *gateway, const char *message_id) {
    if (!gateway || !gateway->endpoint || !message_id) {
        return IVR_EINVAL;
    }
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4u * 1024u];
    size_t len = 0;
    ivr_mutex_lock(&gateway->codec_lock);
    ivr_status_t encode_status = ivr_control_gateway_encode_worker_sync(
        gateway->codec, message_id, gateway->worker_id, frame, sizeof(frame),
        &len);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (encode_status != IVR_OK) {
        return IVR_ESTATE;
    }
    if (control_ws_gateway_send_payload(gateway, frame, len) != SALTS_OK) {
        return IVR_ENOSPC;
    }
    return IVR_OK;
}

static ivr_status_t ivr_control_gateway_send_worker_status(
    ivr_control_gateway_t *gateway, const char *message_id,
    const ivr_worker_status_view_t *status, int heartbeat) {
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4u * 1024u];
    size_t len = 0;
    ivr_status_t rc;
    if (!gateway || !gateway->endpoint || !message_id || !status) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    rc = heartbeat ? ivr_control_gateway_encode_worker_heartbeat(
                         gateway->codec, message_id, gateway->worker_id,
                         status, frame, sizeof(frame), &len)
                   : ivr_control_gateway_encode_worker_sync_v2(
                         gateway->codec, message_id, gateway->worker_id,
                         status, frame, sizeof(frame), &len);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (rc != IVR_OK) {
        return rc;
    }
    return control_ws_gateway_send_payload(gateway, frame, len) == SALTS_OK
               ? IVR_OK
               : IVR_ENOSPC;
}

ivr_status_t ivr_control_gateway_send_worker_sync_v2(
    ivr_control_gateway_t *gateway, const char *message_id,
    const ivr_worker_status_view_t *status) {
    return ivr_control_gateway_send_worker_status(gateway, message_id, status,
                                                  0);
}

ivr_status_t ivr_control_gateway_send_worker_heartbeat(
    ivr_control_gateway_t *gateway, const char *message_id,
    const ivr_worker_status_view_t *status) {
    return ivr_control_gateway_send_worker_status(gateway, message_id, status,
                                                  1);
}

ivr_status_t ivr_control_gateway_send_frame(ivr_control_gateway_t *gateway,
                                            const uint8_t *frame, size_t len) {
    if (!gateway || !gateway->endpoint || (!frame && len > 0)) {
        return IVR_EINVAL;
    }
    if (control_ws_gateway_send_payload(gateway, frame, len) != SALTS_OK) {
        return IVR_ENOSPC;
    }
    return IVR_OK;
}

void ivr_media_result_init(ivr_media_command_result_t *result,
                           const ivr_media_command_t *command) {
    memset(result, 0, sizeof(*result));
    memcpy(result->message_id, command->message_id, sizeof(result->message_id));
    memcpy(result->tenant_id, command->tenant_id, sizeof(result->tenant_id));
    memcpy(result->provider_session_id, command->provider_session_id,
           sizeof(result->provider_session_id));
    memcpy(result->dialog_id, command->dialog_id, sizeof(result->dialog_id));
    memcpy(result->worker_id, command->worker_id, sizeof(result->worker_id));
    memcpy(result->room_id, command->room_id, sizeof(result->room_id));
    memcpy(result->call_id, command->call_id, sizeof(result->call_id));
    result->call_generation = command->call_generation;
    result->operation_generation = command->operation_generation;
    result->operation_kind = command->kind;
}

int ivr_media_result_same_operation(const ivr_media_command_result_t *a,
                                    const ivr_media_command_result_t *b) {
    return a->call_generation == b->call_generation &&
           a->operation_generation == b->operation_generation &&
           strcmp(a->message_id, b->message_id) == 0 &&
           strcmp(a->tenant_id, b->tenant_id) == 0 &&
           strcmp(a->provider_session_id, b->provider_session_id) == 0 &&
           strcmp(a->dialog_id, b->dialog_id) == 0 &&
           strcmp(a->worker_id, b->worker_id) == 0 &&
           strcmp(a->room_id, b->room_id) == 0 &&
           strcmp(a->call_id, b->call_id) == 0;
}

int ivr_media_result_equal(const ivr_media_command_result_t *a,
                           const ivr_media_command_result_t *b) {
    return ivr_media_result_same_operation(a, b) &&
           a->status_code == b->status_code &&
           strcmp(a->error_code, b->error_code) == 0 &&
           strcmp(a->error_message, b->error_message) == 0;
}

int ivr_media_recovery_equal(const ivr_media_command_result_t *a,
                             const ivr_media_command_result_t *b) {
    return ivr_media_result_equal(a, b) &&
           a->origin_epoch == b->origin_epoch &&
           a->operation_kind == b->operation_kind &&
           strcmp(a->worker_instance_id, b->worker_instance_id) == 0;
}

static int media_result_valid(const ivr_media_command_result_t *result) {
    if (!result || result->call_generation == 0u ||
        result->operation_generation == 0u || result->status_code > 0) return 0;
#define RESULT_FIELD_VALID(field, required) \
    (memchr(result->field, '\0', sizeof(result->field)) != NULL && \
     (!(required) || result->field[0] != '\0'))
    return RESULT_FIELD_VALID(message_id, 1) &&
           RESULT_FIELD_VALID(tenant_id, 1) &&
           RESULT_FIELD_VALID(provider_session_id, 1) &&
           RESULT_FIELD_VALID(dialog_id, 1) &&
           RESULT_FIELD_VALID(worker_id, 1) &&
           RESULT_FIELD_VALID(room_id, 1) &&
           RESULT_FIELD_VALID(call_id, 1) &&
           RESULT_FIELD_VALID(error_code, 0) &&
           RESULT_FIELD_VALID(error_message, 0);
#undef RESULT_FIELD_VALID
}

static int media_result_is_recovery(ivr_media_result_kind_t kind) {
    return kind == IVR_MEDIA_RESULT_RECOVERED ||
           kind == IVR_MEDIA_RESULT_RECOVERED_RECEIPT;
}

static int media_recovery_valid(const ivr_media_command_result_t *result) {
    return result->origin_epoch > 0u &&
           result->delivery_epoch > result->origin_epoch &&
           result->operation_kind >= IVR_MEDIA_COMMAND_SESSION_OPEN &&
           result->operation_kind <= IVR_MEDIA_COMMAND_SESSION_CLOSE &&
           result->worker_instance_id[0] != '\0' &&
           memchr(result->worker_instance_id, '\0',
                  sizeof(result->worker_instance_id)) != NULL;
}

static uint16_t media_result_type(ivr_media_result_kind_t kind) {
    switch (kind) {
    case IVR_MEDIA_RESULT_OUTCOME: return IVR_TYPE_MEDIA_COMMAND_RESULT_V1;
    case IVR_MEDIA_RESULT_RECEIPT: return IVR_TYPE_MEDIA_RESULT_RECEIPT_V1;
    case IVR_MEDIA_RESULT_RECOVERED: return IVR_TYPE_MEDIA_RECOVERED_RESULT_V1;
    case IVR_MEDIA_RESULT_RECOVERED_RECEIPT: return IVR_TYPE_MEDIA_RECOVERED_RECEIPT_V1;
    default: return 0u;
    }
}

ivr_status_t ivr_media_result_encode(
    DataBind *codec, ivr_media_result_kind_t kind,
    const ivr_media_command_result_t *result,
    uint8_t *frame, size_t capacity, size_t *out_size) {
    char json[8192];
    char number[32];
    ivr_json_builder_t builder;
    const uint16_t type = media_result_type(kind);
    if (!media_result_valid(result) || !type ||
        (media_result_is_recovery(kind) && !media_recovery_valid(result)))
        return IVR_EINVAL;
    ivr_json_builder_init(&builder, json, sizeof(json));
#define MEDIA_RESULT_STRING(name) \
    do { \
        ivr_json_builder_raw(&builder, ",\"" #name "\":"); \
        ivr_json_builder_string_cstr(&builder, result->name); \
    } while (0)
    ivr_json_builder_raw(&builder, "{\"message_id\":");
    ivr_json_builder_string_cstr(&builder, result->message_id);
    MEDIA_RESULT_STRING(tenant_id);
    MEDIA_RESULT_STRING(provider_session_id);
    MEDIA_RESULT_STRING(dialog_id);
    MEDIA_RESULT_STRING(worker_id);
    MEDIA_RESULT_STRING(room_id);
    MEDIA_RESULT_STRING(call_id);
    ivr_json_builder_raw(&builder, ",\"call_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)result->call_generation);
    ivr_json_builder_raw(&builder, number);
    ivr_json_builder_raw(&builder, ",\"operation_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)result->operation_generation);
    ivr_json_builder_raw(&builder, number);
    ivr_json_builder_raw(&builder, ",\"status_code\":");
    snprintf(number, sizeof(number), "%d", result->status_code);
    ivr_json_builder_raw(&builder, number);
    MEDIA_RESULT_STRING(error_code);
    MEDIA_RESULT_STRING(error_message);
    if (media_result_is_recovery(kind)) {
        MEDIA_RESULT_STRING(worker_instance_id);
        ivr_json_builder_raw(&builder, ",\"origin_epoch\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)result->origin_epoch);
        ivr_json_builder_raw(&builder, number);
        ivr_json_builder_raw(&builder, ",\"delivery_epoch\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)result->delivery_epoch);
        ivr_json_builder_raw(&builder, number);
        ivr_json_builder_raw(&builder, ",\"operation_kind\":");
        snprintf(number, sizeof(number), "%u", (unsigned)result->operation_kind);
        ivr_json_builder_raw(&builder, number);
    }
    ivr_json_builder_raw(&builder, "}");
#undef MEDIA_RESULT_STRING
    if (!ivr_json_builder_ok(&builder)) return IVR_ENOSPC;
    return encode_typed_frame(codec, ivr_frame_type_name(type), type,
                              IVR_KIND_RESULT, json, frame, capacity, out_size);
}

ivr_status_t ivr_media_result_decode(
    DataBind *codec, ivr_media_result_kind_t kind,
    const uint8_t *frame, size_t size, ivr_media_command_result_t *out) {
    const uint16_t type = media_result_type(kind);
    ivr_frame_info_t info;
    DataBindError error = DATA_BIND_ERROR_INIT;
    DataBindObject *object = NULL;
    if (!codec || !frame || !out || !type) return IVR_EINVAL;
    memset(out, 0, sizeof(*out));
    if (ivr_frame_decode(frame, size, &info) != IVR_OK ||
        info.format != IVR_FMT_BIN || info.kind != IVR_KIND_RESULT ||
        info.schema_type_id != type ||
        data_bind_object_from(codec, ivr_frame_type_name(type), DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  size - IVR_FRAME_HEADER_SIZE, NULL, &object,
                                  &error) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    const DataBindValue *root = data_bind_object_value(object);
    const DataBindValue *status = data_bind_value_get(root, "status_code");
#define RESULT_COPY(field, required) \
    (copy_schema_string(root, #field, out->field, sizeof(out->field), required) == 0)
    int copied = RESULT_COPY(message_id, 1) &&
        RESULT_COPY(tenant_id, 1) && RESULT_COPY(provider_session_id, 1) &&
        RESULT_COPY(dialog_id, 1) && RESULT_COPY(worker_id, 1) &&
        RESULT_COPY(room_id, 1) && RESULT_COPY(call_id, 1) &&
        RESULT_COPY(error_code, 0) && RESULT_COPY(error_message, 0);
    if (media_result_is_recovery(kind)) {
        copied = copied && RESULT_COPY(worker_instance_id, 1);
        out->origin_epoch = dispatch_u64(root, "origin_epoch");
        out->delivery_epoch = dispatch_u64(root, "delivery_epoch");
        const uint64_t operation_kind = dispatch_u64(root, "operation_kind");
        if (operation_kind >= IVR_MEDIA_COMMAND_SESSION_OPEN &&
            operation_kind <= IVR_MEDIA_COMMAND_SESSION_CLOSE)
            out->operation_kind = (ivr_media_command_kind_t)operation_kind;
        else
            copied = 0;
    }
#undef RESULT_COPY
    out->call_generation = dispatch_u64(root, "call_generation");
    out->operation_generation = dispatch_u64(root, "operation_generation");
    out->status_code = status ? tm_bind_int32(status) : 1;
    data_bind_object_free(object);
    if (!copied || !media_result_valid(out) ||
        (media_result_is_recovery(kind) && !media_recovery_valid(out))) {
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    return IVR_OK;
}

ivr_status_t ivr_media_result_outbox_reserve(
    ivr_media_result_outbox_t *outbox, uint64_t epoch,
    const ivr_media_command_t *command, ivr_media_command_result_t **out_result) {
    if (!outbox || !command || !out_result || epoch == 0u) return IVR_EINVAL;
    *out_result = NULL;
    if (outbox->count != 0u && outbox->epoch != epoch) return IVR_ESTALE;
    if (outbox->count == IVR_MEDIA_RESULT_OUTBOX_CAPACITY) return IVR_ENOSPC;
    ivr_media_command_result_t result;
    ivr_media_result_init(&result, command);
    if (!media_result_valid(&result)) return IVR_EINVAL;
    for (size_t i = 0u; i < outbox->count; ++i) {
        const ivr_media_command_result_t *pending = &outbox->entries[
            (outbox->head + i) % IVR_MEDIA_RESULT_OUTBOX_CAPACITY];
        if (strcmp(pending->message_id, result.message_id) == 0 ||
            (pending->call_generation == result.call_generation &&
             pending->operation_generation == result.operation_generation &&
             strcmp(pending->tenant_id, result.tenant_id) == 0 &&
             strcmp(pending->provider_session_id, result.provider_session_id) == 0 &&
             strcmp(pending->dialog_id, result.dialog_id) == 0))
            return IVR_EBUSY;
    }
    const size_t index =
        (outbox->head + outbox->count) % IVR_MEDIA_RESULT_OUTBOX_CAPACITY;
    outbox->entries[index] = result;
    outbox->epoch = epoch;
    ++outbox->count;
    *out_result = &outbox->entries[index];
    return IVR_OK;
}

const ivr_media_command_result_t *ivr_media_result_outbox_head(
    const ivr_media_result_outbox_t *outbox, uint64_t epoch) {
    return outbox && outbox->count != 0u && outbox->epoch == epoch
        ? &outbox->entries[outbox->head] : NULL;
}

ivr_status_t ivr_media_result_outbox_accept(
    ivr_media_result_outbox_t *outbox, uint64_t epoch,
    const ivr_media_command_result_t *receipt) {
    if (!outbox || !receipt) return IVR_EINVAL;
    if (outbox->count == 0u) return IVR_ENOTFOUND;
    const ivr_media_command_result_t *head =
        ivr_media_result_outbox_head(outbox, epoch);
    if (!head || !media_result_valid(receipt) ||
        !ivr_media_result_equal(head, receipt)) return IVR_ESTALE;
    memset(&outbox->entries[outbox->head], 0, sizeof(outbox->entries[0]));
    outbox->head = (outbox->head + 1u) % IVR_MEDIA_RESULT_OUTBOX_CAPACITY;
    --outbox->count;
    return IVR_OK;
}

ivr_status_t ivr_media_result_outbox_recovery_head(
    const ivr_media_result_outbox_t *outbox, uint64_t delivery_epoch,
    const char *worker_instance_id, ivr_media_command_result_t *out) {
    if (!outbox || !worker_instance_id || !out) return IVR_EINVAL;
    if (outbox->count == 0u) return IVR_ENOTFOUND;
    if (delivery_epoch <= outbox->epoch) return IVR_ESTALE;
    const size_t len = strlen(worker_instance_id);
    if (!len || len >= sizeof(out->worker_instance_id)) return IVR_EINVAL;
    *out = outbox->entries[outbox->head];
    memcpy(out->worker_instance_id, worker_instance_id, len + 1u);
    out->origin_epoch = outbox->epoch;
    out->delivery_epoch = delivery_epoch;
    return media_result_valid(out) && media_recovery_valid(out)
        ? IVR_OK : IVR_EINVAL;
}

ivr_status_t ivr_media_result_outbox_accept_recovery(
    ivr_media_result_outbox_t *outbox, uint64_t delivery_epoch,
    const char *worker_instance_id, const ivr_media_command_result_t *receipt) {
    ivr_media_command_result_t expected;
    if (!receipt) return IVR_EINVAL;
    const ivr_status_t rc = ivr_media_result_outbox_recovery_head(
        outbox, delivery_epoch, worker_instance_id, &expected);
    if (rc != IVR_OK) return rc;
    if (!media_result_valid(receipt) || !media_recovery_valid(receipt) ||
        receipt->delivery_epoch != delivery_epoch ||
        !ivr_media_recovery_equal(&expected, receipt)) return IVR_ESTALE;
    /* The exact recovery receipt settles the original slot, not a new op. */
    return ivr_media_result_outbox_accept(outbox, outbox->epoch, receipt);
}

ivr_status_t ivr_control_gateway_send_media_result(
    ivr_control_gateway_t *gateway, ivr_media_result_kind_t kind,
    const ivr_media_command_result_t *result) {
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 4096u];
    size_t frame_size = 0u;
    if (!gateway || !gateway->endpoint ||
        (kind != IVR_MEDIA_RESULT_OUTCOME && kind != IVR_MEDIA_RESULT_RECOVERED))
        return IVR_EINVAL;
    ivr_mutex_lock(&gateway->codec_lock);
    ivr_status_t status = ivr_media_result_encode(
        gateway->codec, kind, result, frame, sizeof(frame), &frame_size);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (status != IVR_OK) return status;
    return ivr_control_gateway_send_frame(gateway, frame, frame_size);
}

ivr_status_t ivr_control_gateway_send_media_event(
    ivr_control_gateway_t *gateway, const char *worker_id,
    const ivr_event_view_t *event, uint64_t occurred_at_ms) {
    char json[8192];
    char number[32];
    uint8_t frame[IVR_FRAME_HEADER_SIZE + 8192u];
    size_t frame_size = 0;
    ivr_json_builder_t builder;
    ivr_status_t status;

    if (!gateway || !gateway->endpoint || !worker_id || !worker_id[0] || !event ||
        !event->call.tenant_id.data || event->call.tenant_id.size == 0 ||
        !event->call.provider_session_id.data ||
        event->call.provider_session_id.size == 0 ||
        !event->call.dialog_id.data || event->call.dialog_id.size == 0 ||
        !event->event_type.data || event->event_type.size == 0) {
        return IVR_EINVAL;
    }
    ivr_json_builder_init(&builder, json, sizeof(json));
#define MEDIA_EVENT_VIEW(name, view)                                          \
    do {                                                                       \
        ivr_json_builder_raw(&builder, ",\"" name "\":");                \
        ivr_json_builder_string(&builder, (view).data, (view).size);           \
    } while (0)
    ivr_json_builder_raw(&builder, "{\"event_id\":");
    ivr_json_builder_string(&builder, event->event_id.data,
                            event->event_id.size);
    MEDIA_EVENT_VIEW("tenant_id", event->call.tenant_id);
    MEDIA_EVENT_VIEW("provider_session_id", event->call.provider_session_id);
    MEDIA_EVENT_VIEW("dialog_id", event->call.dialog_id);
    ivr_json_builder_raw(&builder, ",\"worker_id\":");
    ivr_json_builder_string_cstr(&builder, worker_id);
    MEDIA_EVENT_VIEW("room_id", event->call.room_id);
    MEDIA_EVENT_VIEW("call_id", event->call.call_id);
    ivr_json_builder_raw(&builder, ",\"call_generation\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)event->call.call_generation);
    ivr_json_builder_raw(&builder, number);
    ivr_json_builder_raw(&builder, ",\"sequence\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)event->sequence);
    ivr_json_builder_raw(&builder, number);
    MEDIA_EVENT_VIEW("event_type", event->event_type);
    ivr_json_builder_raw(&builder, ",\"occurred_at_ms\":");
    snprintf(number, sizeof(number), "%llu",
             (unsigned long long)occurred_at_ms);
    ivr_json_builder_raw(&builder, number);
    MEDIA_EVENT_VIEW("input_id", event->input_id);
    MEDIA_EVENT_VIEW("input_value", event->input_value);
    MEDIA_EVENT_VIEW("payload_json", event->payload_json);
    ivr_json_builder_raw(&builder, "}");
#undef MEDIA_EVENT_VIEW
    if (!ivr_json_builder_ok(&builder)) {
        return IVR_ENOSPC;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    status = encode_typed_frame(gateway->codec, "MediaEventV1",
                                IVR_TYPE_MEDIA_EVENT_V1, IVR_KIND_EVENT, json,
                                frame, sizeof(frame), &frame_size);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (status != IVR_OK) {
        return status;
    }
    return ivr_control_gateway_send_frame(gateway, frame, frame_size);
}

ivr_status_t ivr_control_gateway_decode_inventory_query(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_worker_inventory_request_t *out) {
    ivr_frame_info_t info;
    DataBindError error = DATA_BIND_ERROR_INIT;
    DataBindObject *object = NULL;
    const DataBindValue *root;
    uint64_t inventory_version;
    uint64_t cursor;
    uint64_t limit;

    if (!codec || !frame || !out) {
        return IVR_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (ivr_frame_decode(frame, len, &info) != IVR_OK ||
        info.format != IVR_FMT_BIN || info.kind != IVR_KIND_COMMAND ||
        info.schema_type_id != IVR_TYPE_WORKER_MEDIA_INVENTORY_QUERY_V1 ||
        data_bind_object_from(codec, "WorkerMediaInventoryQueryV1", DATA_BIND_FORMAT_BINARY,
                                  frame + IVR_FRAME_HEADER_SIZE,
                                  len - IVR_FRAME_HEADER_SIZE, NULL, &object,
                                  &error) != DATA_BIND_OK) {
        return IVR_ESTATE;
    }
    root = data_bind_object_value(object);
    inventory_version = dispatch_u64(root, "inventory_version");
    cursor = dispatch_u64(root, "cursor");
    limit = dispatch_u64(root, "limit");
    if (copy_schema_string(root, "message_id", out->message_id,
                           sizeof(out->message_id), 1) != 0 ||
        copy_schema_string(root, "worker_id", out->worker_id,
                           sizeof(out->worker_id), 1) != 0 ||
        inventory_version > UINT32_MAX || cursor > UINT32_MAX ||
        limit > UINT32_MAX) {
        data_bind_object_free(object);
        memset(out, 0, sizeof(*out));
        return IVR_ESTATE;
    }
    out->query.inventory_version = (uint32_t)inventory_version;
    out->query.expected_revision =
        dispatch_u64(root, "expected_revision");
    out->query.cursor = (uint32_t)cursor;
    out->query.limit = (uint32_t)limit;
    data_bind_object_free(object);
    if (out->query.inventory_version != IVR_WORKER_INVENTORY_VERSION) {
        return IVR_EVERSION;
    }
    if (out->query.limit == 0 ||
        out->query.limit > IVR_WORKER_INVENTORY_MAX_PAGE_SIZE) {
        return IVR_EINVAL;
    }
    return IVR_OK;
}

static const char *inventory_state_name(ivr_worker_resource_state_t state) {
    switch (state) {
        case IVR_WORKER_RESOURCE_OPENING:
            return "opening";
        case IVR_WORKER_RESOURCE_ACTIVE:
            return "active";
        case IVR_WORKER_RESOURCE_CLOSING:
            return "closing";
        default:
            return NULL;
    }
}

static int inventory_page_valid(
    const ivr_worker_inventory_envelope_t *result) {
    if (!result || !result->message_id[0] || !result->worker_id[0] ||
        result->status_code > 0) {
        return 0;
    }
    if (result->status_code != IVR_OK) {
        return result->page.count == 0;
    }
    if (result->page.inventory_version != IVR_WORKER_INVENTORY_VERSION ||
        result->page.revision == 0 ||
        result->page.count > IVR_WORKER_INVENTORY_MAX_PAGE_SIZE ||
        result->page.total_active < result->page.count ||
        (result->page.has_more && result->page.next_cursor == 0) ||
        (!result->page.has_more && result->page.next_cursor != 0)) {
        return 0;
    }
    for (uint32_t i = 0; i < result->page.count; ++i) {
        const ivr_worker_inventory_record_t *record =
            &result->page.records[i];
        if (!record->tenant_id[0] || !record->provider_session_id[0] ||
            !record->dialog_id[0] ||
            !record->room_id[0] || !record->call_id[0] ||
            !record->worker_id[0] || !record->worker_instance_id[0] ||
            record->worker_epoch == 0 || record->call_generation == 0 ||
            (record->input_active &&
             (!record->input_id[0] || record->input_generation == 0)) ||
            (!record->input_active &&
             (record->input_id[0] || record->input_generation != 0)) ||
            !inventory_state_name(record->state) ||
            (record->rebindable != 0 && record->rebindable != 1) ||
            strcmp(record->worker_id, result->worker_id) != 0) {
            return 0;
        }
    }
    return 1;
}

ivr_status_t ivr_control_gateway_encode_inventory_page(
    DataBind *codec, const ivr_worker_inventory_envelope_t *result,
    uint8_t *frame, size_t frame_capacity, size_t *out_size) {
    char *records_json = NULL;
    char *json = NULL;
    char number[32];
    ivr_json_builder_t records;
    ivr_json_builder_t builder;
    ivr_status_t status = IVR_ESTATE;

    if (!codec || !frame || !out_size ||
        frame_capacity < IVR_FRAME_HEADER_SIZE || !inventory_page_valid(result)) {
        return IVR_EINVAL;
    }
    *out_size = 0;
    records_json = (char *)calloc(1, IVR_INVENTORY_WIRE_JSON_CAPACITY);
    json = (char *)calloc(1, IVR_INVENTORY_WIRE_JSON_CAPACITY);
    if (!records_json || !json) {
        status = IVR_ENOSPC;
        goto cleanup;
    }

    ivr_json_builder_init(&records, records_json,
                          IVR_INVENTORY_WIRE_JSON_CAPACITY);
    ivr_json_builder_raw(&records, "[");
    for (uint32_t i = 0; i < result->page.count; ++i) {
        const ivr_worker_inventory_record_t *record =
            &result->page.records[i];
        if (i != 0) ivr_json_builder_raw(&records, ",");
        ivr_json_builder_raw(&records, "{\"workerId\":");
        ivr_json_builder_string_cstr(&records, record->worker_id);
        ivr_json_builder_raw(&records, ",\"workerInstanceId\":");
        ivr_json_builder_string_cstr(&records, record->worker_instance_id);
        ivr_json_builder_raw(&records, ",\"workerEpoch\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)record->worker_epoch);
        ivr_json_builder_raw(&records, number);
        ivr_json_builder_raw(&records, ",\"tenantId\":");
        ivr_json_builder_string_cstr(&records, record->tenant_id);
        ivr_json_builder_raw(&records, ",\"providerSessionId\":");
        ivr_json_builder_string_cstr(&records, record->provider_session_id);
        ivr_json_builder_raw(&records, ",\"dialogId\":");
        ivr_json_builder_string_cstr(&records, record->dialog_id);
        ivr_json_builder_raw(&records, ",\"roomId\":");
        ivr_json_builder_string_cstr(&records, record->room_id);
        ivr_json_builder_raw(&records, ",\"callId\":");
        ivr_json_builder_string_cstr(&records, record->call_id);
        ivr_json_builder_raw(&records, ",\"callGeneration\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)record->call_generation);
        ivr_json_builder_raw(&records, number);
        ivr_json_builder_raw(&records, ",\"operationGeneration\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)record->operation_generation);
        ivr_json_builder_raw(&records, number);
        ivr_json_builder_raw(&records, ",\"inputId\":");
        ivr_json_builder_string_cstr(&records, record->input_id);
        ivr_json_builder_raw(&records, ",\"inputGeneration\":");
        snprintf(number, sizeof(number), "%llu",
                 (unsigned long long)record->input_generation);
        ivr_json_builder_raw(&records, number);
        ivr_json_builder_raw(&records, ",\"inputActive\":");
        ivr_json_builder_raw(&records,
                             record->input_active ? "true" : "false");
        ivr_json_builder_raw(&records, ",\"state\":");
        ivr_json_builder_string_cstr(&records,
                                     inventory_state_name(record->state));
        ivr_json_builder_raw(&records, ",\"rebindable\":");
        ivr_json_builder_raw(&records,
                             record->rebindable ? "true" : "false");
        ivr_json_builder_raw(&records, "}");
    }
    ivr_json_builder_raw(&records, "]");
    if (!ivr_json_builder_ok(&records)) {
        status = IVR_ENOSPC;
        goto cleanup;
    }

    ivr_json_builder_init(&builder, json, IVR_INVENTORY_WIRE_JSON_CAPACITY);
    ivr_json_builder_raw(&builder, "{\"message_id\":");
    ivr_json_builder_string_cstr(&builder, result->message_id);
    ivr_json_builder_raw(&builder, ",\"worker_id\":");
    ivr_json_builder_string_cstr(&builder, result->worker_id);
#define INVENTORY_PAGE_U64(name, value)                                      \
    do {                                                                      \
        ivr_json_builder_raw(&builder, ",\"" name "\":");             \
        snprintf(number, sizeof(number), "%llu",                            \
                 (unsigned long long)(value));                                \
        ivr_json_builder_raw(&builder, number);                               \
    } while (0)
    INVENTORY_PAGE_U64("inventory_version", result->page.inventory_version);
    INVENTORY_PAGE_U64("revision", result->page.revision);
    INVENTORY_PAGE_U64("cursor", result->page.cursor);
    INVENTORY_PAGE_U64("next_cursor", result->page.next_cursor);
    INVENTORY_PAGE_U64("total_active", result->page.total_active);
    INVENTORY_PAGE_U64("count", result->page.count);
    ivr_json_builder_raw(&builder, ",\"has_more\":");
    ivr_json_builder_raw(&builder,
                         result->page.has_more ? "true" : "false");
    ivr_json_builder_raw(&builder, ",\"records_json\":");
    ivr_json_builder_string_cstr(&builder, records_json);
    ivr_json_builder_raw(&builder, ",\"status_code\":");
    snprintf(number, sizeof(number), "%d", result->status_code);
    ivr_json_builder_raw(&builder, number);
    ivr_json_builder_raw(&builder, ",\"error_code\":");
    ivr_json_builder_string_cstr(&builder, result->error_code);
    ivr_json_builder_raw(&builder, ",\"error_message\":");
    ivr_json_builder_string_cstr(&builder, result->error_message);
    ivr_json_builder_raw(&builder, "}");
#undef INVENTORY_PAGE_U64
    if (!ivr_json_builder_ok(&builder)) {
        status = IVR_ENOSPC;
        goto cleanup;
    }
    status = encode_typed_frame(
        codec, "WorkerMediaInventoryPageV1",
        IVR_TYPE_WORKER_MEDIA_INVENTORY_PAGE_V1, IVR_KIND_RESULT, json, frame,
        frame_capacity, out_size);

cleanup:
    free(json);
    free(records_json);
    return status;
}

ivr_status_t ivr_control_gateway_send_inventory_page(
    ivr_control_gateway_t *gateway,
    const ivr_worker_inventory_envelope_t *result) {
    uint8_t *frame;
    size_t frame_size = 0;
    ivr_status_t status;
    if (!gateway || !gateway->endpoint || !result) {
        return IVR_EINVAL;
    }
    frame = (uint8_t *)malloc(IVR_INVENTORY_WIRE_FRAME_CAPACITY);
    if (!frame) {
        return IVR_ENOSPC;
    }
    ivr_mutex_lock(&gateway->codec_lock);
    status = ivr_control_gateway_encode_inventory_page(
        gateway->codec, result, frame, IVR_INVENTORY_WIRE_FRAME_CAPACITY,
        &frame_size);
    ivr_mutex_unlock(&gateway->codec_lock);
    if (status == IVR_OK) {
        status = ivr_control_gateway_send_frame(gateway, frame, frame_size);
    }
    free(frame);
    return status;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

ivr_status_t ivr_control_gateway_create(const ivr_control_gateway_config_t *config,
                                       ivr_command_gateway_ops_t *ops,
                                       ivr_control_gateway_t **out_gateway) {
    if (!config || !config->worker_id || !config->host || config->port <= 0 ||
        !ops || !out_gateway) {
        return IVR_EINVAL;
    }
    ivr_control_gateway_t *g =
        (ivr_control_gateway_t *)calloc(1, sizeof(*g));
    if (!g) {
        return IVR_ENOSPC;
    }
    if (strlen(config->worker_id) >= sizeof(g->worker_id)) {
        free(g);
        return IVR_EINVAL;
    }
    snprintf(g->worker_id, sizeof(g->worker_id), "%s", config->worker_id);
    DataBindError err = DATA_BIND_ERROR_INIT;
    if (TurboMediaIvrV2_codec_create(&g->codec, &err) != DATA_BIND_OK) {
        free(g);
        return IVR_ENOSPC;
    }
    if (ivr_mutex_init(&g->codec_lock) != 0) {
        data_bind_free(g->codec);
        free(g);
        return IVR_ENOSPC;
    }

    ivr_control_ws_client_config_t ep;
    uint64_t timeout_ms = config->timeout_ms ? config->timeout_ms : 5000u;
    char uri[512];
    int written;
    if (timeout_ms > UINT32_MAX || config->port > UINT16_MAX) {
        ivr_mutex_destroy(&g->codec_lock);
        data_bind_free(g->codec);
        free(g);
        return IVR_EINVAL;
    }
    written = snprintf(uri, sizeof(uri), "%s://%s:%d%s",
                       config->use_tls ? "wss" : "ws", config->host,
                       config->port,
                       config->path && config->path[0]
                           ? config->path
                           : "/internal/ivr/control");
    if (written <= 0 || (size_t)written >= sizeof(uri)) {
        ivr_mutex_destroy(&g->codec_lock);
        data_bind_free(g->codec);
        free(g);
        return IVR_EINVAL;
    }
    ivr_control_ws_client_config_init(&ep);
    ep.uri = uri;
    ep.identity = g->worker_id;
    ep.maximum_queue_messages = 64u;
    ep.maximum_queue_bytes = 256u * 1024u;
    ep.maximum_message_bytes = IVR_INVENTORY_WIRE_FRAME_CAPACITY;
    ep.start_timeout_ms = (uint32_t)timeout_ms;
    ep.io_timeout_ms = 20u;
    ep.reconnect_initial_ms =
        (uint32_t)(config->reconnect_initial_ms
                       ? config->reconnect_initial_ms
                       : 1000u);
    ep.reconnect_max_ms =
        (uint32_t)(config->reconnect_max_ms
                       ? config->reconnect_max_ms
                       : 30000u);
    ep.tls = config->tls;
    ep.on_message = control_ws_on_message;
    ep.on_connection = control_ws_on_connection_state;
    ep.callback_context = g;

    g->on_reply = config->on_reply;
    g->reply_ctx = config->reply_ctx;
    g->on_connection = config->on_connection;
    g->connection_ctx = config->connection_ctx;
    if (ivr_control_ws_client_create(&ep, &g->endpoint) != IVR_OK) {
        ivr_mutex_destroy(&g->codec_lock);
        data_bind_free(g->codec);
        free(g);
        return IVR_ENOSPC;
    }

    g->ops.abi_version = 1;
    g->ops.context = g;
    g->ops.submit_copy = control_ws_submit_copy;
    *ops = g->ops;
    *out_gateway = g;
    return IVR_OK;
}

ivr_status_t ivr_control_gateway_start(ivr_control_gateway_t *gateway) {
    if (!gateway || !gateway->endpoint) {
        return IVR_EINVAL;
    }
    return ivr_control_ws_client_start(gateway->endpoint);
}

ivr_status_t ivr_control_gateway_destroy(ivr_control_gateway_t *gateway) {
    if (!gateway) {
        return IVR_OK;
    }
    if (gateway->endpoint) {
        ivr_status_t status = ivr_control_ws_client_destroy(gateway->endpoint);
        if (status != IVR_OK) {
            return status;
        }
        gateway->endpoint = NULL;
    }
    ivr_mutex_destroy(&gateway->codec_lock);
    if (gateway->codec) {
        data_bind_free(gateway->codec);
        gateway->codec = NULL;
    }
    free(gateway);
    return IVR_OK;
}
