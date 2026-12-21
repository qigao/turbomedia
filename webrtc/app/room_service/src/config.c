#include "room_service/config.h"
#include "../../config_toml.h"
#include "turbo_media_auth.h"
#include "turbo_media_revocation_fanout.h"
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#include "turbo_media_call_grant.h"
#include "room_service_prompt.h"
#include "turbo_room_service.h"
#endif
#include "core/platform.h"
#include <core/clock.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


typedef enum room_service_config_string_e {
    ROOM_CONFIG_STRING_FILE = 0,
    ROOM_CONFIG_STRING_BIND_HOST,
    ROOM_CONFIG_STRING_TLS_CERT_FILE,
    ROOM_CONFIG_STRING_TLS_KEY_FILE,
    ROOM_CONFIG_STRING_NODE_ID,
    ROOM_CONFIG_STRING_CONTROL_TOKEN,
    ROOM_CONFIG_STRING_AUTH_ISSUER,
    ROOM_CONFIG_STRING_AUTH_ACTIVE_KEY_ID,
    ROOM_CONFIG_STRING_AUTH_ACTIVE_SECRET,
    ROOM_CONFIG_STRING_AUTH_PREVIOUS_KEY_ID,
    ROOM_CONFIG_STRING_AUTH_PREVIOUS_SECRET,
    ROOM_CONFIG_STRING_AUTH_REVOKED_TOKEN_SHA256,
    ROOM_CONFIG_STRING_SFU_CONTROL_URL,
    ROOM_CONFIG_STRING_SFU_NODES,
    ROOM_CONFIG_STRING_SFU_REVOCATION_SERVER_NAMES,
    ROOM_CONFIG_STRING_SFU_CONTROL_TOKEN,
    ROOM_CONFIG_STRING_SFU_CA_FILE,
    ROOM_CONFIG_STRING_SFU_AUTH_ISSUER,
    ROOM_CONFIG_STRING_SFU_AUTH_KEY_ID,
    ROOM_CONFIG_STRING_SFU_AUTH_SECRET,
    ROOM_CONFIG_STRING_LOG_LEVEL,
    ROOM_CONFIG_STRING_CCXML_ROOM_ID,
    ROOM_CONFIG_STRING_CCXML_ADMISSION_FILE,
    ROOM_CONFIG_STRING_CCXML_VOICE_DIALOG_FILE,
    ROOM_CONFIG_STRING_CCXML_PROMPT_WORKER_TENANT,
    ROOM_CONFIG_STRING_CCXML_QUEUE_PROMPT,
    ROOM_CONFIG_STRING_CCXML_CUSTOMER_FILE,
    ROOM_CONFIG_STRING_CCXML_CDR_FILE,
    ROOM_CONFIG_STRING_CONTROL_WS_BIND_HOST,
    ROOM_CONFIG_STRING_CONTROL_WS_PATH,
    ROOM_CONFIG_STRING_CONTROL_WS_CA_FILE,
    ROOM_CONFIG_STRING_CONTROL_WS_CERT_FILE,
    ROOM_CONFIG_STRING_CONTROL_WS_KEY_FILE,
    ROOM_CONFIG_STRING_CONTROL_WS_KEY_PASSWORD,
    ROOM_CONFIG_STRING_CCXML_ROUTE_BASE,
    ROOM_CONFIG_STRING_CONTROL_WS_WORKER_BASE =
        ROOM_CONFIG_STRING_CCXML_ROUTE_BASE + ROOM_SERVICE_MAX_CCXML_ROUTES * 2,
    ROOM_CONFIG_STRING_COUNT =
        ROOM_CONFIG_STRING_CONTROL_WS_WORKER_BASE +
        ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES * 7
} room_service_config_string_t;

#define ROOM_CONFIG_ROUTE_STRING(route_index, field_index) \
    (ROOM_CONFIG_STRING_CCXML_ROUTE_BASE + (route_index) * 2 + (field_index))
#define ROOM_CONFIG_CONTROL_WS_WORKER_STRING(worker_index, field_index) \
    (ROOM_CONFIG_STRING_CONTROL_WS_WORKER_BASE + (worker_index) * 7 + (field_index))

static const char *room_service_env_value(const char *name) {
    const char *value = getenv(name);
    return (value && value[0] != '\0') ? value : NULL;
}

static int room_service_env_bool(const char *name, int current) {
    const char *value = getenv(name);

    if (!value || value[0] == '\0') {
        return current;
    }
    if (strcmp(value, "1") == 0 || strcmp(value, "true") == 0) {
        return 1;
    }
    if (strcmp(value, "0") == 0 || strcmp(value, "false") == 0) {
        return 0;
    }
    return 2;
}

static int room_service_env_int(const char *name, int current) {
    const char *value = getenv(name);
    char *end = NULL;
    long parsed;

    if (!value || value[0] == '\0') {
        return current;
    }
    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno != 0 || !end || *end != '\0' ||
        parsed < INT_MIN || parsed > INT_MAX) {
        return INT_MIN;
    }
    return (int)parsed;
}

static int room_service_has_nonspace(const char *start, const char *end) {
    while (start < end) {
        if (!isspace((unsigned char)*start)) {
            return 1;
        }
        start++;
    }
    return 0;
}

static int room_service_sfu_nodes_syntax_valid(const char *nodes) {
    const char *entry;

    if (!nodes || nodes[0] == '\0') {
        return 1;
    }

    entry = nodes;
    while (*entry) {
        const char *end = strchr(entry, ',');
        const char *equals;

        if (!end) {
            end = entry + strlen(entry);
        }
        equals = memchr(entry, '=', (size_t)(end - entry));
        if (!equals ||
            !room_service_has_nonspace(entry, equals) ||
            !room_service_has_nonspace(equals + 1, end)) {
            return 0;
        }
        entry = (*end == ',') ? end + 1 : end;
    }

    return 1;
}

static int room_service_is_loopback(const char *host) {
    return host &&
           (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "::1") == 0 ||
            strcmp(host, "localhost") == 0);
}

