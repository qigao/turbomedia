#ifndef TURBO_MEDIA_IVR_CONTROL_GATEWAY_H
#define TURBO_MEDIA_IVR_CONTROL_GATEWAY_H

/**
 * @file ivr_control_gateway.h
 * @brief CHTTP HTTP/1.1 WebSocket command gateway.
 *
 * Implements an adapter-local command sender over one CHTTP HTTP/1.1 WebSocket
 * connection to RoomService. Commands are encoded as TIVR frames
 * (12-byte header + DataBind BIN payload) using the generated
 * turbomedia_ivr_v2 schema; the payload is the per-command typed message.
 * Commands without a RoomService schema message (rtc.*, accept, disconnect)
 * are worker-local and are rejected here with IVR_ESTATE.
 */

#include "ivr/ivr_worker.h"
#include "data_bind.h"
#include <cnet/cnet.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ivr_control_gateway_s ivr_control_gateway_t;

/* Adapter-only envelope for RoomService control commands. This is not an IVR
   worker or workflow API; Iris-facing media commands use their own typed wire
   messages. */
typedef struct {
    ivr_bytes_view_t message_id;
    ivr_bytes_view_t command_type;
    ivr_call_ref_t call;
    ivr_bytes_view_t args_json;
} ivr_command_view_t;

typedef struct {
    uint32_t abi_version;
    void *context;
    ivr_status_t (*submit_copy)(void *context,
                                const ivr_command_view_t *command);
} ivr_command_gateway_ops_t;

typedef struct {
    const char *worker_id; /* WebSocket identity; also stamped on commands */
    const char *host;      /* RoomService host */
    int port;
    int use_tls;
    const char *path;      /* WebSocket route; NULL selects the IVR default. */
    uint64_t timeout_ms;   /* 0 = 5000 */
    uint64_t reconnect_initial_ms; /* 0 = 1000 */
    uint64_t reconnect_max_ms;     /* 0 = 30000 */
    /* Borrowed TLS material; CHTTP consumes it during create. */
    const cnet_tls_client_config *tls;
    /* Optional reply ingress (command results from RoomService).
       The frame bytes are borrowed for the call only; copy to retain. */
    void (*on_reply)(void *ctx, const uint8_t *frame, size_t len);
    void *reply_ctx;
    /* Transport callback; invoked from the CHTTP H1 WebSocket execution context. The
       receiver must only copy/publish state and must not re-enter CHTTP H1 WebSocket. */
    void (*on_connection)(void *ctx, int connected);
    void *connection_ctx;
} ivr_control_gateway_config_t;

ivr_status_t ivr_control_gateway_create(const ivr_control_gateway_config_t *config,
                                       ivr_command_gateway_ops_t *ops,
                                       ivr_control_gateway_t **out_gateway);

/* Start the client connection and receive loop. Required before send. */
ivr_status_t ivr_control_gateway_start(ivr_control_gateway_t *gateway);

ivr_status_t ivr_control_gateway_destroy(ivr_control_gateway_t *gateway);

/* Encode one command as a TIVR frame (header + BIN payload). Pure function:
   no network is touched, so it is unit-testable without a CHTTP H1 WebSocket peer.
   Returns IVR_ESTATE for commands without a RoomService schema message. */
ivr_status_t ivr_control_gateway_encode_command(DataBind *codec,
                                               const ivr_command_view_t *command,
                                               const char *worker_id,
                                               uint8_t *frame, size_t frame_cap,
                                               size_t *out_len);

/* Encode one worker.sync registration frame (WorkerSyncCommandV1; only
   message_id + worker_id, no per-call fields). Pure function. */
ivr_status_t ivr_control_gateway_encode_worker_sync(DataBind *codec,
                                                   const char *message_id,
                                                   const char *worker_id,
                                                   uint8_t *frame,
                                                   size_t frame_cap,
                                                   size_t *out_len);

/* Send worker.sync on the WebSocket channel (worker-level registration; the
   WorkerSyncResultV1 reply arrives through the configured on_reply). */
ivr_status_t ivr_control_gateway_send_worker_sync(ivr_control_gateway_t *gateway,
                                                 const char *message_id);

