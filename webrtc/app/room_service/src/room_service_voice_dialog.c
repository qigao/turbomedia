#include "room_service_voice_dialog.h"
#include "room_service_prompt.h"
#include "ivr_prompt_text.h"

#include <cmeta/core_data.h>
#include <cmeta/data_reflect.h>
#include <core/tlog.h>
#include <file/fs.h>
#include <stdlib.h>
#include <string.h>
#include <voicexml/cmeta.h>
#include <voicexml/dialog_manager.h>
#include <voicexml/document_store.h>

enum {
    VOICE_DOCUMENT_BYTES = 64 * 1024,
    VOICE_URI_BYTES = 256,
    VOICE_MENU_CHOICES = 16,
    VOICE_PHRASE_BYTES = 48,
    VOICE_EVENT_TEXT_BYTES = 64
};

static const char voice_document_uri[] = "https://room-service.invalid/dialog.vxml";

typedef struct {
    tstr dialog;
} voice_datamodel_t;

cmeta_reflect_value(voice_datamodel_t, "turbomedia.room.VoiceDatamodel",
    cmeta_data_field(tstr, dialog, CMETA_TSTR_DATA_REF, CMETA_TSTR_TYPE_REF));

Struct(voice_menu_model_t, (int, result));

/* The VoiceXML native profile requires type-level lifecycle on its root. */
static const cmeta_type_traits voice_menu_traits = {
    .flags = CMETA_TRAIT_TRIVIAL_COPY | CMETA_TRAIT_TRIVIAL_DESTROY
};
static const cmeta_type_identity voice_menu_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.room.VoiceMenu");
static const cmeta_type_desc voice_menu_type = {
    .name = "voice_menu_model_t", .size = sizeof(voice_menu_model_t), .align = _Alignof(voice_menu_model_t),
    .kind = CMETA_T_OBJECT, .traits = &voice_menu_traits, .identity = &voice_menu_identity
};
static const cmeta_data_field_desc voice_menu_fields[] = {
    {"turbomedia.room.VoiceMenu.result", "result", offsetof(voice_menu_model_t, result), &cmeta_data_int}
};
static const cmeta_data_reflection_shape voice_menu_shape = {
    .structure = {.layout = StructMeta(voice_menu_model_t), .fields = voice_menu_fields, .field_count = 1u},
    .struct_size = sizeof(voice_menu_shape), .mode = CMETA_DATA_REFLECTION_VALUE
};
static const cmeta_data_desc voice_menu_data = {
    .struct_size = sizeof(voice_menu_data), .abi_version = CMETA_DATA_DESC_REFLECTION_ABI_VERSION,
    .stable_id = "turbomedia.room.VoiceMenu", .display_name = "VoiceXML menu",
    .kind = CMETA_DATA_STRUCT, .storage_type = &voice_menu_type, .shape = &voice_menu_shape
};

struct room_voice_store {
    vxml_document_store store;
    fs_buf_t source;
    bool worker_prompts;
};

struct room_voice_dialog {
    const char *connection_id;
    vxml_dialog_manager manager;
    ccxml_cmeta_datamodel ccxml_datamodel;
    voice_datamodel_t state;
    vxml_session *session;
    uint32_t last_input_generation;
    uint32_t input_generation;
    uint64_t collect_generation;
    size_t choice_count;
    char choices[VOICE_MENU_CHOICES];
    char speech[VOICE_MENU_CHOICES][VOICE_PHRASE_BYTES + 1];
    bool worker_prompts;
    bool prompt_committed;
    uint64_t prompt_generation;
    char prompt_resource[sizeof(IVR_TEXT_PREFIX) + IVR_TEXT_MAX_BYTES];
    ccxml_event event;
    char event_name[VOICE_EVENT_TEXT_BYTES];
    char event_dialog_id[VOICE_EVENT_TEXT_BYTES];
    char event_reason[VOICE_EVENT_TEXT_BYTES];
    vxml_cmeta_exit_entry event_result;
    bool session_progressed;
};