static int room_service_fingerprint_valid(const char *value) {
    size_t i;
    if (!value || strlen(value) != 71u || memcmp(value, "sha256:", 7u) != 0) {
        return 0;
    }
    for (i = 7u; i < 71u; ++i) {
        if (!((value[i] >= '0' && value[i] <= '9') ||
              (value[i] >= 'a' && value[i] <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

/* 1 when scope is NULL, "*", or a comma-separated list of non-empty tokens
   with no spaces (the adapter performs the final semantic validation). */
static int room_service_scope_valid(const char *scope) {
    const char *p;
    if (!scope) {
        return 1;
    }
    if (scope[0] == '\0' || strcmp(scope, "*") == 0) {
        return scope[0] != '\0' ? 1 : 0;
    }
    p = scope;
    while (*p) {
        if (*p == ',' || *p == ' ' || *p == '\t' || *p == '\r' ||
            *p == '\n') {
            return 0;
        }
        while (*p && *p != ',') {
            ++p;
        }
        if (*p == ',') {
            ++p;
            if (*p == '\0' || *p == ',') {
                return 0;
            }
        }
    }
    return 1;
}

static int room_service_control_identities_valid(
    const room_service_app_config_t *config) {
    uint64_t now_ms = realtime_ms();
    int i;
    int j;
    if (config->control_ws_worker_identity_count <= 0 ||
        config->control_ws_worker_identity_count >
            ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES) {
        return 0;
    }
    for (i = 0; i < config->control_ws_worker_identity_count; ++i) {
        const room_service_control_worker_identity_t *entry =
            &config->control_ws_worker_identities[i];
        if (!entry->worker_id || entry->worker_id[0] == '\0' ||
            strlen(entry->worker_id) > 127u ||
            !room_service_fingerprint_valid(
                entry->active_certificate_sha256) ||
            entry->generation == 0u) {
            return 0;
        }
        if (entry->previous_certificate_sha256) {
            if (!room_service_fingerprint_valid(
                    entry->previous_certificate_sha256) ||
                entry->previous_expires_at_ms <= now_ms ||
                strcmp(entry->previous_certificate_sha256,
                       entry->active_certificate_sha256) == 0) {
                return 0;
            }
        } else if (entry->previous_expires_at_ms != 0u) {
            return 0;
        }
        if ((entry->tenant_id && (entry->tenant_id[0] == '\0' ||
                                  strlen(entry->tenant_id) > 63u)) ||
            !room_service_scope_valid(entry->room_scope) ||
            !room_service_scope_valid(entry->call_scope) ||
            !room_service_scope_valid(entry->content_capabilities)) {
            return 0;
        }
        for (j = 0; j < i; ++j) {
            const room_service_control_worker_identity_t *prior =
                &config->control_ws_worker_identities[j];
            if (strcmp(prior->worker_id, entry->worker_id) == 0 ||
                strcmp(prior->active_certificate_sha256,
                       entry->active_certificate_sha256) == 0 ||
                (entry->previous_certificate_sha256 &&
                 strcmp(prior->active_certificate_sha256,
                        entry->previous_certificate_sha256) == 0) ||
                (prior->previous_certificate_sha256 &&
                 strcmp(prior->previous_certificate_sha256,
                        entry->active_certificate_sha256) == 0) ||
                (prior->previous_certificate_sha256 &&
                 entry->previous_certificate_sha256 &&
                 strcmp(prior->previous_certificate_sha256,
                        entry->previous_certificate_sha256) == 0)) {
                return 0;
            }
        }
    }
    return 1;
}

void room_service_app_config_init(room_service_app_config_t *config) {
    if (!config) {
        return;
    }

    config->config_file = NULL;
    config->bind_host = "0.0.0.0";
    config->bind_port = 9090;
    config->use_tls = 0;
    config->tls_cert_file = NULL;
    config->tls_key_file = NULL;
    config->node_id = "room-service-local";
    config->control_token = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_TOKEN");
    config->auth_issuer = "turbomedia";
    config->auth_active_key_id =
        room_service_env_value("TURBO_ROOM_SERVICE_AUTH_ACTIVE_KEY_ID");
    config->auth_active_secret =
        room_service_env_value("TURBO_ROOM_SERVICE_AUTH_ACTIVE_SECRET");
    config->auth_previous_key_id =
        room_service_env_value("TURBO_ROOM_SERVICE_AUTH_PREVIOUS_KEY_ID");
    config->auth_previous_secret =
        room_service_env_value("TURBO_ROOM_SERVICE_AUTH_PREVIOUS_SECRET");
    config->auth_revoked_token_sha256 =
        room_service_env_value(
            "TURBO_ROOM_SERVICE_AUTH_REVOKED_TOKEN_SHA256");
    config->auth_clock_skew_seconds =
        TURBO_MEDIA_AUTH_DEFAULT_CLOCK_SKEW_SECONDS;
    config->auth_max_ttl_seconds =
        TURBO_MEDIA_AUTH_DEFAULT_MAX_TTL_SECONDS;
    config->sfu_control_url = NULL;
    config->sfu_nodes = room_service_env_value("TURBO_ROOM_SERVICE_SFU_NODES");
    config->sfu_revocation_server_names =
        room_service_env_value(
            "TURBO_ROOM_SERVICE_SFU_REVOCATION_SERVER_NAMES");
    config->sfu_control_token =
        room_service_env_value("TURBO_ROOM_SERVICE_SFU_CONTROL_TOKEN");
    config->sfu_ca_file = room_service_env_value("TURBO_ROOM_SERVICE_SFU_CA_FILE");
    config->sfu_auth_issuer = "turbomedia";
    config->sfu_auth_key_id =
        room_service_env_value("TURBO_ROOM_SERVICE_SFU_AUTH_KEY_ID");
    config->sfu_auth_secret =
        room_service_env_value("TURBO_ROOM_SERVICE_SFU_AUTH_SECRET");
    config->sfu_auth_ttl_seconds = 60;
    config->sfu_revocation_timeout_ms = 3000;
    config->sfu_revocation_max_attempts = 3;
    config->max_rooms = 1024;
    config->auto_create_rooms = 1;
    config->dry_run = 0;
    config->log_level = "info";
    config->ccxml_room_id = NULL;
    config->ccxml_admission_file = NULL;
    config->ccxml_voice_dialog_file = NULL;
    config->ccxml_prompt_worker_tenant = NULL;
    config->ccxml_route_count = 0;
    memset(config->ccxml_routes, 0, sizeof(config->ccxml_routes));
    config->ccxml_queue_prompt = NULL;
    config->ccxml_customer_file = NULL;
    config->ccxml_cdr_file = NULL;
    config->control_ws_bind_host = "127.0.0.1";
    config->control_ws_bind_port = 0;
    config->control_ws_path = "/internal/ivr/control";
    config->control_ws_worker_heartbeat_ms = 5000;
    config->control_ws_worker_lease_ms = 15000;
    config->control_ws_dispatch_deadline_ms = 5000;
    config->control_ws_dialog_capacity = 256;
    config->control_ws_use_tls = 0;
    config->control_ws_allow_insecure_loopback = 0;
    config->control_ws_ca_file = NULL;
    config->control_ws_cert_file = NULL;
    config->control_ws_key_file = NULL;
    config->control_ws_key_password = NULL;
    memset(config->control_ws_worker_identities, 0,
           sizeof(config->control_ws_worker_identities));
    config->control_ws_worker_identity_count = 0;
    config->private_data = NULL;
}

static int room_service_config_clone_strings(
    const room_service_app_config_t *source,
    room_service_app_config_t *candidate,
    rtc_app_config_storage_t *storage) {
#define ROOM_CONFIG_CLONE(index, field)                                            \
    do {                                                                            \
        if (rtc_app_config_storage_copy(storage, index, source->field,              \
                                        &candidate->field) != 0) {                   \
            return -1;                                                              \
        }                                                                           \
    } while (0)

    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_FILE, config_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_BIND_HOST, bind_host);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_TLS_CERT_FILE, tls_cert_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_TLS_KEY_FILE, tls_key_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_NODE_ID, node_id);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_TOKEN, control_token);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_ISSUER, auth_issuer);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_ACTIVE_KEY_ID, auth_active_key_id);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_ACTIVE_SECRET, auth_active_secret);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_PREVIOUS_KEY_ID, auth_previous_key_id);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_PREVIOUS_SECRET, auth_previous_secret);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_AUTH_REVOKED_TOKEN_SHA256,
                      auth_revoked_token_sha256);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_CONTROL_URL, sfu_control_url);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_NODES, sfu_nodes);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_REVOCATION_SERVER_NAMES,
                      sfu_revocation_server_names);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_CONTROL_TOKEN, sfu_control_token);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_CA_FILE, sfu_ca_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_AUTH_ISSUER, sfu_auth_issuer);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_AUTH_KEY_ID, sfu_auth_key_id);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_SFU_AUTH_SECRET, sfu_auth_secret);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_LOG_LEVEL, log_level);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_ROOM_ID, ccxml_room_id);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_ADMISSION_FILE,
                      ccxml_admission_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_VOICE_DIALOG_FILE,
                      ccxml_voice_dialog_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_PROMPT_WORKER_TENANT,
                      ccxml_prompt_worker_tenant);
    if (source->ccxml_route_count < 0 || source->ccxml_route_count > ROOM_SERVICE_MAX_CCXML_ROUTES)
        return -1;
    for (int i = 0; i < source->ccxml_route_count; ++i) {
        ROOM_CONFIG_CLONE(ROOM_CONFIG_ROUTE_STRING(i, 0), ccxml_routes[i].queue);
        ROOM_CONFIG_CLONE(ROOM_CONFIG_ROUTE_STRING(i, 1), ccxml_routes[i].skill);
    }
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_QUEUE_PROMPT, ccxml_queue_prompt);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_CUSTOMER_FILE, ccxml_customer_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CCXML_CDR_FILE, ccxml_cdr_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_BIND_HOST, control_ws_bind_host);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_PATH, control_ws_path);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_CA_FILE, control_ws_ca_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_CERT_FILE, control_ws_cert_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_KEY_FILE, control_ws_key_file);
    ROOM_CONFIG_CLONE(ROOM_CONFIG_STRING_CONTROL_WS_KEY_PASSWORD, control_ws_key_password);

    for (int i = 0; i < ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES; ++i) {
        if (rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 0),
                source->control_ws_worker_identities[i].worker_id,
                &candidate->control_ws_worker_identities[i].worker_id) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 1),
                source->control_ws_worker_identities[i].active_certificate_sha256,
                &candidate->control_ws_worker_identities[i]
                     .active_certificate_sha256) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 2),
                source->control_ws_worker_identities[i].previous_certificate_sha256,
                &candidate->control_ws_worker_identities[i]
                     .previous_certificate_sha256) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 3),
                source->control_ws_worker_identities[i].tenant_id,
                &candidate->control_ws_worker_identities[i].tenant_id) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 4),
                source->control_ws_worker_identities[i].room_scope,
                &candidate->control_ws_worker_identities[i].room_scope) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 5),
                source->control_ws_worker_identities[i].call_scope,
                &candidate->control_ws_worker_identities[i].call_scope) != 0 ||
            rtc_app_config_storage_copy(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 6),
                source->control_ws_worker_identities[i].content_capabilities,
                &candidate->control_ws_worker_identities[i]
                     .content_capabilities) != 0) {
            return -1;
        }
    }