typedef struct {
    const char *instance_id;
    uint64_t connection_generation;
    uint32_t max_sessions;
    uint32_t active_sessions;
    uint32_t reserved_sessions;
    uint32_t pending_recovery_results;
    uint64_t lease_duration_ms;
    int draining;
    uint64_t health_generation;
    int health_ready;
    const char *capabilities;
} ivr_worker_status_view_t;

/* Encode/send production worker registration and lease renewal commands.
   WorkerSyncCommandV1 remains available for wire compatibility only. */
ivr_status_t ivr_control_gateway_encode_worker_sync_v2(
    DataBind *codec, const char *message_id, const char *worker_id,
    const ivr_worker_status_view_t *status, uint8_t *frame, size_t frame_cap,
    size_t *out_len);
ivr_status_t ivr_control_gateway_encode_worker_heartbeat(
    DataBind *codec, const char *message_id, const char *worker_id,
    const ivr_worker_status_view_t *status, uint8_t *frame, size_t frame_cap,
    size_t *out_len);
ivr_status_t ivr_control_gateway_send_worker_sync_v2(
    ivr_control_gateway_t *gateway, const char *message_id,
    const ivr_worker_status_view_t *status);
ivr_status_t ivr_control_gateway_send_worker_heartbeat(
    ivr_control_gateway_t *gateway, const char *message_id,
    const ivr_worker_status_view_t *status);

/* Send one raw TIVR frame on the WebSocket channel. Used for pre-encoded frames
   (e.g. negative identity tests) and future command types. */
ivr_status_t ivr_control_gateway_send_frame(ivr_control_gateway_t *gateway,
                                           const uint8_t *frame, size_t len);

/* One call dispatch pushed by RoomService to this worker. */
typedef struct {
    uint32_t wire_version;
    char message_id[128];
    char assignment_id[128];
    char attempt_id[128];
    char worker_id[128];
    char worker_instance_id[128];
    uint64_t worker_connection_generation;
    char room_id[128];
    char call_id[128];
    uint64_t call_generation;
    uint64_t expected_room_version;
    char content_package[64];
    char content_version[64];
    uint64_t deadline_timeout_ms;
} ivr_call_dispatch_t;

/* Worker-owned outcome of one pushed dispatch. The frame is sent back on the
   worker WebSocket only after content, media and the session slot have been
   created (or rejected with a bounded error). */
typedef struct {
    char message_id[128];
    char worker_id[128];
    char room_id[128];
    char call_id[128];
    uint64_t call_generation;
    int status_code;
    char error_code[64];
    char error_message[128];
} ivr_call_dispatch_result_t;

typedef struct {
    char message_id[128];
    char worker_id[128];
    char room_id[128];
    char call_id[128];
    uint64_t call_generation;
    char reason[64];
} ivr_call_release_t;

/* One decoded IvrCommandResultV1 reply. All strings are owned by this
   envelope, so callers may retain it after the borrowed CHTTP H1 WebSocket callback
   returns. */
typedef struct {
    char message_id[128];
    char worker_id[128];
    char room_id[128];
    char call_id[128];
    uint64_t call_generation;
    int status_code;
    uint64_t room_version;
    uint64_t sequence;
    char error_code[64];
    char error_message[128];
} ivr_command_result_envelope_t;

typedef enum {
    IVR_MEDIA_COMMAND_SESSION_OPEN = 1,
    IVR_MEDIA_COMMAND_PLAY,
    IVR_MEDIA_COMMAND_INPUT_START,
    IVR_MEDIA_COMMAND_INPUT_STOP,
    IVR_MEDIA_COMMAND_CANCEL,
    IVR_MEDIA_COMMAND_SESSION_CLOSE
} ivr_media_command_kind_t;

typedef struct {
    ivr_media_command_kind_t kind;
    char message_id[128];
    char tenant_id[IVR_MEDIA_ID_CAPACITY];
    char provider_session_id[IVR_MEDIA_ID_CAPACITY];
    char dialog_id[IVR_MEDIA_ID_CAPACITY];
    char worker_id[128];
    char room_id[IVR_MEDIA_ID_CAPACITY];
    char call_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t call_generation;
    uint64_t operation_generation;
    uint64_t deadline_timeout_ms;
    /* Present together only for MediaPromptOpenCommandV1. */
    char publisher_id[IVR_MEDIA_ID_CAPACITY];
    char publish_token[IVR_MEDIA_PUBLISH_TOKEN_CAPACITY];
    char text[4096];
    char input_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t input_generation;
    char reason[128];
} ivr_media_command_t;

