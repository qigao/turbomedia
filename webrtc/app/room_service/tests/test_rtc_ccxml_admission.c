#include <ccxml/ccxml.h>
#include <voicexml/dialog_manager.h>
#include <voicexml/document_store.h>
#include "tinytest.h"
#include "turbo_room_service.h"

#include <string.h>

typedef enum {
    NO_COMMAND,
    ACCEPT_CALL,
    REJECT_CALL,
    DISCONNECT_CALL
} call_command_t;

typedef struct {
    call_command_t prepared;
    call_command_t committed;
    bool closed;
} call_control_t;

static const char room_id[] = "tenant/ivr";
static const char connection_id[] = "caller";
static const char accept_script[] =
    "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
    "<eventprocessor>"
    "<transition event='connection.alerting'><accept/></transition>"
    "<transition event='connection.connected'><disconnect/></transition>"
    "</eventprocessor>"
    "</ccxml>";
static const char reject_script[] =
    "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
    "<eventprocessor>"
    "<transition event='connection.alerting'><reject/></transition>"
    "</eventprocessor>"
    "</ccxml>";
static const char failed_transition_script[] =
    "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
    "<eventprocessor>"
    "<transition event='connection.alerting'><accept/><reject/></transition>"
    "</eventprocessor>"
    "</ccxml>";
static const char dialog_script[] =
    "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
    "<eventprocessor>"
    "<transition event='connection.alerting'><accept/></transition>"
    "<transition event='connection.connected'>"
    "<dialogstart dialogid='dialog' src=\"'ivr.vxml'\" "
    "connectionid='event$.connectionid'/>"
    "</transition>"
    "<transition event='dialog.exit'><disconnect/></transition>"
    "</eventprocessor>"
    "</ccxml>";

static void commit_call_command(void *user) {
    call_control_t *control = user;
    control->committed = control->prepared;
    control->prepared = NO_COMMAND;
}

static void discard_call_command(void *user) {
    call_control_t *control = user;
    control->prepared = NO_COMMAND;
}