#undef ROOM_CONFIG_CLONE
    return 0;
}

static int room_service_config_apply_server(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {
        "host", "port", "use_tls", "cert_file", "key_file", "node_id"
    };

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "server", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "server", "host", storage,
                                  ROOM_CONFIG_STRING_BIND_HOST,
                                  &config->bind_host) != 0 ||
        rtc_app_toml_apply_int(table, "server", "port", &config->bind_port) != 0 ||
        rtc_app_toml_apply_bool(table, "server", "use_tls",
                                &config->use_tls) != 0 ||
        rtc_app_toml_apply_string(table, "server", "cert_file", storage,
                                  ROOM_CONFIG_STRING_TLS_CERT_FILE,
                                  &config->tls_cert_file) != 0 ||
        rtc_app_toml_apply_string(table, "server", "key_file", storage,
                                  ROOM_CONFIG_STRING_TLS_KEY_FILE,
                                  &config->tls_key_file) != 0 ||
        rtc_app_toml_apply_string(table, "server", "node_id", storage,
                                  ROOM_CONFIG_STRING_NODE_ID,
                                  &config->node_id) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_control(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {"token"};

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "control", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "control", "token", storage,
                                  ROOM_CONFIG_STRING_CONTROL_TOKEN,
                                  &config->control_token) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_auth(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {
        "issuer", "active_key_id", "active_secret", "previous_key_id",
        "previous_secret", "revoked_token_sha256", "clock_skew_seconds",
        "max_ttl_seconds"
    };

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "auth", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "auth", "issuer", storage,
                                  ROOM_CONFIG_STRING_AUTH_ISSUER,
                                  &config->auth_issuer) != 0 ||
        rtc_app_toml_apply_string(table, "auth", "active_key_id", storage,
                                  ROOM_CONFIG_STRING_AUTH_ACTIVE_KEY_ID,
                                  &config->auth_active_key_id) != 0 ||
        rtc_app_toml_apply_string(table, "auth", "active_secret", storage,
                                  ROOM_CONFIG_STRING_AUTH_ACTIVE_SECRET,
                                  &config->auth_active_secret) != 0 ||
        rtc_app_toml_apply_string(table, "auth", "previous_key_id", storage,
                                  ROOM_CONFIG_STRING_AUTH_PREVIOUS_KEY_ID,
                                  &config->auth_previous_key_id) != 0 ||
        rtc_app_toml_apply_string(table, "auth", "previous_secret", storage,
                                  ROOM_CONFIG_STRING_AUTH_PREVIOUS_SECRET,
                                  &config->auth_previous_secret) != 0 ||
        rtc_app_toml_apply_string(
            table, "auth", "revoked_token_sha256", storage,
            ROOM_CONFIG_STRING_AUTH_REVOKED_TOKEN_SHA256,
            &config->auth_revoked_token_sha256) != 0 ||
        rtc_app_toml_apply_int(table, "auth", "clock_skew_seconds",
                               &config->auth_clock_skew_seconds) != 0 ||
        rtc_app_toml_apply_int(table, "auth", "max_ttl_seconds",
                               &config->auth_max_ttl_seconds) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_sfu(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {
        "control_url", "nodes", "revocation_server_names",
        "control_token", "ca_file"
    };

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "sfu", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "sfu", "control_url", storage,
                                  ROOM_CONFIG_STRING_SFU_CONTROL_URL,
                                  &config->sfu_control_url) != 0 ||
        rtc_app_toml_apply_string(table, "sfu", "nodes", storage,
                                  ROOM_CONFIG_STRING_SFU_NODES,
                                  &config->sfu_nodes) != 0 ||
        rtc_app_toml_apply_string(
            table, "sfu", "revocation_server_names", storage,
            ROOM_CONFIG_STRING_SFU_REVOCATION_SERVER_NAMES,
            &config->sfu_revocation_server_names) != 0 ||
        rtc_app_toml_apply_string(table, "sfu", "control_token", storage,
                                  ROOM_CONFIG_STRING_SFU_CONTROL_TOKEN,
                                  &config->sfu_control_token) != 0 ||
        rtc_app_toml_apply_string(table, "sfu", "ca_file", storage,
                                  ROOM_CONFIG_STRING_SFU_CA_FILE,
                                  &config->sfu_ca_file) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_sfu_auth(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {
        "issuer", "key_id", "secret", "ttl_seconds",
        "revocation_timeout_ms", "revocation_max_attempts"
    };

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "sfu_auth", allowed,
            sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "sfu_auth", "issuer", storage,
                                  ROOM_CONFIG_STRING_SFU_AUTH_ISSUER,
                                  &config->sfu_auth_issuer) != 0 ||
        rtc_app_toml_apply_string(table, "sfu_auth", "key_id", storage,
                                  ROOM_CONFIG_STRING_SFU_AUTH_KEY_ID,
                                  &config->sfu_auth_key_id) != 0 ||
        rtc_app_toml_apply_string(table, "sfu_auth", "secret", storage,
                                  ROOM_CONFIG_STRING_SFU_AUTH_SECRET,
                                  &config->sfu_auth_secret) != 0 ||
        rtc_app_toml_apply_int(table, "sfu_auth", "ttl_seconds",
                               &config->sfu_auth_ttl_seconds) != 0 ||
        rtc_app_toml_apply_int(
            table, "sfu_auth", "revocation_timeout_ms",
            &config->sfu_revocation_timeout_ms) != 0 ||
        rtc_app_toml_apply_int(
            table, "sfu_auth", "revocation_max_attempts",
            &config->sfu_revocation_max_attempts) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_capacity(
    const toml_table_t *table,
    room_service_app_config_t *config) {
    static const char *const allowed[] = {"max_rooms"};

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "capacity", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_int(table, "capacity", "max_rooms",
                               &config->max_rooms) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_rooms(
    const toml_table_t *table,
    room_service_app_config_t *config) {
    static const char *const allowed[] = {"auto_create"};

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "rooms", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_bool(table, "rooms", "auto_create",
                                &config->auto_create_rooms) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_ccxml(
    const toml_table_t *table, room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const keys[] = {
        "room_id", "admission_file", "voice_dialog_file", "prompt_worker_tenant",
        "routes", "queue_prompt", "customer_file", "cdr_file"
    };
    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(table, "ccxml", keys,
                                     sizeof(keys) / sizeof(keys[0])) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "room_id", storage,
                                  ROOM_CONFIG_STRING_CCXML_ROOM_ID,
                                  &config->ccxml_room_id) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "admission_file", storage,
                                  ROOM_CONFIG_STRING_CCXML_ADMISSION_FILE,
                                  &config->ccxml_admission_file) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "voice_dialog_file", storage,
                                  ROOM_CONFIG_STRING_CCXML_VOICE_DIALOG_FILE,
                                  &config->ccxml_voice_dialog_file) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "prompt_worker_tenant", storage,
                                  ROOM_CONFIG_STRING_CCXML_PROMPT_WORKER_TENANT,
                                  &config->ccxml_prompt_worker_tenant) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "queue_prompt", storage,
                                  ROOM_CONFIG_STRING_CCXML_QUEUE_PROMPT, &config->ccxml_queue_prompt) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "customer_file", storage,
                                  ROOM_CONFIG_STRING_CCXML_CUSTOMER_FILE, &config->ccxml_customer_file) != 0 ||
        rtc_app_toml_apply_string(table, "ccxml", "cdr_file", storage,
                                  ROOM_CONFIG_STRING_CCXML_CDR_FILE, &config->ccxml_cdr_file) != 0) {
        return -1;
    }
    if (!rtc_app_toml_table_has_key(table, "routes")) return 0;
    toml_array_t *routes = toml_table_array(table, "routes");
    if (!routes) return -1;
    const int count = toml_array_len(routes);
    if (count < 0 || count > ROOM_SERVICE_MAX_CCXML_ROUTES) return -1;
    for (int i = 0; i < config->ccxml_route_count; ++i) {
        room_service_ccxml_route_t *route = &config->ccxml_routes[i];
        if (rtc_app_config_storage_replace(storage, ROOM_CONFIG_ROUTE_STRING(i, 0), NULL,
                                           &route->queue) != 0 ||
            rtc_app_config_storage_replace(storage, ROOM_CONFIG_ROUTE_STRING(i, 1), NULL,
                                           &route->skill) != 0) return -1;
    }
    memset(config->ccxml_routes, 0, sizeof(config->ccxml_routes));
    static const char *const fields[] = {"exit", "queue", "skill", "priority"};
    for (int i = 0; i < count; ++i) {
        toml_table_t *row = toml_array_table(routes, i);
        room_service_ccxml_route_t *route = &config->ccxml_routes[i];
        if (!row || rtc_app_toml_table_keys_valid(row, "ccxml.routes", fields,
                                                   sizeof(fields) / sizeof(fields[0])) != 0 ||
            !rtc_app_toml_table_has_key(row, "priority") ||
            rtc_app_toml_apply_int(row, "ccxml.routes", "exit", &route->exit_code) != 0 ||
            rtc_app_toml_apply_int(row, "ccxml.routes", "priority", &route->priority) != 0 ||
            rtc_app_toml_apply_string(row, "ccxml.routes", "queue", storage,
                                      ROOM_CONFIG_ROUTE_STRING(i, 0), &route->queue) != 0 ||
            rtc_app_toml_apply_string(row, "ccxml.routes", "skill", storage,
                                      ROOM_CONFIG_ROUTE_STRING(i, 1), &route->skill) != 0) return -1;
    }
    config->ccxml_route_count = count;
    return 0;
}