#define IVR_WORKER_CAP_PROMPT_PUBLISH "prompt-publish"
#define IVR_WORKER_CAP_PROMPT_TEXT "prompt-text-en"

int ivr_media_prompt_open_valid(const ivr_media_command_t *command);

/* One owning outcome, shared by the result and receipt wire messages. */
typedef struct {
    char message_id[128];
    char tenant_id[IVR_MEDIA_ID_CAPACITY];
    char provider_session_id[IVR_MEDIA_ID_CAPACITY];
    char dialog_id[IVR_MEDIA_ID_CAPACITY];
    char worker_id[128];
    char room_id[IVR_MEDIA_ID_CAPACITY];
    char call_id[IVR_MEDIA_ID_CAPACITY];
    uint64_t call_generation;
    uint64_t operation_generation;
    int status_code;
    char error_code[64];
    char error_message[128];
    /* Present only in recovered observations/receipts. The outbox also
       remembers the original command kind; normal result frames do not
       serialize these provenance fields. */
    char worker_instance_id[128];
    uint64_t origin_epoch;
    uint64_t delivery_epoch;
    ivr_media_command_kind_t operation_kind;
} ivr_media_command_result_t;

typedef enum {
    IVR_MEDIA_RESULT_OUTCOME = 1,
    IVR_MEDIA_RESULT_RECEIPT = 2,
    IVR_MEDIA_RESULT_RECOVERED = 3,
    IVR_MEDIA_RESULT_RECOVERED_RECEIPT = 4
} ivr_media_result_kind_t;

void ivr_media_result_init(ivr_media_command_result_t *result,
                           const ivr_media_command_t *command);
int ivr_media_result_same_operation(const ivr_media_command_result_t *left,
                                    const ivr_media_command_result_t *right);
int ivr_media_result_equal(const ivr_media_command_result_t *left,
                           const ivr_media_command_result_t *right);
/* Stable recovered identity/outcome excludes the transport delivery epoch. */
int ivr_media_recovery_equal(const ivr_media_command_result_t *left,
                             const ivr_media_command_result_t *right);
ivr_status_t ivr_media_result_encode(
    DataBind *codec, ivr_media_result_kind_t kind,
    const ivr_media_command_result_t *result,
    uint8_t *frame, size_t capacity, size_t *out_size);
ivr_status_t ivr_media_result_decode(
    DataBind *codec, ivr_media_result_kind_t kind,
    const uint8_t *frame, size_t size, ivr_media_command_result_t *out);

/* Owner-thread, bounded ordered delivery. Reserve before executing an effect;
   fill the reserved outcome before sending. Only an exact receipt for the
   current head and epoch releases it. No media command is replayed. */
#define IVR_MEDIA_RESULT_OUTBOX_CAPACITY 64u
typedef struct {
    ivr_media_command_result_t entries[IVR_MEDIA_RESULT_OUTBOX_CAPACITY];
    size_t head;
    size_t count;
    uint64_t epoch;
} ivr_media_result_outbox_t;

ivr_status_t ivr_media_result_outbox_reserve(
    ivr_media_result_outbox_t *outbox, uint64_t epoch,
    const ivr_media_command_t *command, ivr_media_command_result_t **out_result);
const ivr_media_command_result_t *ivr_media_result_outbox_head(
    const ivr_media_result_outbox_t *outbox, uint64_t epoch);
ivr_status_t ivr_media_result_outbox_accept(
    ivr_media_result_outbox_t *outbox, uint64_t epoch,
    const ivr_media_command_result_t *receipt);
/* Keep the original outbox epoch. Recovery exports a copy and accepts only
   a receipt with that origin, this instance and the current delivery epoch. */
ivr_status_t ivr_media_result_outbox_recovery_head(
    const ivr_media_result_outbox_t *outbox, uint64_t delivery_epoch,
    const char *worker_instance_id, ivr_media_command_result_t *out);
ivr_status_t ivr_media_result_outbox_accept_recovery(
    ivr_media_result_outbox_t *outbox, uint64_t delivery_epoch,
    const char *worker_instance_id, const ivr_media_command_result_t *receipt);

typedef struct {
    char message_id[128];
    char worker_id[128];
    ivr_worker_inventory_query_t query;
} ivr_worker_inventory_request_t;