static vxml_status compile_voice_document(void *user, const void *source, size_t size,
                                           vxml_program *program, vxml_diagnostic *diagnostic) {
    const room_voice_store_t *store = user;
    const vxml_cmeta_compile_options_v1 options = {
        .abi_version = VXML_CMETA_COMPILE_OPTIONS_ABI_V1,
        .struct_size = sizeof(options),
        .root = &voice_menu_data,
        .max_expression_bytes = 1024u, .max_expression_instructions = 256u,
        .max_expression_operands = 32u, .max_expression_depth = 16u,
        .max_path_depth = 8u, .max_literal_bytes = 1024u, .max_string_bytes = 1024u,
        .max_scope_slots = 32u, .max_scope_storage_bytes = 4096u,
        .max_conditional_depth = 8u, .max_event_handlers = 16u, .max_event_name_bytes = 64u,
        .max_menus = 8u, .max_menu_choices = VOICE_MENU_CHOICES,
        .max_menu_choice_bytes = VOICE_PHRASE_BYTES, .max_menu_target_bytes = VOICE_URI_BYTES,
        .max_prompts = store->worker_prompts ? 32u : 0u,
        .max_prompt_bytes = IVR_TEXT_MAX_BYTES,
        .max_prompt_segments = 1u
    };
    const vxml_status status = vxml_compile_cmeta(source, size, NULL, &options, program, diagnostic);
    if (status != VXML_OK && diagnostic) {
        TLOG_ERRORF("VoiceXML compile failed at line {}, column {} (status {}). {}",
                    diagnostic->location.line, diagnostic->location.column,
                    (int)status, diagnostic->message);
    }
    return status;
}

static vxml_dialog_manager_status open_voice_document(
    void *user, const char *uri, size_t uri_size, const char *media_type, size_t media_type_size,
    size_t max_bytes, const vxml_document_fetch_policy_v1 *policy, vxml_dialog_document *out) {
    const room_voice_store_t *store = user;
    (void)media_type;
    (void)media_type_size;
    (void)policy;
    if (uri_size != sizeof(voice_document_uri) - 1u ||
        memcmp(uri, voice_document_uri, uri_size) != 0 || store->source.len > max_bytes) {
        return VXML_DIALOG_MANAGER_DOCUMENT_ERROR;
    }
    *out = (vxml_dialog_document){.data = store->source.base, .size = store->source.len};
    return VXML_DIALOG_MANAGER_OK;
}

static void close_voice_document(void *user, vxml_dialog_document *document) {
    (void)user;
    *document = (vxml_dialog_document){0};
}

room_voice_store_t *room_voice_store_create(const char *path, size_t call_capacity,
                                           bool worker_prompts) {
    static const vxml_dialog_document_adapter_v1 documents = {
        .abi_version = VXML_DIALOG_DOCUMENT_ADAPTER_ABI_V1, .struct_size = sizeof(documents),
        .open = open_voice_document, .close = close_voice_document
    };
    static const vxml_document_compile_adapter_v1 compiler = {
        .abi_version = VXML_DOCUMENT_COMPILE_ADAPTER_ABI_V1, .struct_size = sizeof(compiler),
        .compile = compile_voice_document
    };
    fs_stat_t info;
    if (fs_stat(path, &info) != 0 || !info.is_file || info.size > VOICE_DOCUMENT_BYTES) return NULL;
    room_voice_store_t *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    store->worker_prompts = worker_prompts;
    if (fs_read_file(path, &store->source) != 0 || store->source.len > VOICE_DOCUMENT_BYTES) {
        room_voice_store_destroy(store);
        return NULL;
    }

    const vxml_document_store_config_v1 config = {
        .abi_version = VXML_DOCUMENT_STORE_CONFIG_ABI_V1,
        .struct_size = sizeof(config), .application_uri = voice_document_uri,
        .application_uri_size = sizeof(voice_document_uri) - 1u,
        /* Navigation acquires the next borrow before releasing the current one. */
        .capacity = call_capacity + 1u, .max_uri_bytes = VOICE_URI_BYTES,
        .max_document_bytes = VOICE_DOCUMENT_BYTES,
        .max_cache_bytes = VOICE_DOCUMENT_BYTES + VOICE_URI_BYTES,
        .voice_limits = vxml_default_limits(),
        .documents = &documents, .document_user = store,
        .compiler = &compiler, .compiler_user = store
    };
    if (vxml_document_store_init(&store->store, &config) != VXML_DOCUMENT_STORE_OK) {
        room_voice_store_destroy(store);
        return NULL;
    }
    vxml_document_ref ref = {0};
    if (vxml_document_store_acquire(&store->store, voice_document_uri,
                                     sizeof(voice_document_uri) - 1u, NULL, &ref,
                                     NULL) != VXML_DOCUMENT_STORE_OK) {
        room_voice_store_destroy(store);
        return NULL;
    }
    vxml_document_store_release(&store->store, &ref);
    return store;
}