static int room_service_config_apply_runtime(
    const toml_table_t *table,
    room_service_app_config_t *config) {
    static const char *const allowed[] = {"dry_run"};

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "runtime", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_bool(table, "runtime", "dry_run",
                                &config->dry_run) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_logging(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {"level"};

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "logging", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "logging", "level", storage,
                                  ROOM_CONFIG_STRING_LOG_LEVEL,
                                  &config->log_level) != 0) {
        return -1;
    }
    return 0;
}

static int room_service_config_apply_control_ws_workers(
    const toml_table_t *table, room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    toml_array_t *workers;
    int count;
    int i;
    if (!rtc_app_toml_table_has_key(table, "workers")) {
        return 0;
    }
    workers = toml_table_array(table, "workers");
    if (!workers) {
        TLOG_ERROR("TOML key [control_ws].workers must be an array of tables");
        return -1;
    }
    count = toml_array_len(workers);
    if (count < 0 || count > ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES) {
        TLOG_ERRORF("TOML key [control_ws].workers exceeds the maximum of {} entries",
                   ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES);
        return -1;
    }
    for (i = 0; i < ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES; ++i) {
        room_service_control_worker_identity_t *identity =
            &config->control_ws_worker_identities[i];
        if (rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 0), NULL,
                &identity->worker_id) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 1), NULL,
                &identity->active_certificate_sha256) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 2), NULL,
                &identity->previous_certificate_sha256) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 3), NULL,
                &identity->tenant_id) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 4), NULL,
                &identity->room_scope) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 5), NULL,
                &identity->call_scope) != 0 ||
            rtc_app_config_storage_replace(
                storage, ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 6), NULL,
                &identity->content_capabilities) != 0) {
            return -1;
        }
        identity->previous_expires_at_ms = 0u;
        identity->generation = 0u;
    }
    for (i = 0; i < count; ++i) {
        static const char *const allowed[] = {
            "worker_id", "active_certificate_sha256",
            "previous_certificate_sha256", "previous_expires_at_ms",
            "generation", "tenant_id", "room_scope", "call_scope",
            "content_capabilities"};
        toml_table_t *worker = toml_array_table(workers, i);
        room_service_control_worker_identity_t *identity =
            &config->control_ws_worker_identities[i];
        toml_value_t value;
        if (!worker ||
            rtc_app_toml_table_keys_valid(
                worker, "control_ws.workers", allowed,
                sizeof(allowed) / sizeof(allowed[0])) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "worker_id", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 0),
                &identity->worker_id) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "active_certificate_sha256", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 1),
                &identity->active_certificate_sha256) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "previous_certificate_sha256", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 2),
                &identity->previous_certificate_sha256) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "tenant_id", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 3),
                &identity->tenant_id) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "room_scope", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 4),
                &identity->room_scope) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "call_scope", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 5),
                &identity->call_scope) != 0 ||
            rtc_app_toml_apply_string(
                worker, "control_ws.workers", "content_capabilities", storage,
                ROOM_CONFIG_CONTROL_WS_WORKER_STRING(i, 6),
                &identity->content_capabilities) != 0) {
            return -1;
        }
        if (rtc_app_toml_table_has_key(worker, "previous_expires_at_ms")) {
            value = toml_table_int(worker, "previous_expires_at_ms");
            if (!value.ok || value.u.i <= 0) return -1;
            identity->previous_expires_at_ms = (uint64_t)value.u.i;
        }
        if (!rtc_app_toml_table_has_key(worker, "generation")) return -1;
        value = toml_table_int(worker, "generation");
        if (!value.ok || value.u.i <= 0) return -1;
        identity->generation = (uint64_t)value.u.i;
    }
    config->control_ws_worker_identity_count = count;
    return 0;
}