typedef struct {
    char message_id[128];
    char worker_id[128];
    ivr_worker_inventory_page_t page;
    int status_code;
    char error_code[64];
    char error_message[128];
} ivr_worker_inventory_envelope_t;

ivr_status_t ivr_control_gateway_decode_media_command(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_media_command_t *out);
ivr_status_t ivr_control_gateway_send_media_result(
    ivr_control_gateway_t *gateway, ivr_media_result_kind_t kind,
    const ivr_media_command_result_t *result);
ivr_status_t ivr_control_gateway_send_media_event(
    ivr_control_gateway_t *gateway, const char *worker_id,
    const ivr_event_view_t *event, uint64_t occurred_at_ms);

/* Worker-side inventory control plane. Decode validates exact wire version,
   bounded limit and target worker identity fields. The page encoder owns no
   borrowed output: it serializes the caller-owned page before returning. */
ivr_status_t ivr_control_gateway_decode_inventory_query(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_worker_inventory_request_t *out);
ivr_status_t ivr_control_gateway_encode_inventory_page(
    DataBind *codec, const ivr_worker_inventory_envelope_t *result,
    uint8_t *frame, size_t frame_capacity, size_t *out_size);
ivr_status_t ivr_control_gateway_send_inventory_page(
    ivr_control_gateway_t *gateway,
    const ivr_worker_inventory_envelope_t *result);

/* Pure decode of one CallDispatchCommandV1 frame (kind=command). Returns
   IVR_OK and fills *out; IVR_ESTATE for non-dispatch/malformed frames. */
ivr_status_t ivr_control_gateway_decode_dispatch(DataBind *codec,
                                                const uint8_t *frame,
                                                size_t len,
                                                ivr_call_dispatch_t *out);

/* 1 when a dispatch received at eceived_at_ms is still inside its
   deadline_timeout_ms relative TTL at 
ow_ms. A zero deadline is invalid
   for V2 dispatches (decode rejects it); overflow-safe. Both timestamps use
   the same monotonic clock. */
int ivr_control_gateway_dispatch_deadline_ok(
    const ivr_call_dispatch_t *dispatch, uint64_t received_at_ms,
    uint64_t now_ms);

/* Pure BIN/TIVR encode of CallDispatchResultV1. */
ivr_status_t ivr_control_gateway_encode_dispatch_result(
    DataBind *codec, const ivr_call_dispatch_t *dispatch, int status_code,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len);

/* V2 dispatch/result preserve V1 IDs and add assignment/attempt fencing. */
ivr_status_t ivr_control_gateway_encode_dispatch_result_v2(
    DataBind *codec, const ivr_call_dispatch_t *dispatch, int status_code,
    uint32_t active_sessions, uint32_t max_sessions,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len);

/* Send a dispatch result from the worker WebSocket to RoomService. */
ivr_status_t ivr_control_gateway_send_dispatch_result(
    ivr_control_gateway_t *gateway, const ivr_call_dispatch_t *dispatch,
    int status_code, const char *error_code, const char *error_message);
ivr_status_t ivr_control_gateway_send_dispatch_result_v2(
    ivr_control_gateway_t *gateway, const ivr_call_dispatch_t *dispatch,
    int status_code, uint32_t active_sessions, uint32_t max_sessions,
    const char *error_code, const char *error_message);

ivr_status_t ivr_control_gateway_decode_release(DataBind *codec,
                                               const uint8_t *frame,
                                               size_t len,
                                               ivr_call_release_t *out);
ivr_status_t ivr_control_gateway_encode_release_result(
    DataBind *codec, const ivr_call_release_t *release, int status_code,
    const char *error_code, const char *error_message, uint8_t *frame,
    size_t frame_cap, size_t *out_len);
ivr_status_t ivr_control_gateway_send_release_result(
    ivr_control_gateway_t *gateway, const ivr_call_release_t *release,
    int status_code, const char *error_code, const char *error_message);

/* Pure decode of one IvrCommandResultV1 frame (kind=result). */
ivr_status_t ivr_control_gateway_decode_result(
    DataBind *codec, const uint8_t *frame, size_t len,
    ivr_command_result_envelope_t *out);

#ifdef __cplusplus
}
#endif

#endif /* TURBO_MEDIA_IVR_CONTROL_GATEWAY_H */