void room_voice_store_destroy(room_voice_store_t *store) {
    if (!store) return;
    if (store->store.impl) vxml_document_store_destroy(&store->store);
    fs_buf_free(&store->source);
    free(store);
}

static void commit_menu(void *user) {
    room_voice_dialog_t *dialog = user;
    dialog->input_generation = ++dialog->last_input_generation;
}

static void discard_menu(void *user) {
    room_voice_dialog_t *dialog = user;
    dialog->collect_generation = 0;
    dialog->choice_count = 0;
}

static void cancel_menu(void *user, uint64_t generation) {
    room_voice_dialog_t *dialog = user;
    if (dialog->collect_generation == generation) {
        dialog->input_generation = 0;
        discard_menu(dialog);
    }
}

static vxml_status prepare_menu(void *user, const vxml_cmeta_menu_collect_request_v3 *request,
                                vxml_cmeta_collect_ticket_v1 *ticket, const char **error) {
    room_voice_dialog_t *dialog = user;
    if (dialog->input_generation || dialog->last_input_generation == UINT32_MAX ||
        request->choice_count > VOICE_MENU_CHOICES) {
        *error = "DTMF input capacity exhausted";
        return VXML_LIMIT_EXCEEDED;
    }
    for (size_t i = 0; i < request->choice_count; ++i) {
        const vxml_cmeta_name_view dtmf = request->choices[i].dtmf;
        if (dtmf.size != 1u || !memchr("0123456789*#", dtmf.data[0], 12u)) {
            *error = "RoomService menus require single DTMF keys";
            return VXML_UNSUPPORTED_FEATURE;
        }
        const vxml_cmeta_name_view phrase = request->choices[i].speech;
        char *label = dialog->speech[i];
        if (phrase.size > VOICE_PHRASE_BYTES) {
            *error = "Menu phrase exceeds the English input limit";
            return VXML_LIMIT_EXCEEDED;
        }
        for (size_t j = 0; j < phrase.size; ++j) {
            char ch = phrase.data[j];
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (!(ch >= 'a' && ch <= 'z') &&
                !(ch == ' ' && j && j + 1 < phrase.size && label[j - 1] != ' ')) {
                *error = "Use English words separated by spaces in menu choices";
                return VXML_UNSUPPORTED_FEATURE;
            }
            label[j] = ch;
        }
        label[phrase.size] = '\0';
        for (size_t j = 0; j < i; ++j) {
            if ((label[0] && !strcmp(label, dialog->speech[j])) ||
                (dtmf.data[0] == dialog->choices[j] && (label[0] || dialog->speech[j][0]))) {
                *error = "Ambiguous speech menu phrase or key";
                return VXML_UNSUPPORTED_FEATURE;
            }
        }
        dialog->choices[i] = dtmf.data[0];
    }
    dialog->collect_generation = request->generation;
    dialog->choice_count = request->choice_count;
    *ticket = (vxml_cmeta_collect_ticket_v1){commit_menu, discard_menu, dialog};
    return VXML_OK;
}

static vxml_status reject_field_collection(void *user, const vxml_cmeta_collect_request_v2 *request,
                                            vxml_cmeta_collect_ticket_v1 *ticket,
                                            const char **error) {
    (void)user;
    (void)request;
    (void)ticket;
    *error = "RoomService provides DTMF menu collection";
    return VXML_UNSUPPORTED_FEATURE;
}

static void commit_prompt(void *user) {
    room_voice_dialog_t *dialog = user;
    dialog->prompt_committed = true;
}

static void discard_prompt(void *user) {
    room_voice_dialog_t *dialog = user;
    dialog->prompt_generation = 0u;
    dialog->prompt_committed = false;
}

static void cancel_prompt(void *user, uint64_t generation) {
    room_voice_dialog_t *dialog = user;
    if (dialog->prompt_generation == generation) discard_prompt(dialog);
}