static int room_service_config_apply_control_ws(
    const toml_table_t *table,
    room_service_app_config_t *config,
    rtc_app_config_storage_t *storage) {
    static const char *const allowed[] = {
        "bind_host", "bind_port", "path",
        "worker_heartbeat_ms", "worker_lease_ms", "dispatch_deadline_ms",
        "dialog_capacity",
        "use_tls", "allow_insecure_loopback", "ca_file", "cert_file",
        "key_file", "key_password",
        "workers"
    };

    if (!table) {
        return 0;
    }
    if (rtc_app_toml_table_keys_valid(
            table, "control_ws", allowed, sizeof(allowed) / sizeof(allowed[0])) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "bind_host", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_BIND_HOST,
                                  &config->control_ws_bind_host) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "path", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_PATH,
                                  &config->control_ws_path) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "ca_file", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_CA_FILE,
                                  &config->control_ws_ca_file) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "cert_file", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_CERT_FILE,
                                  &config->control_ws_cert_file) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "key_file", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_KEY_FILE,
                                  &config->control_ws_key_file) != 0 ||
        rtc_app_toml_apply_string(table, "control_ws", "key_password", storage,
                                  ROOM_CONFIG_STRING_CONTROL_WS_KEY_PASSWORD,
                                  &config->control_ws_key_password) != 0 ||
        rtc_app_toml_apply_int(table, "control_ws", "bind_port",
                               &config->control_ws_bind_port) != 0 ||
        rtc_app_toml_apply_int(table, "control_ws", "worker_heartbeat_ms",
                               &config->control_ws_worker_heartbeat_ms) != 0 ||
        rtc_app_toml_apply_int(table, "control_ws", "worker_lease_ms",
                               &config->control_ws_worker_lease_ms) != 0 ||
        rtc_app_toml_apply_int(table, "control_ws", "dispatch_deadline_ms",
                               &config->control_ws_dispatch_deadline_ms) != 0 ||
        rtc_app_toml_apply_int(table, "control_ws", "dialog_capacity",
                               &config->control_ws_dialog_capacity) != 0 ||
        rtc_app_toml_apply_bool(table, "control_ws", "use_tls",
                                &config->control_ws_use_tls) != 0 ||
        rtc_app_toml_apply_bool(table, "control_ws", "allow_insecure_loopback",
                                &config->control_ws_allow_insecure_loopback) != 0 ||
        room_service_config_apply_control_ws_workers(table, config, storage) != 0) {
        return -1;
    }
    return 0;
}