static scxml_adapter_status prepare_call_command(
    void *user, const char *id, size_t id_size, call_command_t command,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    call_control_t *control = user;
    if (id_size != sizeof(connection_id) - 1 ||
        memcmp(id, connection_id, id_size) != 0) {
        *error = "connection is not owned by this call";
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    if (control->closed || control->prepared != NO_COMMAND ||
        control->committed != NO_COMMAND) {
        *error = "call control is unavailable";
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    control->prepared = command;
    *ticket = (cflow_statechart_effect_ticket){
        .commit = commit_call_command,
        .discard = discard_call_command,
        .user = control
    };
    return SCXML_ADAPTER_ACCEPTED;
}

static scxml_adapter_status prepare_accept(
    void *user, const ccxml_accept_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    return prepare_call_command(user, request->connection_id,
                                request->connection_id_size, ACCEPT_CALL,
                                ticket, error);
}

static scxml_adapter_status prepare_reject(
    void *user, const ccxml_reject_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    return prepare_call_command(user, request->connection_id,
                                request->connection_id_size, REJECT_CALL,
                                ticket, error);
}

static scxml_adapter_status prepare_disconnect(
    void *user, const ccxml_disconnect_request *request,
    cflow_statechart_effect_ticket *ticket, const char **error) {
    return prepare_call_command(user, request->connection_id,
                                request->connection_id_size, DISCONNECT_CALL,
                                ticket, error);
}

static void close_control(void *user) {
    call_control_t *control = user;
    control->closed = true;
}

static bool control_is_quiescent(void *user) {
    const call_control_t *control = user;
    return control->prepared == NO_COMMAND;
}

static const ccxml_telephony_adapter_v1 telephony = {
    .abi_version = CCXML_TELEPHONY_ADAPTER_ABI_V1,
    .struct_size = sizeof(telephony),
    .prepare_accept = prepare_accept,
    .close = close_control,
    .is_quiescent = control_is_quiescent,
    .prepare_disconnect = prepare_disconnect,
    .prepare_reject = prepare_reject
};

static void start_session(ccxml_session *session, ccxml_program *program,
                          call_control_t *control, const char *script) {
    ccxml_diagnostic diagnostic = {0};
    check_equal(ccxml_compile(program, script, strlen(script), NULL,
                              &diagnostic), CCXML_OK);
    const ccxml_session_config config = {
        .program = program,
        .telephony = &telephony,
        .telephony_user = control
    };
    check_equal(ccxml_session_init(session, &config), CCXML_OK);
}

static ccxml_status dispatch(ccxml_session *session, const char *name) {
    const ccxml_event event = {
        .name = name,
        .name_size = strlen(name),
        .connection_id = connection_id,
        .connection_id_size = sizeof(connection_id) - 1
    };
    return ccxml_session_dispatch(session, &event);
}

typedef struct {
    char dialog_id[64];
    size_t dialog_id_size;
    bool id_committed;
    bool started;
    bool exited;
} dialog_trace_t;

static scxml_adapter_status validate_dialog_location(
    void *user, const char *location, size_t size, const char **error) {
    (void)user;
    if (size == sizeof("dialog") - 1 && memcmp(location, "dialog", size) == 0) {
        return SCXML_ADAPTER_ACCEPTED;
    }
    *error = "unexpected dialog ID location";
    return SCXML_ADAPTER_ERROR_EXECUTION;
}

static void commit_dialog_id(void *user) {
    ((dialog_trace_t *)user)->id_committed = true;
}

static void discard_dialog_id(void *user) {
    ((dialog_trace_t *)user)->dialog_id_size = 0;
}

static scxml_adapter_status prepare_dialog_id(
    void *user, const char *location, size_t location_size,
    const char *value, size_t value_size, cflow_statechart_effect_ticket *ticket,
    const char **error) {
    dialog_trace_t *trace = user;
    if (validate_dialog_location(user, location, location_size, error) !=
        SCXML_ADAPTER_ACCEPTED) {
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    if (value_size == 0 || value_size > sizeof(trace->dialog_id) ||
        trace->dialog_id_size != 0) {
        *error = "unexpected dialog ID assignment";
        return SCXML_ADAPTER_ERROR_EXECUTION;
    }
    memcpy(trace->dialog_id, value, value_size);
    trace->dialog_id_size = value_size;
    *ticket = (cflow_statechart_effect_ticket){
        .commit = commit_dialog_id,
        .discard = discard_dialog_id,
        .user = trace
    };
    return SCXML_ADAPTER_ACCEPTED;
}

static const ccxml_datamodel_adapter_v1 dialog_datamodel = {
    .abi_version = CCXML_DATAMODEL_ADAPTER_ABI_V1,
    .struct_size = sizeof(dialog_datamodel),
    .validate_string_location = validate_dialog_location,
    .prepare_assign_string = prepare_dialog_id
};

static vxml_dialog_event_sink_status record_dialog_event(
    void *user, const vxml_dialog_event_v1 *event) {
    dialog_trace_t *trace = user;
    if (!trace->id_committed || event->voice_status != VXML_OK ||
        event->dialog_id_size != trace->dialog_id_size ||
        memcmp(event->dialog_id, trace->dialog_id, trace->dialog_id_size) != 0 ||
        event->connection_id_size != sizeof(connection_id) - 1 ||
        memcmp(event->connection_id, connection_id, event->connection_id_size) != 0) {
        return VXML_DIALOG_EVENT_INVALID_ARGUMENT;
    }
    if (!trace->started && event->name_size == sizeof("dialog.started") - 1 &&
        memcmp(event->name, "dialog.started", event->name_size) == 0) {
        trace->started = true;
        return VXML_DIALOG_EVENT_ACCEPTED;
    }
    if (trace->started && !trace->exited &&
        event->name_size == sizeof("dialog.exit") - 1 &&
        memcmp(event->name, "dialog.exit", event->name_size) == 0) {
        trace->exited = true;
        return VXML_DIALOG_EVENT_ACCEPTED;
    }
    return VXML_DIALOG_EVENT_INVALID_ARGUMENT;
}

static const vxml_dialog_event_sink_v1 dialog_events = {
    .abi_version = VXML_DIALOG_EVENT_SINK_ABI_V1,
    .struct_size = sizeof(dialog_events),
    .try_publish = record_dialog_event
};

static vxml_dialog_manager_status open_dialog_document(
    void *user, const char *source, size_t source_size, const char *media_type,
    size_t media_type_size, size_t max_bytes,
    const vxml_document_fetch_policy_v1 *policy, vxml_dialog_document *document) {
    static const char uri[] = "https://rtc.example/ivr.vxml";
    static const char content[] =
        "<vxml xmlns='http://www.w3.org/2001/vxml' version='2.1'>"
        "<form id='main'><block><exit/></block></form></vxml>";
    (void)user;
    (void)media_type;
    (void)media_type_size;
    (void)policy;
    if (source_size != sizeof(uri) - 1 ||
        memcmp(source, uri, source_size) != 0 || sizeof(content) - 1 > max_bytes) {
        return VXML_DIALOG_MANAGER_DOCUMENT_ERROR;
    }
    *document = (vxml_dialog_document){.data = content, .size = sizeof(content) - 1};
    return VXML_DIALOG_MANAGER_OK;
}

static void close_dialog_document(void *user, vxml_dialog_document *document) {
    (void)user;
    *document = (vxml_dialog_document){0};
}

static const vxml_dialog_document_adapter_v1 dialog_documents = {
    .abi_version = VXML_DIALOG_DOCUMENT_ADAPTER_ABI_V1,
    .struct_size = sizeof(dialog_documents),
    .open = open_dialog_document,
    .close = close_dialog_document
};

static const turbo_room_participant_config_t participant = {
    .participant_id = connection_id,
    .call_generation = 1,
    .role = TURBO_PARTICIPANT_ROLE_GUEST
};

spec("RTC CCXML admission") {
    static turbo_room_service_t *rooms;
    static ccxml_session session;
    static ccxml_program program;
    static call_control_t control;
    static vxml_dialog_manager manager;
    static vxml_document_store store;
    static dialog_trace_t trace;

    before_each() {
        control = (call_control_t){0};
        rooms = turbo_room_service_create();
        check_not_null(rooms);
        const turbo_room_config_t config = {
            .room_id = room_id,
            .room_generation = 1,
            .room_type = TURBO_ROOM_TYPE_CALL,
            .created_by = "rtc-test"
        };
        check_equal(turbo_room_service_create_room(rooms, &config), 0);
    }

    after_each() {
        if (session.impl) {
            ccxml_session_close(&session);
            check_equal(ccxml_session_destroy(&session), CCXML_OK);
        }
        if (manager.impl) {
            vxml_dialog_manager_close(&manager);
            check_equal(vxml_dialog_manager_destroy(&manager), VXML_DIALOG_MANAGER_OK);
        }
        if (store.impl) {
            check_equal(vxml_document_store_destroy(&store), VXML_DOCUMENT_STORE_OK);
        }
        ccxml_program_destroy(&program);
        turbo_room_service_destroy(rooms);
    }

    it("separates script acceptance from confirmation and removes the disconnected member") {
        start_session(&session, &program, &control, accept_script);
        check_equal(dispatch(&session, "connection.alerting"), CCXML_OK);
        check_equal(control.committed, ACCEPT_CALL);

        turbo_room_participant_summary_t summary;
        check_not_equal(turbo_room_service_get_participant_summary(
                            rooms, room_id, connection_id, &summary), 0);

        control.committed = NO_COMMAND;
        check_equal(turbo_room_service_add_participant(
                        rooms, room_id, &participant), 0);
        check_equal(dispatch(&session, "connection.connected"), CCXML_OK);
        check_equal(control.committed, DISCONNECT_CALL);
        check_equal(turbo_room_service_get_participant_summary(
                        rooms, room_id, connection_id, &summary), 0);

        control.committed = NO_COMMAND;
        check_equal(turbo_room_service_remove_participant(
                        rooms, room_id, connection_id), 0);
        check_not_equal(turbo_room_service_get_participant_summary(
                            rooms, room_id, connection_id, &summary), 0);
    }

    it("rejects a caller before RoomService admits a member") {
        start_session(&session, &program, &control, reject_script);
        check_equal(dispatch(&session, "connection.alerting"), CCXML_OK);
        check_equal(control.committed, REJECT_CALL);
        turbo_room_participant_summary_t summary;
        check_not_equal(turbo_room_service_get_participant_summary(
                            rooms, room_id, connection_id, &summary), 0);
    }

    it("discards a prepared accept when the transition cannot reserve a second command") {
        start_session(&session, &program, &control, failed_transition_script);
        check_equal(dispatch(&session, "connection.alerting"),
                    CCXML_ADAPTER_ERROR);
        check_equal(control.prepared, NO_COMMAND);
        check_equal(control.committed, NO_COMMAND);
        turbo_room_participant_summary_t summary;
        check_not_equal(turbo_room_service_get_participant_summary(
                            rooms, room_id, connection_id, &summary), 0);
    }

    it("returns a VoiceXML exit to the CCXML session that admitted the caller") {
        trace = (dialog_trace_t){0};
        static const char application_uri[] = "https://rtc.example/root.vxml";
        const vxml_document_store_config_v1 store_config = {
            .abi_version = VXML_DOCUMENT_STORE_CONFIG_ABI_V1,
            .struct_size = sizeof(store_config),
            .application_uri = application_uri,
            .application_uri_size = sizeof(application_uri) - 1,
            .capacity = 1,
            .max_uri_bytes = 128,
            .max_document_bytes = 512,
            .max_cache_bytes = 2048,
            .voice_limits = vxml_default_limits(),
            .documents = &dialog_documents
        };
        check_equal(vxml_document_store_init(&store, &store_config),
                    VXML_DOCUMENT_STORE_OK);
        vxml_dialog_manager_config_v4 manager_config = vxml_dialog_manager_default_config_v4();
        manager_config.capacity = 1;
        manager_config.upstream = &telephony;
        manager_config.upstream_user = &control;
        manager_config.document_store = &store;
        manager_config.events = &dialog_events;
        manager_config.event_user = &trace;
        check_equal(vxml_dialog_manager_init_v4(&manager, &manager_config),
                    VXML_DIALOG_MANAGER_OK);

        check_equal(ccxml_compile(&program, dialog_script, sizeof(dialog_script) - 1,
                                  NULL, NULL), CCXML_OK);
        const ccxml_session_config config = {
            .program = &program,
            .telephony = vxml_dialog_manager_ccxml_adapter(),
            .telephony_user = vxml_dialog_manager_ccxml_user(&manager),
            .datamodel = &dialog_datamodel,
            .datamodel_user = &trace
        };
        check_equal(ccxml_session_init(&session, &config), CCXML_OK);
        check_equal(dispatch(&session, "connection.alerting"), CCXML_OK);
        check_equal(control.committed, ACCEPT_CALL);
        control.committed = NO_COMMAND;
        check_equal(turbo_room_service_add_participant(rooms, room_id, &participant), 0);
        check_equal(dispatch(&session, "connection.connected"), CCXML_OK);
        check_true(trace.id_committed);
        check_false(trace.started);

        size_t processed = 0;
        check_equal(vxml_dialog_manager_run_ready(&manager, 2, &processed),
                    VXML_DIALOG_MANAGER_OK);
        check_true(trace.started);
        check_true(trace.exited);
        check_equal(control.committed, NO_COMMAND);

        const ccxml_event exit_event = {
            .name = "dialog.exit",
            .name_size = sizeof("dialog.exit") - 1,
            .connection_id = connection_id,
            .connection_id_size = sizeof(connection_id) - 1,
            .dialog_id = trace.dialog_id,
            .dialog_id_size = trace.dialog_id_size
        };
        check_equal(ccxml_session_dispatch(&session, &exit_event), CCXML_OK);
        check_equal(control.committed, DISCONNECT_CALL);
        control.committed = NO_COMMAND;
        check_equal(turbo_room_service_remove_participant(rooms, room_id, connection_id), 0);
    }
}