static vxml_status prepare_prompt(void *user, const vxml_cmeta_prompt_media_batch_request_v1 *request,
                                  vxml_cmeta_prompt_media_ticket_v1 *ticket, const char **error) {
    room_voice_dialog_t *dialog = user;
    if (dialog->prompt_generation) return VXML_LIMIT_EXCEEDED;
    if (request->bargein || request->segment_count != 1u) {
        *error = "Worker prompts require one non-bargeable segment";
        return VXML_UNSUPPORTED_FEATURE;
    }
    const vxml_cmeta_name_view path = request->segments[0].payload;
    if (request->segments[0].kind == VXML_CMETA_PROMPT_MEDIA_TEXT) {
        if (!ivr_prompt_text_valid(path.data, path.size)) {
            *error = "Worker speech requires short, verbalized English text";
            return VXML_UNSUPPORTED_FEATURE;
        }
        const size_t size = sizeof(IVR_TEXT_PREFIX) - 1u;
        memcpy(dialog->prompt_resource, IVR_TEXT_PREFIX, size);
        memcpy(dialog->prompt_resource + size, path.data, path.size);
        dialog->prompt_resource[size + path.size] = '\0';
    } else if (request->segments[0].kind == VXML_CMETA_PROMPT_MEDIA_AUDIO) {
        *error = room_prompt_wav(path.data, path.size, dialog->prompt_resource, sizeof(dialog->prompt_resource));
        if (*error) return VXML_UNSUPPORTED_FEATURE;
    } else {
        return VXML_UNSUPPORTED_FEATURE;
    }
    dialog->prompt_generation = request->generation;
    *ticket = (vxml_cmeta_prompt_media_ticket_v1){commit_prompt, discard_prompt, dialog};
    return VXML_OK;
}

static vxml_status init_voice_session(void *user, vxml_session *session,
                                       const vxml_program *program) {
    static const vxml_cmeta_collect_adapter_v3 collect = {
        .abi_version = VXML_CMETA_COLLECT_ADAPTER_ABI_V3, .struct_size = sizeof(collect),
        .capabilities = VXML_CMETA_COLLECT_CAP_MENU_CHOICE |
                        VXML_CMETA_COLLECT_CAP_MENU_SPEECH_EXACT,
        .prepare = reject_field_collection, .prepare_menu = prepare_menu, .cancel = cancel_menu
    };
    static const voice_menu_model_t initial = {0};
    static const vxml_cmeta_prompt_media_adapter_v2 prompts = {
        .abi_version = VXML_CMETA_PROMPT_MEDIA_ADAPTER_ABI_V2, .struct_size = sizeof(prompts),
        .capabilities = VXML_CMETA_PROMPT_MEDIA_CAP_AUDIO | VXML_CMETA_PROMPT_MEDIA_CAP_TEXT,
        .prepare = prepare_prompt, .cancel = cancel_prompt
    };
    room_voice_dialog_t *dialog = user;
    const vxml_cmeta_session_options_v1 config = {
        .abi_version = VXML_CMETA_SESSION_OPTIONS_ABI_V1, .struct_size = sizeof(config),
        .initial_root = &initial, .max_transaction_bytes = 4096u, .max_execution_steps = 128u,
        .collect = &collect, .collect_user = dialog,
        .prompt_media = dialog->worker_prompts ? &prompts : NULL, .prompt_media_user = dialog,
        .max_event_counters = 16u, .max_event_name_bytes = 64u, .max_event_dispatch_depth = 8u
    };
    const vxml_status status = vxml_session_init_cmeta(session, program, &config);
    if (status == VXML_OK) {
        dialog->session = session;
        dialog->session_progressed = true;
    }
    return status;
}

static vxml_status progress_voice_session(void *user, vxml_session *session, bool *progressed) {
    room_voice_dialog_t *dialog = user;
    const vxml_status status = vxml_session_cmeta_run_ready(session, progressed);
    dialog->session_progressed = *progressed;
    return status;
}

static void quiesce_voice_session(void *user, vxml_session *session) {
    room_voice_dialog_t *dialog = user;
    (void)session;
    dialog->session = NULL;
    dialog->input_generation = 0;
    discard_prompt(dialog);
}