int room_service_app_config_load(room_service_app_config_t *config,
                                 const char *filename) {
    static const char *const root_keys[] = {
        "server", "control", "auth", "sfu", "sfu_auth", "capacity",
        "rooms", "runtime", "logging", "control_ws", "ccxml"
    };
    rtc_app_toml_document_t document;
    rtc_app_config_storage_t *storage = NULL;
    rtc_app_config_storage_t *old_storage;
    toml_table_t *server = NULL;
    toml_table_t *control = NULL;
    toml_table_t *auth = NULL;
    toml_table_t *sfu = NULL;
    toml_table_t *sfu_auth = NULL;
    toml_table_t *capacity = NULL;
    toml_table_t *rooms = NULL;
    toml_table_t *runtime = NULL;
    toml_table_t *logging = NULL;
    toml_table_t *control_ws = NULL;
    toml_table_t *ccxml = NULL;
    room_service_app_config_t candidate;
    int result = -1;

    if (!config || !filename || filename[0] == '\0') {
        TLOG_ERROR("Room service configuration load requires a non-empty filename");
        return -1;
    }
    storage = rtc_app_config_storage_create(ROOM_CONFIG_STRING_COUNT);
    if (!storage) {
        TLOG_ERROR("Failed to allocate room service configuration storage");
        return -1;
    }
    candidate = *config;
    candidate.private_data = storage;
    if (room_service_config_clone_strings(config, &candidate, storage) != 0 ||
        rtc_app_config_storage_copy(storage, ROOM_CONFIG_STRING_FILE, filename,
                                    &candidate.config_file) != 0) {
        TLOG_ERROR("Failed to copy room service configuration strings");
        goto cleanup_storage;
    }
    if (rtc_app_toml_document_open(&document, filename) != 0) {
        goto cleanup_storage;
    }

    if (rtc_app_toml_table_keys_valid(
            document.root, "root", root_keys,
            sizeof(root_keys) / sizeof(root_keys[0])) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "server", &server) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "control", &control) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "auth", &auth) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "sfu", &sfu) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "sfu_auth", &sfu_auth) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "capacity", &capacity) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "rooms", &rooms) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "runtime", &runtime) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "logging", &logging) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "control_ws", &control_ws) != 0 ||
        rtc_app_toml_get_optional_table(document.root, "ccxml", &ccxml) != 0 ||
        room_service_config_apply_server(server, &candidate, storage) != 0 ||
        room_service_config_apply_control(control, &candidate, storage) != 0 ||
        room_service_config_apply_auth(auth, &candidate, storage) != 0 ||
        room_service_config_apply_sfu(sfu, &candidate, storage) != 0 ||
        room_service_config_apply_sfu_auth(sfu_auth, &candidate, storage) != 0 ||
        room_service_config_apply_capacity(capacity, &candidate) != 0 ||
        room_service_config_apply_rooms(rooms, &candidate) != 0 ||
        room_service_config_apply_runtime(runtime, &candidate) != 0 ||
        room_service_config_apply_logging(logging, &candidate, storage) != 0 ||
        room_service_config_apply_control_ws(control_ws, &candidate, storage) != 0 ||
        room_service_config_apply_ccxml(ccxml, &candidate, storage) != 0 ||
        room_service_app_config_validate(&candidate) != 0) {
        goto cleanup_document;
    }

    old_storage = (rtc_app_config_storage_t *)config->private_data;
    *config = candidate;
    storage = NULL;
    rtc_app_config_storage_destroy(old_storage);
    result = 0;

cleanup_document:
    rtc_app_toml_document_close(&document);
cleanup_storage:
    rtc_app_config_storage_destroy(storage);
    return result;
}