static vxml_dialog_event_sink_status copy_voice_event(void *user, const vxml_dialog_event_v1 *source) {
    room_voice_dialog_t *dialog = user;
    if (dialog->event.name) return VXML_DIALOG_EVENT_FULL;
    if (!source->name_size || !source->dialog_id_size ||
        source->connection_id_size != strlen(dialog->connection_id) ||
        memcmp(source->connection_id, dialog->connection_id, source->connection_id_size) != 0 ||
        source->name_size > sizeof(dialog->event_name) ||
        source->dialog_id_size > sizeof(dialog->event_dialog_id) ||
        source->reason_size > sizeof(dialog->event_reason)) {
        return VXML_DIALOG_EVENT_INVALID_ARGUMENT;
    }
    memcpy(dialog->event_name, source->name, source->name_size);
    memcpy(dialog->event_dialog_id, source->dialog_id, source->dialog_id_size);
    dialog->event = (ccxml_event){
        .name = dialog->event_name, .name_size = source->name_size,
        .connection_id = dialog->connection_id, .connection_id_size = source->connection_id_size,
        .dialog_id = dialog->event_dialog_id, .dialog_id_size = source->dialog_id_size
    };
    if (source->reason_size) {
        memcpy(dialog->event_reason, source->reason, source->reason_size);
        dialog->event.reason = dialog->event_reason;
        dialog->event.reason_size = source->reason_size;
    }
    if (source->result.kind == VXML_CMETA_EXIT_EXPRESSION && source->result.count == 1u &&
        source->result.entries[0].value.kind == VXML_CMETA_VALUE_SINT) {
        dialog->event_result = (vxml_cmeta_exit_entry){.value = source->result.entries[0].value};
        dialog->event.result = (vxml_exit_result_view){
            VXML_CMETA_EXIT_EXPRESSION, &dialog->event_result, 1u};
    } else if (source->result.kind != VXML_CMETA_EXIT_EMPTY) {
        dialog->event = (ccxml_event){0};
        return VXML_DIALOG_EVENT_INVALID_ARGUMENT;
    }
    return VXML_DIALOG_EVENT_ACCEPTED;
}

room_voice_dialog_t *room_voice_dialog_create(room_voice_store_t *store,
                                              const char *connection_id,
                                              ccxml_session_config *ccxml) {
    static const ccxml_exit_result_field result = {.kind = VXML_CMETA_VALUE_SINT};
    static const vxml_dialog_event_sink_v1 events = {
        .abi_version = VXML_DIALOG_EVENT_SINK_ABI_V1, .struct_size = sizeof(events),
        .try_publish = copy_voice_event
    };
    static const vxml_session_factory_v1 factory = {
        .abi_version = VXML_SESSION_FACTORY_ABI_V1, .struct_size = sizeof(factory),
        .init = init_voice_session, .run_ready = progress_voice_session,
        .quiesce = quiesce_voice_session
    };
    room_voice_dialog_t *dialog = calloc(1, sizeof(*dialog));
    if (!dialog) return NULL;
    dialog->connection_id = connection_id;
    dialog->worker_prompts = store->worker_prompts;
    const ccxml_cmeta_datamodel_config_v1 datamodel = {
        .abi_version = CCXML_CMETA_DATAMODEL_CONFIG_ABI_V1, .struct_size = sizeof(datamodel),
        .root = cmeta_reflected_data(voice_datamodel_t), .state = &dialog->state,
        .max_path_depth = 4u, .max_string_bytes = VOICE_EVENT_TEXT_BYTES,
        .result_fields = &result, .result_field_count = 1u
    };
    if (ccxml_cmeta_datamodel_init(&dialog->ccxml_datamodel, &datamodel) != CCXML_OK) {
        room_voice_dialog_destroy(dialog);
        return NULL;
    }
    vxml_dialog_manager_config_v4 config = vxml_dialog_manager_default_config_v4();
    config.capacity = 1u;
    config.upstream = ccxml->telephony;
    config.upstream_user = ccxml->telephony_user;
    config.document_store = &store->store;
    config.events = &events;
    config.event_user = dialog;
    config.session_factory = &factory;
    config.session_factory_user = dialog;
    if (vxml_dialog_manager_init_v4(&dialog->manager, &config) != VXML_DIALOG_MANAGER_OK) {
        room_voice_dialog_destroy(dialog);
        return NULL;
    }
    ccxml->telephony = vxml_dialog_manager_ccxml_adapter();
    ccxml->telephony_user = vxml_dialog_manager_ccxml_user(&dialog->manager);
    ccxml->datamodel = ccxml_cmeta_datamodel_adapter();
    ccxml->datamodel_user = &dialog->ccxml_datamodel;
    return dialog;
}