void room_service_app_config_apply_environment(
    room_service_app_config_t *config) {
    const char *value;

    if (!config) {
        return;
    }
    config->use_tls = room_service_env_bool(
        "TURBO_ROOM_SERVICE_USE_TLS", config->use_tls);
    value = room_service_env_value("TURBO_ROOM_SERVICE_TLS_CERT_FILE");
    if (value) {
        config->tls_cert_file = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_TLS_KEY_FILE");
    if (value) {
        config->tls_key_file = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_TOKEN");
    if (value) {
        config->control_token = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_AUTH_ISSUER");
    if (value) {
        config->auth_issuer = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_AUTH_ACTIVE_KEY_ID");
    if (value) {
        config->auth_active_key_id = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_AUTH_ACTIVE_SECRET");
    if (value) {
        config->auth_active_secret = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_AUTH_PREVIOUS_KEY_ID");
    if (value) {
        config->auth_previous_key_id = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_AUTH_PREVIOUS_SECRET");
    if (value) {
        config->auth_previous_secret = value;
    }
    value = room_service_env_value(
        "TURBO_ROOM_SERVICE_AUTH_REVOKED_TOKEN_SHA256");
    if (value) {
        config->auth_revoked_token_sha256 = value;
    }
    config->auth_clock_skew_seconds = room_service_env_int(
        "TURBO_ROOM_SERVICE_AUTH_CLOCK_SKEW_SECONDS",
        config->auth_clock_skew_seconds);
    config->auth_max_ttl_seconds = room_service_env_int(
        "TURBO_ROOM_SERVICE_AUTH_MAX_TTL_SECONDS",
        config->auth_max_ttl_seconds);
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_NODES");
    if (value) {
        config->sfu_nodes = value;
    }
    value = room_service_env_value(
        "TURBO_ROOM_SERVICE_SFU_REVOCATION_SERVER_NAMES");
    if (value) {
        config->sfu_revocation_server_names = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_CONTROL_TOKEN");
    if (value) {
        config->sfu_control_token = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_CA_FILE");
    if (value) {
        config->sfu_ca_file = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_AUTH_ISSUER");
    if (value) {
        config->sfu_auth_issuer = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_AUTH_KEY_ID");
    if (value) {
        config->sfu_auth_key_id = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_SFU_AUTH_SECRET");
    if (value) {
        config->sfu_auth_secret = value;
    }
    config->sfu_auth_ttl_seconds = room_service_env_int(
        "TURBO_ROOM_SERVICE_SFU_AUTH_TTL_SECONDS",
        config->sfu_auth_ttl_seconds);
    config->sfu_revocation_timeout_ms = room_service_env_int(
        "TURBO_ROOM_SERVICE_SFU_REVOCATION_TIMEOUT_MS",
        config->sfu_revocation_timeout_ms);
    config->sfu_revocation_max_attempts = room_service_env_int(
        "TURBO_ROOM_SERVICE_SFU_REVOCATION_MAX_ATTEMPTS",
        config->sfu_revocation_max_attempts);
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_BIND_HOST");
    if (value) {
        config->control_ws_bind_host = value;
    }
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_PATH");
    if (value) config->control_ws_path = value;
    config->control_ws_bind_port = room_service_env_int(
        "TURBO_ROOM_SERVICE_CONTROL_BIND_PORT", config->control_ws_bind_port);
    config->control_ws_worker_heartbeat_ms = room_service_env_int(
        "TURBO_ROOM_SERVICE_CONTROL_WORKER_HEARTBEAT_MS",
        config->control_ws_worker_heartbeat_ms);
    config->control_ws_worker_lease_ms = room_service_env_int(
        "TURBO_ROOM_SERVICE_CONTROL_WORKER_LEASE_MS",
        config->control_ws_worker_lease_ms);
    config->control_ws_dispatch_deadline_ms = room_service_env_int(
        "TURBO_ROOM_SERVICE_CONTROL_DISPATCH_DEADLINE_MS",
        config->control_ws_dispatch_deadline_ms);
    config->control_ws_dialog_capacity = room_service_env_int(
        "TURBO_ROOM_SERVICE_CONTROL_DIALOG_CAPACITY",
        config->control_ws_dialog_capacity);
    config->control_ws_use_tls = room_service_env_bool(
        "TURBO_ROOM_SERVICE_CONTROL_USE_TLS", config->control_ws_use_tls);
    config->control_ws_allow_insecure_loopback = room_service_env_bool(
        "TURBO_ROOM_SERVICE_CONTROL_ALLOW_INSECURE_LOOPBACK",
        config->control_ws_allow_insecure_loopback);
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_CA_FILE");
    if (value) config->control_ws_ca_file = value;
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_CERT_FILE");
    if (value) config->control_ws_cert_file = value;
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_KEY_FILE");
    if (value) config->control_ws_key_file = value;
    value = room_service_env_value("TURBO_ROOM_SERVICE_CONTROL_KEY_PASSWORD");
    if (value) config->control_ws_key_password = value;
}

void room_service_app_config_cleanup(room_service_app_config_t *config) {
    if (!config) {
        return;
    }
    rtc_app_config_storage_destroy(
        (rtc_app_config_storage_t *)config->private_data);
    config->private_data = NULL;
}

int room_service_app_config_validate(const room_service_app_config_t *config) {
    static const char *const log_levels[] = {
        "trace", "debug", "info", "warn", "error"
    };

    if (!config || !config->bind_host || config->bind_host[0] == '\0' ||
        !config->node_id || config->node_id[0] == '\0' ||
        !config->log_level || config->log_level[0] == '\0') {
        return -1;
    }
    if (config->ccxml_room_id || config->ccxml_admission_file ||
        config->ccxml_voice_dialog_file || config->ccxml_prompt_worker_tenant ||
        config->ccxml_route_count || config->ccxml_queue_prompt ||
        config->ccxml_customer_file || config->ccxml_cdr_file) {
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
        if (!turbo_media_path_id_valid(config->ccxml_room_id, TURBO_ROOM_ID_MAX) ||
            !config->ccxml_admission_file || !config->ccxml_admission_file[0] ||
            (config->ccxml_voice_dialog_file && !config->ccxml_voice_dialog_file[0])) {
            return -1;
        }
        if ((config->ccxml_customer_file || config->ccxml_cdr_file) &&
            (!config->ccxml_route_count || !config->ccxml_customer_file || !*config->ccxml_customer_file ||
             !config->ccxml_cdr_file || !*config->ccxml_cdr_file ||
             !strcmp(config->ccxml_customer_file, config->ccxml_cdr_file))) return -1;
        if (config->ccxml_queue_prompt &&
            (!config->ccxml_route_count || room_prompt_wav(config->ccxml_queue_prompt,
                strlen(config->ccxml_queue_prompt), NULL, 0))) return -1;
        if (config->ccxml_route_count < 0 || config->ccxml_route_count > ROOM_SERVICE_MAX_CCXML_ROUTES)
            return -1;
        if (config->ccxml_route_count && (!config->ccxml_prompt_worker_tenant ||
            !config->auth_active_secret || !config->auth_active_secret[0])) return -1;
        for (int i = 0; i < config->ccxml_route_count; ++i) {
            const room_service_ccxml_route_t *route = &config->ccxml_routes[i];
            if (route->exit_code <= 0 || route->priority < 0 ||
                !turbo_media_path_id_valid(route->queue, TURBO_CALL_CENTER_QUEUE_ID_MAX) ||
                !turbo_media_path_id_valid(route->skill, TURBO_CALL_CENTER_QUEUE_ID_MAX) ||
                strchr(route->skill, '~')) return -1;
            for (int j = 0; j < i; ++j) {
                if (route->exit_code == config->ccxml_routes[j].exit_code ||
                    !strcmp(route->queue, config->ccxml_routes[j].queue)) return -1;
            }
        }
        if (config->ccxml_prompt_worker_tenant &&
            (!turbo_media_path_id_valid(config->ccxml_prompt_worker_tenant, TURBO_PARTICIPANT_ID_MAX) ||
             !config->ccxml_voice_dialog_file || config->control_ws_bind_port <= 0 ||
             !config->control_ws_use_tls || !config->sfu_auth_secret ||
             !config->sfu_auth_secret[0] || config->sfu_auth_ttl_seconds < 30)) {
            return -1;
        }
#else
        return -1;
#endif
    }
    if (config->bind_port < 1 || config->bind_port > 65535 ||
        config->max_rooms <= 0 ||
        config->control_ws_bind_port < 0 || config->control_ws_bind_port > 65535 ||
        config->control_ws_worker_heartbeat_ms <= 0 ||
        config->control_ws_worker_lease_ms < config->control_ws_worker_heartbeat_ms ||
        config->control_ws_worker_heartbeat_ms > INT_MAX / 3 ||
        config->control_ws_worker_lease_ms <
            config->control_ws_worker_heartbeat_ms * 3 ||
        config->control_ws_dispatch_deadline_ms <= 0 ||
        config->control_ws_dispatch_deadline_ms >= config->control_ws_worker_lease_ms ||
        config->control_ws_dialog_capacity < 1 ||
        config->control_ws_dialog_capacity > 65536 ||
        (config->control_ws_bind_port > 0 &&
         (!config->control_ws_bind_host || config->control_ws_bind_host[0] == 0 ||
          !config->control_ws_path || config->control_ws_path[0] != '/')) ||
        (config->control_ws_use_tls != 0 && config->control_ws_use_tls != 1) ||
        (config->control_ws_allow_insecure_loopback != 0 &&
         config->control_ws_allow_insecure_loopback != 1)) {
        return -1;
    }
    if ((config->auto_create_rooms != 0 && config->auto_create_rooms != 1) ||
        (config->dry_run != 0 && config->dry_run != 1) ||
        (config->use_tls != 0 && config->use_tls != 1) ||
        !rtc_app_config_string_in_set(
            config->log_level, log_levels,
            sizeof(log_levels) / sizeof(log_levels[0]))) {
        return -1;
    }
    if ((config->control_token && config->control_token[0] == '\0') ||
        (config->sfu_control_url && config->sfu_control_url[0] == '\0') ||
        (config->sfu_nodes && config->sfu_nodes[0] == '\0') ||
        (config->sfu_revocation_server_names &&
         config->sfu_revocation_server_names[0] == '\0') ||
        (config->sfu_control_token && config->sfu_control_token[0] == '\0') ||
        (config->sfu_ca_file && config->sfu_ca_file[0] == '\0')) {
        return -1;
    }
    {
        turbo_media_auth_config_t auth_config = {
            .issuer = config->auth_issuer,
            .active_key_id = config->auth_active_key_id,
            .active_secret = config->auth_active_secret,
            .previous_key_id = config->auth_previous_key_id,
            .previous_secret = config->auth_previous_secret,
            .revoked_token_sha256 = config->auth_revoked_token_sha256,
            .clock_skew_seconds = config->auth_clock_skew_seconds,
            .max_ttl_seconds = config->auth_max_ttl_seconds
        };
        int any_signed_auth =
            (config->auth_active_key_id &&
             config->auth_active_key_id[0] != '\0') ||
            (config->auth_active_secret &&
             config->auth_active_secret[0] != '\0') ||
            (config->auth_previous_key_id &&
             config->auth_previous_key_id[0] != '\0') ||
            (config->auth_previous_secret &&
             config->auth_previous_secret[0] != '\0') ||
            (config->auth_revoked_token_sha256 &&
             config->auth_revoked_token_sha256[0] != '\0');

        if ((any_signed_auth &&
             turbo_media_auth_config_validate(&auth_config) != 0) ||
            (!any_signed_auth &&
             (!config->auth_issuer || config->auth_issuer[0] == '\0' ||
              config->auth_clock_skew_seconds < 0 ||
              config->auth_max_ttl_seconds < 1))) {
            return -1;
        }
    }
    {
        turbo_media_auth_config_t sfu_auth_config = {
            .issuer = config->sfu_auth_issuer,
            .active_key_id = config->sfu_auth_key_id,
            .active_secret = config->sfu_auth_secret,
            .clock_skew_seconds = 0,
            .max_ttl_seconds = config->sfu_auth_ttl_seconds
        };
        int any_sfu_signed_auth =
            (config->sfu_auth_key_id &&
             config->sfu_auth_key_id[0] != '\0') ||
            (config->sfu_auth_secret &&
             config->sfu_auth_secret[0] != '\0');

        if ((any_sfu_signed_auth &&
             turbo_media_auth_config_validate(&sfu_auth_config) != 0) ||
            (!any_sfu_signed_auth &&
             (!config->sfu_auth_issuer ||
              config->sfu_auth_issuer[0] == '\0' ||
              config->sfu_auth_ttl_seconds < 1))) {
            return -1;
        }
    }
    if (config->use_tls &&
        (!config->tls_cert_file || config->tls_cert_file[0] == '\0' ||
         !config->tls_key_file || config->tls_key_file[0] == '\0')) {
        return -1;
    }
    if (!room_service_sfu_nodes_syntax_valid(config->sfu_nodes) ||
        !room_service_sfu_nodes_syntax_valid(
            config->sfu_revocation_server_names) ||
        config->sfu_revocation_timeout_ms < 1 ||
        config->sfu_revocation_timeout_ms > 30000 ||
        config->sfu_revocation_max_attempts < 1 ||
        config->sfu_revocation_max_attempts >
            (int)TURBO_MEDIA_REVOCATION_FANOUT_MAX_ATTEMPTS) {
        return -1;
    }
    if (config->sfu_revocation_server_names &&
        (!config->sfu_nodes || !config->sfu_ca_file ||
         !config->sfu_auth_key_id || !config->sfu_auth_secret ||
         (int64_t)config->sfu_auth_ttl_seconds * INT64_C(1000) <=
             (int64_t)config->sfu_revocation_timeout_ms)) {
        return -1;
    }
    if (config->control_ws_bind_port > 0) {
        if (config->control_ws_use_tls) {
            if (config->control_ws_allow_insecure_loopback || !config->control_ws_ca_file ||
                !config->control_ws_ca_file[0] || !config->control_ws_cert_file ||
                !config->control_ws_cert_file[0] || !config->control_ws_key_file ||
                !config->control_ws_key_file[0] ||
                !room_service_control_identities_valid(config)) {
                return -1;
            }
        } else if (!config->control_ws_allow_insecure_loopback ||
                   !room_service_is_loopback(config->control_ws_bind_host)) {
            return -1;
        }
    }
    return 0;
}

void room_service_app_config_print(const room_service_app_config_t *config) {
    if (!config) {
        return;
    }

    printf("Room Service Configuration\n");
    printf("  bind: %s:%d\n", config->bind_host, config->bind_port);
    printf("  TLS: %s\n", config->use_tls ? "enabled" : "disabled");
    printf("  node_id: %s\n", config->node_id);
    printf("  control_auth: %s\n",
           ((config->control_token && config->control_token[0]) ||
            (config->auth_active_secret && config->auth_active_secret[0]))
               ? "enabled"
               : "disabled");
    printf("  sfu_control_url: %s\n",
           config->sfu_control_url ? "configured" : "disabled");
    printf("  sfu_nodes: %s\n", config->sfu_nodes ? "configured" : "none");
    printf("  sfu_control_auth: %s\n",
           (config->sfu_auth_secret && config->sfu_auth_secret[0])
               ? "scoped signed token"
               : ((config->sfu_control_token && config->sfu_control_token[0])
                      ? "static token"
                      : "disabled"));
    printf("  sfu_private_ca: %s\n",
           config->sfu_ca_file ? "configured" : "system trust");
    printf("  max_rooms: %d\n", config->max_rooms);
    printf("  auto_create_rooms: %s\n", config->auto_create_rooms ? "true" : "false");
    printf("  dry_run: %s\n", config->dry_run ? "true" : "false");
    printf("  log_level: %s\n", config->log_level);
    printf("  control_ws_bridge: %s (server %s:%d)\n",
           config->control_ws_bind_port > 0 ? "enabled" : "disabled",
           config->control_ws_bind_host ? config->control_ws_bind_host : "127.0.0.1",
           config->control_ws_bind_port);
    printf("  control_ws_worker_timing: heartbeat=%dms lease=%dms dispatch=%dms dialogs=%d\n",
           config->control_ws_worker_heartbeat_ms, config->control_ws_worker_lease_ms,
           config->control_ws_dispatch_deadline_ms, config->control_ws_dialog_capacity);
    printf("  control_ws_security: %s identities=%d\n",
           config->control_ws_use_tls ? "mTLS" :
           (config->control_ws_allow_insecure_loopback ? "trusted-loopback" :
                                                  "disabled"),
           config->control_ws_worker_identity_count);
}