void room_voice_dialog_destroy(room_voice_dialog_t *dialog) {
    if (!dialog) return;
    if (dialog->manager.impl) {
        vxml_dialog_manager_close(&dialog->manager);
        vxml_dialog_manager_destroy(&dialog->manager);
    }
    ccxml_cmeta_datamodel_destroy(&dialog->ccxml_datamodel);
    tstr_free(dialog->state.dialog);
    free(dialog);
}

ccxml_status room_voice_dialog_progress(room_voice_dialog_t *dialog, ccxml_event *event,
                                        bool *progressed) {
    *event = (ccxml_event){0};
    dialog->session_progressed = false;
    size_t processed = 0;
    const vxml_dialog_manager_status status = vxml_dialog_manager_run_ready(
        &dialog->manager, 1u, &processed);
    if (status != VXML_DIALOG_MANAGER_OK &&
        !(status == VXML_DIALOG_MANAGER_EVENT_FULL && dialog->event.name)) {
        return CCXML_ADAPTER_ERROR;
    }
    *event = dialog->event;
    *progressed = event->name || dialog->session_progressed;
    dialog->event = (ccxml_event){0};
    return CCXML_OK;
}

uint32_t room_voice_dialog_input_generation(const room_voice_dialog_t *dialog) {
    return dialog && !dialog->prompt_generation ? dialog->input_generation : 0;
}

const char *room_voice_dialog_choice(const room_voice_dialog_t *dialog, size_t index,
                                     char *digit) {
    if (!room_voice_dialog_input_generation(dialog) || index >= dialog->choice_count) return NULL;
    *digit = dialog->choices[index];
    return dialog->speech[index];
}

vxml_status room_voice_dialog_submit_digit(room_voice_dialog_t *dialog,
                                           uint32_t generation, char digit) {
    if (!dialog || !dialog->session || !generation ||
        room_voice_dialog_input_generation(dialog) != generation) {
        return VXML_INVALID_STATE;
    }
    for (size_t choice = 0; choice < dialog->choice_count; ++choice) {
        if (dialog->choices[choice] != digit) continue;
        const vxml_cmeta_menu_completion_v1 completion = {
            .abi_version = VXML_CMETA_MENU_COMPLETION_ABI_V1, .struct_size = sizeof(completion),
            .generation = dialog->collect_generation, .choice_index = choice
        };
        if (vxml_session_cmeta_menu_try_complete(dialog->session, &completion) !=
            VXML_CMETA_COLLECT_INGRESS_ACCEPTED) return VXML_INVALID_STATE;
        dialog->input_generation = 0;
        return VXML_OK;
    }
    dialog->input_generation = 0;
    return vxml_session_cmeta_nomatch(dialog->session);
}

const char *room_voice_dialog_pending_prompt(const room_voice_dialog_t *dialog,
                                             uint64_t *generation) {
    if (!dialog || !dialog->prompt_committed) return NULL;
    *generation = dialog->prompt_generation;
    return dialog->prompt_resource;
}

vxml_status room_voice_dialog_complete_prompt(room_voice_dialog_t *dialog,
                                               uint64_t generation, bool played) {
    if (!dialog || !dialog->session || !dialog->prompt_committed ||
        dialog->prompt_generation != generation) return VXML_INVALID_STATE;
    const vxml_cmeta_prompt_media_completion_v3 result = {
        .abi_version = VXML_CMETA_PROMPT_MEDIA_COMPLETION_ABI_V3,
        .struct_size = sizeof(result), .generation = generation,
        .outcome = played ? VXML_CMETA_PROMPT_MEDIA_OUTCOME_COMPLETED : VXML_CMETA_PROMPT_MEDIA_OUTCOME_FAILED,
        .failure = played ? VXML_CMETA_PROMPT_MEDIA_FAILURE_NONE : VXML_CMETA_PROMPT_MEDIA_FAILURE_NORESOURCE
    };
    if (vxml_session_cmeta_prompt_media_try_complete(dialog->session, &result) !=
        VXML_CMETA_PROMPT_MEDIA_INGRESS_ACCEPTED) return VXML_INVALID_STATE;
    discard_prompt(dialog);
    return VXML_OK;
}
