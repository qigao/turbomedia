#include "room_service/server.h"
#include "room_service/http_api.h"
#include "turbo_transport.h"
#include "turbo_media_auth.h"
#include "turbo_media_revocation_https.h"
#include "room_service_call_media.h"
#include "room_service_queue.h"
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#include "turbo_media_call_grant.h"
#include <core/fmt.h>
#endif
#include <json_parser.h>
#include "turbo_room_service.h"
#include "threads/threads.h"
#include <core/platform.h>
#include "core/tlog.h"
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
#include "ivr_certificate_identity.h"
#include "ivr_control_adapter.h"
#include "room_service_media.h"
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <stdatomic.h>
#include <time.h>

#define ROOM_SERVICE_IVR_WORKER_CAPACITY 64u
#define ROOM_SERVICE_RECONCILE_INVENTORY_PAGE_SIZE 32u
#define ROOM_SERVICE_IVR_RECONCILE_POLL_NS UINT64_C(50000000)
#define ROOM_SERVICE_IVR_RECONCILE_QUERY_TIMEOUT_MS UINT64_C(2000)
#define ROOM_SERVICE_IVR_RECONCILE_RETRY_MS UINT64_C(200)
#define ROOM_SERVICE_IVR_RECONCILE_ORPHAN_CLOSE_TIMEOUT_MS UINT64_C(5000)

#ifdef _WIN32
#include <windows.h>
static void room_service_sleep_ms(unsigned int ms) { Sleep(ms); }
#else
#include <unistd.h>
static void room_service_sleep_ms(unsigned int ms) { usleep(ms * 1000); }
#endif

enum { ROOM_SERVICE_SFU_HTTP_CLIENT_CAPACITY = 64 };

typedef struct room_service_sfu_http_client_owner_s {
    turbo_transport_t *client;
    int reserved;
    int releasing;
} room_service_sfu_http_client_owner_t;

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
typedef struct room_service_ivr_reconcile_slot_s {
    int active;
    char worker_id[128];
    char instance_id[128];
    uint64_t epoch;
    uint64_t expected_revision;
    uint32_t next_cursor;
    uint64_t last_query_ms;
    int query_in_flight;
    int saw_final_page;
} room_service_ivr_reconcile_slot_t;
#endif

struct room_service_app_server_s {
    room_service_app_config_t config;
    turbo_room_service_t *service;
    room_service_http_api_t *http_api;
    struct room_service_sfu_node_entry_s *sfu_nodes;
    int sfu_node_count;
    int sfu_node_capacity;
    int next_sfu_node_index;
    uint64_t sfu_membership_version;
    sync_mutex_t revocation_mutex;
    turbo_media_revocation_https_t *revocation_https;
    turbo_media_revocation_fanout_t *revocation_fanout;
    uint64_t revocation_membership_version;
    char *revocation_ephemeral_token;
    room_service_room_sync_diagnostic_t *room_sync_diagnostics;
    int room_sync_diagnostic_count;
    int room_sync_diagnostic_capacity;
    room_service_call_center_event_t *call_center_events;
    int call_center_event_count;
    int call_center_event_capacity;
    room_service_conference_policy_t *conference_policies;
    int conference_policy_count;
    int conference_policy_capacity;
    int64_t room_sync_sequence;
    int64_t call_center_event_sequence;
    int64_t conference_policy_sequence;
    sync_mutex_t mutex;
    room_service_sfu_http_client_owner_t
        sfu_http_clients[ROOM_SERVICE_SFU_HTTP_CLIENT_CAPACITY];
    atomic_int running;
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    ivr_control_adapter_t *ivr_control; /* NULL only when the IVR feature is disabled */
    ivr_certificate_identity_t *ivr_control_identity;
    sync_mutex_t ivr_reconcile_mutex;
    sync_cond_t ivr_reconcile_cond;
    int ivr_reconcile_sync_initialized;
    sync_thread_t ivr_reconcile_thread;
    atomic_int ivr_reconcile_running;
    int ivr_reconcile_thread_started;
    uint64_t ivr_reconcile_message_seq;
    room_service_ivr_reconcile_slot_t
        ivr_reconcile_slots[ROOM_SERVICE_IVR_WORKER_CAPACITY];
#endif
};


typedef struct {
    char subscriber_participant_id[TURBO_PARTICIPANT_ID_MAX];
    char track_id[TURBO_TRACK_ID_MAX];
    int enabled;
    int priority;
    turbo_room_video_layer_t preferred_layer;
    turbo_room_video_layer_t target_layer;
    int muted;
    char policy_source[TURBO_POLICY_SOURCE_MAX];
} room_service_policy_subscription_t;

#define ROOM_SERVICE_LAYOUT_MODE_SPEAKER "speaker"
#define ROOM_SERVICE_LAYOUT_MODE_GRID "grid"
#define ROOM_SERVICE_POLICY_SOURCE_PREFIX "conference_policy"
#define ROOM_SERVICE_POLICY_SOURCE_AUDIO "conference_policy_audio"
#define ROOM_SERVICE_POLICY_SOURCE_SCREEN "conference_policy_screen"
#define ROOM_SERVICE_POLICY_SOURCE_PIN "conference_policy_pin"
#define ROOM_SERVICE_POLICY_SOURCE_ACTIVE "conference_policy_active"
#define ROOM_SERVICE_POLICY_SOURCE_CAMERA "conference_policy_camera"
#define ROOM_SERVICE_CALL_CENTER_POLICY_SOURCE_PREFIX "call_center"
#define ROOM_SERVICE_MAX_CALL_CENTER_EVENTS 512
#define ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX 256
#define ROOM_SERVICE_SFU_SECURITY_SERVER_NAME_MAX \
    TURBO_MEDIA_REVOCATION_HTTPS_TLS_NAME_BYTES
#define ROOM_SERVICE_SECURITY_CONTROL_AUDIENCE \
    "turbomedia-security-control"
#define ROOM_SERVICE_SECURITY_REVOCATION_SCOPE \
    "security.revocation.write"
#define ROOM_SERVICE_SFU_CONTROL_AUDIENCE "turbomedia-sfu-control"
#define ROOM_SERVICE_SFU_SCOPE_CONTROL_WRITE "sfu.control.write"
#define ROOM_SERVICE_SFU_SCOPE_CONTROL_DANGEROUS "sfu.control.dangerous"

typedef struct room_service_sfu_node_entry_s {
    char node_id[TURBO_NODE_ID_MAX];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    char security_server_name[ROOM_SERVICE_SFU_SECURITY_SERVER_NAME_MAX];
} room_service_sfu_node_entry_t;

static const char *room_service_json_string_field(
    const json_value_t *obj, const char *key);

static void room_service_copy_string(char *dest, size_t dest_size, const char *src) {
    if (!dest || dest_size == 0) {
        return;
    }

    if (!src) {
        dest[0] = '\0';
        return;
    }

    strncpy(dest, src, dest_size - 1);
    dest[dest_size - 1] = '\0';
}

static int room_service_escape_json_string(const char *src, char *dest,
                                           size_t dest_size) {
    size_t j = 0;

    if (!dest || dest_size == 0) {
        return -1;
    }
    if (!src) {
        dest[0] = '\0';
        return 0;
    }

    for (size_t i = 0; src[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\"' || c == '\\' || c == '\b' || c == '\f' ||
            c == '\n' || c == '\r' || c == '\t') {
            if (j + 2 >= dest_size) {
                dest[0] = '\0';
                return -1;
            }
            dest[j++] = '\\';
            switch (c) {
                case '\"': dest[j++] = '\"'; break;
                case '\\': dest[j++] = '\\'; break;
                case '\b': dest[j++] = 'b'; break;
                case '\f': dest[j++] = 'f'; break;
                case '\n': dest[j++] = 'n'; break;
                case '\r': dest[j++] = 'r'; break;
                case '\t': dest[j++] = 't'; break;
                default: break;
            }
        } else if (c < 0x20u) {
            int n;
            if (j + 6 >= dest_size) {
                dest[0] = '\0';
                return -1;
            }
            n = snprintf(dest + j, dest_size - j, "\\u%04x", (unsigned)c);
            if (n != 6) {
                dest[0] = '\0';
                return -1;
            }
            j += 6u;
        } else {
            if (j + 1 >= dest_size) {
                dest[0] = '\0';
                return -1;
            }
            dest[j++] = (char)c;
        }
    }

    dest[j] = '\0';
    return 0;
}

static int room_service_ensure_capacity(void **items, int *capacity, size_t item_size,
                                        int count_needed) {
    void *new_items;
    int new_capacity;

    if (!items || !capacity || item_size == 0 || count_needed <= *capacity) {
        return 0;
    }

    new_capacity = (*capacity > 0) ? *capacity : 4;
    while (new_capacity < count_needed) {
        new_capacity *= 2;
    }

    new_items = realloc(*items, item_size * (size_t)new_capacity);
    if (!new_items) {
        return -1;
    }

    *items = new_items;
    *capacity = new_capacity;
    return 0;
}

static int room_service_policy_has_managed_source(const char *policy_source) {
    size_t prefix_len = strlen(ROOM_SERVICE_POLICY_SOURCE_PREFIX);

    return policy_source &&
           strncmp(policy_source, ROOM_SERVICE_POLICY_SOURCE_PREFIX, prefix_len) == 0;
}

static int room_service_policy_has_call_center_source(const char *policy_source) {
    size_t prefix_len = strlen(ROOM_SERVICE_CALL_CENTER_POLICY_SOURCE_PREFIX);

    return policy_source &&
           strncmp(policy_source, ROOM_SERVICE_CALL_CENTER_POLICY_SOURCE_PREFIX,
                   prefix_len) == 0;
}

static int room_service_layout_mode_is_valid(const char *layout_mode) {
    return layout_mode &&
           (strcmp(layout_mode, ROOM_SERVICE_LAYOUT_MODE_SPEAKER) == 0 ||
            strcmp(layout_mode, ROOM_SERVICE_LAYOUT_MODE_GRID) == 0);
}

static const char *room_service_normalize_layout_mode(const char *layout_mode) {
    if (!room_service_layout_mode_is_valid(layout_mode)) {
        return ROOM_SERVICE_LAYOUT_MODE_SPEAKER;
    }

    return layout_mode;
}

static turbo_room_layout_mode_t room_service_layout_mode_to_core(
    const char *layout_mode) {
    if (layout_mode && strcmp(layout_mode, ROOM_SERVICE_LAYOUT_MODE_GRID) == 0) {
        return TURBO_ROOM_LAYOUT_GRID;
    }

    return TURBO_ROOM_LAYOUT_SPEAKER;
}

static room_service_conference_policy_t *room_service_find_conference_policy(
    room_service_app_server_t *server, const char *room_id) {
    int i;

    if (!server || !room_id) {
        return NULL;
    }

    for (i = 0; i < server->conference_policy_count; ++i) {
        if (strcmp(server->conference_policies[i].room_id, room_id) == 0) {
            return &server->conference_policies[i];
        }
    }

    return NULL;
}

static int room_service_room_exists(room_service_app_server_t *server, const char *room_id) {
    turbo_room_summary_t summary;

    if (!server || !server->service || !room_id) {
        return 0;
    }

    return turbo_room_service_get_room_summary(server->service, room_id, &summary) == 0;
}

static int room_service_participant_exists(room_service_app_server_t *server,
                                           const char *room_id,
                                           const char *participant_id) {
    turbo_room_participant_summary_t summary;

    if (!server || !server->service || !room_id || !participant_id || !participant_id[0]) {
        return 0;
    }

    return turbo_room_service_get_participant_summary(server->service, room_id, participant_id,
                                                      &summary) == 0;
}

static room_service_conference_policy_t *room_service_get_or_create_conference_policy_locked(
    room_service_app_server_t *server, const char *room_id) {
    room_service_conference_policy_t *policy;

    if (!server || !room_id) {
        return NULL;
    }

    policy = room_service_find_conference_policy(server, room_id);
    if (policy) {
        return policy;
    }

    if (room_service_ensure_capacity((void **)&server->conference_policies,
                                     &server->conference_policy_capacity,
                                     sizeof(*server->conference_policies),
                                     server->conference_policy_count + 1) != 0) {
        return NULL;
    }

    policy = &server->conference_policies[server->conference_policy_count++];
    memset(policy, 0, sizeof(*policy));
    policy->available = 1;
    room_service_copy_string(policy->room_id, sizeof(policy->room_id), room_id);
    room_service_copy_string(policy->layout_mode, sizeof(policy->layout_mode),
                             ROOM_SERVICE_LAYOUT_MODE_SPEAKER);
    policy->supervisor_mode = TURBO_CALL_CENTER_SUPERVISOR_NONE;
    return policy;
}

static int room_service_fill_conference_policy(room_service_app_server_t *server,
                                               const char *room_id,
                                               room_service_conference_policy_t *out_policy) {
    room_service_conference_policy_t *policy;
    int rc = 0;

    if (!server || !room_id || !out_policy || !room_service_room_exists(server, room_id)) {
        return -1;
    }

    memset(out_policy, 0, sizeof(*out_policy));
    sync_mutex_lock(&server->mutex);
    policy = room_service_find_conference_policy(server, room_id);
    if (policy) {
        *out_policy = *policy;
        goto out;
    }

    out_policy->available = 1;
    room_service_copy_string(out_policy->room_id, sizeof(out_policy->room_id), room_id);
    room_service_copy_string(out_policy->layout_mode, sizeof(out_policy->layout_mode),
                             ROOM_SERVICE_LAYOUT_MODE_SPEAKER);
    out_policy->supervisor_mode = TURBO_CALL_CENTER_SUPERVISOR_NONE;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

static void room_service_capture_policy_warning(
    room_service_conference_policy_apply_result_t *result, const char *warning_code,
    const char *warning_message) {
    if (!result || result->had_warning || !warning_code || !warning_message) {
        return;
    }

    result->had_warning = 1;
    room_service_copy_string(result->warning_code, sizeof(result->warning_code),
                             warning_code);
    room_service_copy_string(result->warning_message, sizeof(result->warning_message),
                             warning_message);
}

static turbo_room_video_layer_t room_service_primary_camera_layer(
    const room_service_conference_policy_t *policy) {
    if (policy && strcmp(policy->layout_mode, ROOM_SERVICE_LAYOUT_MODE_GRID) == 0) {
        return TURBO_ROOM_VIDEO_LAYER_MEDIUM;
    }

    return TURBO_ROOM_VIDEO_LAYER_HIGH;
}

static void room_service_build_policy_subscription(
    const room_service_conference_policy_t *policy,
    const turbo_room_track_summary_t *track_summary, const char *subscriber_participant_id,
    room_service_policy_subscription_t *subscription) {
    int is_screen;
    int is_pinned_owner;
    int is_active_owner;
    turbo_room_video_layer_t primary_camera_layer;

    if (!policy || !track_summary || !subscriber_participant_id || !subscription) {
        return;
    }

    memset(subscription, 0, sizeof(*subscription));
    room_service_copy_string(subscription->subscriber_participant_id,
                             sizeof(subscription->subscriber_participant_id),
                             subscriber_participant_id);
    room_service_copy_string(subscription->track_id, sizeof(subscription->track_id),
                             track_summary->track_id);
    subscription->enabled = 1;

    if (track_summary->kind == TURBO_ROOM_TRACK_AUDIO) {
        subscription->priority = 400;
        subscription->preferred_layer = TURBO_ROOM_VIDEO_LAYER_LOW;
        subscription->target_layer = TURBO_ROOM_VIDEO_LAYER_LOW;
        room_service_copy_string(subscription->policy_source,
                                 sizeof(subscription->policy_source),
                                 ROOM_SERVICE_POLICY_SOURCE_AUDIO);
        return;
    }

    primary_camera_layer = room_service_primary_camera_layer(policy);
    is_screen = track_summary->source == TURBO_ROOM_SOURCE_SCREEN;
    is_pinned_owner =
        policy->pinned_participant_id[0] != '\0' &&
        strcmp(track_summary->owner_participant_id,
               policy->pinned_participant_id) == 0;
    is_active_owner =
        policy->active_speaker_participant_id[0] != '\0' &&
        strcmp(track_summary->owner_participant_id,
               policy->active_speaker_participant_id) == 0;

    if (is_screen) {
        subscription->priority = 300;
        subscription->preferred_layer = TURBO_ROOM_VIDEO_LAYER_HIGH;
        subscription->target_layer = TURBO_ROOM_VIDEO_LAYER_HIGH;
        room_service_copy_string(subscription->policy_source,
                                 sizeof(subscription->policy_source),
                                 ROOM_SERVICE_POLICY_SOURCE_SCREEN);
        return;
    }

    if (is_pinned_owner) {
        subscription->priority = 250;
        subscription->preferred_layer = primary_camera_layer;
        subscription->target_layer = primary_camera_layer;
        room_service_copy_string(subscription->policy_source,
                                 sizeof(subscription->policy_source),
                                 ROOM_SERVICE_POLICY_SOURCE_PIN);
        return;
    }

    if (!policy->pinned_participant_id[0] && is_active_owner) {
        subscription->priority = 200;
        subscription->preferred_layer = primary_camera_layer;
        subscription->target_layer = primary_camera_layer;
        room_service_copy_string(subscription->policy_source,
                                 sizeof(subscription->policy_source),
                                 ROOM_SERVICE_POLICY_SOURCE_ACTIVE);
        return;
    }

    subscription->priority = 100;
    subscription->preferred_layer = TURBO_ROOM_VIDEO_LAYER_LOW;
    subscription->target_layer = TURBO_ROOM_VIDEO_LAYER_LOW;
    room_service_copy_string(subscription->policy_source,
                             sizeof(subscription->policy_source),
                             ROOM_SERVICE_POLICY_SOURCE_CAMERA);
}

static int room_service_desired_subscription_matches(
    const turbo_room_subscription_summary_t *summary,
    const room_service_policy_subscription_t *desired) {
    return summary && desired &&
           strcmp(summary->subscriber_participant_id,
                  desired->subscriber_participant_id) == 0 &&
           strcmp(summary->track_id, desired->track_id) == 0 &&
           summary->enabled == desired->enabled &&
           summary->priority == desired->priority &&
           summary->preferred_layer == desired->preferred_layer &&
           summary->target_layer == desired->target_layer &&
           summary->muted == desired->muted &&
           strcmp(summary->policy_source, desired->policy_source) == 0;
}

static int room_service_policy_has_desired_subscription(
    const room_service_policy_subscription_t *subscriptions, int subscription_count,
    const char *subscriber_participant_id, const char *track_id) {
    int i;

    if (!subscriptions || subscription_count <= 0 || !subscriber_participant_id || !track_id) {
        return 0;
    }

    for (i = 0; i < subscription_count; ++i) {
        if (strcmp(subscriptions[i].subscriber_participant_id,
                   subscriber_participant_id) == 0 &&
            strcmp(subscriptions[i].track_id, track_id) == 0) {
            return 1;
        }
    }

    return 0;
}

static int room_service_capture_policy_subscriptions(
    turbo_room_service_t *service, const char *room_id,
    int (*source_filter)(const char *policy_source),
    room_service_policy_subscription_t **out_subscriptions, int *out_count) {
    turbo_room_summary_t room_summary;
    room_service_policy_subscription_t *subscriptions = NULL;
    int count = 0;
    int capacity = 0;
    int i;

    if (out_subscriptions) {
        *out_subscriptions = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!service || !room_id || !source_filter || !out_subscriptions || !out_count ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0) {
        return -1;
    }

    for (i = 0; i < room_summary.subscription_count; ++i) {
        turbo_room_subscription_summary_t summary;

        if (turbo_room_service_get_subscription_summary_at(service, room_id, i,
                                                           &summary) != 0) {
            free(subscriptions);
            return -1;
        }
        if (!source_filter(summary.policy_source)) {
            continue;
        }

        if (room_service_ensure_capacity((void **)&subscriptions, &capacity,
                                         sizeof(*subscriptions), count + 1) != 0) {
            free(subscriptions);
            return -1;
        }

        memset(&subscriptions[count], 0, sizeof(subscriptions[count]));
        room_service_copy_string(subscriptions[count].subscriber_participant_id,
                                 sizeof(subscriptions[count].subscriber_participant_id),
                                 summary.subscriber_participant_id);
        room_service_copy_string(subscriptions[count].track_id,
                                 sizeof(subscriptions[count].track_id),
                                 summary.track_id);
        subscriptions[count].enabled = summary.enabled;
        subscriptions[count].priority = summary.priority;
        subscriptions[count].preferred_layer = summary.preferred_layer;
        subscriptions[count].target_layer = summary.target_layer;
        subscriptions[count].muted = summary.muted;
        room_service_copy_string(subscriptions[count].policy_source,
                                 sizeof(subscriptions[count].policy_source),
                                 summary.policy_source);
        count++;
    }

    *out_subscriptions = subscriptions;
    *out_count = count;
    return 0;
}

static room_service_room_sync_diagnostic_t *room_service_find_room_sync_diagnostic(
    room_service_app_server_t *server, const char *room_id) {
    int i;

    if (!server || !room_id) {
        return NULL;
    }

    for (i = 0; i < server->room_sync_diagnostic_count; ++i) {
        if (strcmp(server->room_sync_diagnostics[i].room_id, room_id) == 0) {
            return &server->room_sync_diagnostics[i];
        }
    }

    return NULL;
}

static void room_service_prune_call_center_events_locked(
    room_service_app_server_t *server) {
    int excess;

    if (!server || server->call_center_event_count <= ROOM_SERVICE_MAX_CALL_CENTER_EVENTS) {
        return;
    }

    excess = server->call_center_event_count - ROOM_SERVICE_MAX_CALL_CENTER_EVENTS;
    memmove(server->call_center_events,
            server->call_center_events + excess,
            sizeof(*server->call_center_events) *
                (size_t)(server->call_center_event_count - excess));
    server->call_center_event_count -= excess;
}

static char *room_service_trim_token(char *value) {
    char *end;

    if (!value) {
        return NULL;
    }
    while (*value && isspace((unsigned char)*value)) {
        value++;
    }
    end = value + strlen(value);
    while (end > value && isspace((unsigned char)*(end - 1))) {
        end--;
    }
    *end = '\0';
    return value;
}

static room_service_sfu_node_entry_t *room_service_find_sfu_node_locked(
    room_service_app_server_t *server, const char *node_id) {
    int i;

    if (!server || !node_id || node_id[0] == '\0') {
        return NULL;
    }

    for (i = 0; i < server->sfu_node_count; ++i) {
        if (strcmp(server->sfu_nodes[i].node_id, node_id) == 0) {
            return &server->sfu_nodes[i];
        }
    }

    return NULL;
}

static int room_service_bump_sfu_membership_version_locked(
    room_service_app_server_t *server) {
    if (!server || server->sfu_membership_version == UINT64_MAX) {
        return -1;
    }
    server->sfu_membership_version++;
    return 0;
}

static int room_service_security_target_url_valid(
    const char *control_url) {
    turbo_transport_config_t parsed = {0};
    int valid;

    if (!control_url ||
        turbo_transport_parse_url(control_url, &parsed) != 0) {
        return 0;
    }
    valid = parsed.type == TURBO_TRANSPORT_HTTP && parsed.use_tls &&
            parsed.host && parsed.host[0] != '\0' &&
            (!parsed.path || strcmp(parsed.path, "/") == 0);
    free((void *)parsed.host);
    free((void *)parsed.path);
    return valid;
}

static int room_service_register_sfu_node_internal(
    room_service_app_server_t *server, const char *node_id,
    const char *control_url, const char *control_token,
    const char *security_server_name, int update_security_name) {
    room_service_sfu_node_entry_t *entry;
    int is_new;
    int target_changed;

    if (!server || !node_id || node_id[0] == '\0' || !control_url ||
        control_url[0] == '\0' ||
        strlen(node_id) >= TURBO_NODE_ID_MAX ||
        strlen(control_url) >= ROOM_SERVICE_SFU_CONTROL_URL_MAX ||
        (control_token &&
         strlen(control_token) >= ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX) ||
        (update_security_name &&
         (!security_server_name || security_server_name[0] == '\0' ||
          strlen(security_server_name) >=
              ROOM_SERVICE_SFU_SECURITY_SERVER_NAME_MAX ||
          !room_service_security_target_url_valid(control_url)))) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    entry = room_service_find_sfu_node_locked(server, node_id);
    is_new = entry == NULL;
    target_changed =
        is_new ||
        strcmp(entry->control_url, control_url) != 0 ||
        (update_security_name &&
         strcmp(entry->security_server_name, security_server_name) != 0);
    if (target_changed &&
        server->sfu_membership_version == UINT64_MAX) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    if (is_new) {
        if (room_service_ensure_capacity(
                (void **)&server->sfu_nodes,
                &server->sfu_node_capacity,
                sizeof(*server->sfu_nodes),
                server->sfu_node_count + 1) != 0) {
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
        entry = &server->sfu_nodes[server->sfu_node_count++];
        memset(entry, 0, sizeof(*entry));
        room_service_copy_string(
            entry->node_id, sizeof(entry->node_id), node_id);
    }
    room_service_copy_string(
        entry->control_url, sizeof(entry->control_url), control_url);
    room_service_copy_string(
        entry->control_token, sizeof(entry->control_token), control_token);
    if (update_security_name) {
        room_service_copy_string(
            entry->security_server_name,
            sizeof(entry->security_server_name),
            security_server_name);
    }
    if (target_changed &&
        room_service_bump_sfu_membership_version_locked(server) != 0) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }
    sync_mutex_unlock(&server->mutex);
    return 0;
}

int room_service_app_server_register_sfu_node(
    room_service_app_server_t *server, const char *node_id,
    const char *control_url, const char *control_token) {
    return room_service_register_sfu_node_internal(
        server, node_id, control_url, control_token, NULL, 0);
}

int room_service_app_server_register_sfu_node_secure(
    room_service_app_server_t *server, const char *node_id,
    const char *control_url, const char *control_token,
    const char *security_server_name) {
    return room_service_register_sfu_node_internal(
        server, node_id, control_url, control_token,
        security_server_name, 1);
}

uint64_t room_service_app_server_sfu_membership_version(
    room_service_app_server_t *server) {
    uint64_t version = 0U;
    if (!server) {
        return 0U;
    }
    sync_mutex_lock(&server->mutex);
    version = server->sfu_membership_version;
    sync_mutex_unlock(&server->mutex);
    return version;
}

int room_service_app_server_has_sfu_node(room_service_app_server_t *server,
                                         const char *node_id) {
    int found;

    if (!server || !node_id || node_id[0] == '\0') {
        return 0;
    }

    sync_mutex_lock(&server->mutex);
    found = room_service_find_sfu_node_locked(server, node_id) != NULL;
    sync_mutex_unlock(&server->mutex);
    return found;
}

int room_service_app_server_choose_sfu_node(room_service_app_server_t *server,
                                            char *node_id, size_t node_id_size) {
    int index;

    if (!server || !node_id || node_id_size == 0) {
        return -1;
    }

    node_id[0] = '\0';
    sync_mutex_lock(&server->mutex);
    if (server->sfu_node_count > 0) {
        index = server->next_sfu_node_index % server->sfu_node_count;
        server->next_sfu_node_index++;
        room_service_copy_string(
            node_id, node_id_size, server->sfu_nodes[index].node_id);
        sync_mutex_unlock(&server->mutex);
        return 0;
    }
    sync_mutex_unlock(&server->mutex);

    if (server->config.sfu_control_url &&
        server->config.sfu_control_url[0] != '\0') {
        room_service_copy_string(node_id, node_id_size, "default-sfu");
        return 0;
    }

    return -1;
}

static int room_service_mapping_lookup(
    const char *mapping, const char *node_id,
    char *output, size_t output_size) {
    char *copy;
    char *cursor;
    int matches = 0;

    if (!mapping || !node_id || !output || output_size == 0U) {
        return -1;
    }
    output[0] = '\0';
    copy = (char *)malloc(strlen(mapping) + 1U);
    if (!copy) {
        return -1;
    }
    strcpy(copy, mapping);
    cursor = copy;
    while (cursor && *cursor != '\0') {
        char *entry = cursor;
        char *comma = strchr(entry, ',');
        char *equals;
        char *key;
        char *value;
        if (comma) {
            *comma = '\0';
            cursor = comma + 1;
        } else {
            cursor = NULL;
        }
        entry = room_service_trim_token(entry);
        if (!entry || entry[0] == '\0') {
            continue;
        }
        equals = strchr(entry, '=');
        if (!equals) {
            free(copy);
            return -1;
        }
        *equals = '\0';
        key = room_service_trim_token(entry);
        value = room_service_trim_token(equals + 1);
        if (!key || !value || !key[0] || !value[0]) {
            free(copy);
            return -1;
        }
        if (strcmp(key, node_id) == 0) {
            if (++matches > 1 || strlen(value) >= output_size) {
                free(copy);
                return -1;
            }
            room_service_copy_string(output, output_size, value);
        }
    }
    free(copy);
    return matches == 1 ? 0 : -1;
}

static int room_service_security_mapping_covers_membership(
    room_service_app_server_t *server, const char *mapping) {
    char *copy;
    char *cursor;

    if (!mapping) {
        return 1;
    }
    copy = (char *)malloc(strlen(mapping) + 1U);
    if (!copy) {
        return 0;
    }
    strcpy(copy, mapping);
    cursor = copy;
    while (cursor && *cursor != '\0') {
        char *entry = cursor;
        char *comma = strchr(entry, ',');
        char *equals;
        char *key;
        if (comma) {
            *comma = '\0';
            cursor = comma + 1;
        } else {
            cursor = NULL;
        }
        entry = room_service_trim_token(entry);
        if (!entry || !entry[0]) {
            continue;
        }
        equals = strchr(entry, '=');
        if (!equals) {
            free(copy);
            return 0;
        }
        *equals = '\0';
        key = room_service_trim_token(entry);
        if (!key || !key[0] ||
            !room_service_app_server_has_sfu_node(server, key)) {
            free(copy);
            return 0;
        }
    }
    free(copy);
    return 1;
}

static int room_service_register_sfu_nodes_from_config(
    room_service_app_server_t *server, const char *nodes,
    const char *security_server_names) {
    char *copy;
    char *cursor;
    char *entry;

    if (!server || !nodes || nodes[0] == '\0') {
        return security_server_names ? -1 : 0;
    }

    copy = (char *)malloc(strlen(nodes) + 1U);
    if (!copy) {
        return -1;
    }
    strcpy(copy, nodes);

    cursor = copy;
    while ((entry = cursor) != NULL && *entry != '\0') {
        char *comma = strchr(entry, ',');
        char *equals;
        char *node_id;
        char *url;
        char security_server_name[
            ROOM_SERVICE_SFU_SECURITY_SERVER_NAME_MAX];
        int status;

        if (comma) {
            *comma = '\0';
            cursor = comma + 1;
        } else {
            cursor = NULL;
        }

        entry = room_service_trim_token(entry);
        if (!entry || entry[0] == '\0') {
            continue;
        }

        equals = strchr(entry, '=');
        if (!equals) {
            free(copy);
            return -1;
        }
        *equals = '\0';
        node_id = room_service_trim_token(entry);
        url = room_service_trim_token(equals + 1);
        if (!node_id || node_id[0] == '\0' || !url || url[0] == '\0') {
            free(copy);
            return -1;
        }

        if (security_server_names) {
            if (room_service_mapping_lookup(
                    security_server_names, node_id,
                    security_server_name,
                    sizeof(security_server_name)) != 0) {
                free(copy);
                return -1;
            }
            status = room_service_app_server_register_sfu_node_secure(
                server, node_id, url, server->config.sfu_control_token,
                security_server_name);
        } else {
            status = room_service_app_server_register_sfu_node(
                server, node_id, url, server->config.sfu_control_token);
        }
        if (status != 0) {
            free(copy);
            return -1;
        }
    }

    free(copy);
    if (security_server_names &&
        (!room_service_security_mapping_covers_membership(
             server, security_server_names) ||
         server->sfu_node_count >
             (int)TURBO_MEDIA_REVOCATION_FANOUT_MAX_TARGETS)) {
        return -1;
    }
    return 0;
}

static void room_service_clear_revocation_token(
    room_service_app_server_t *server) {
    if (!server || !server->revocation_ephemeral_token) {
        return;
    }
    memset(server->revocation_ephemeral_token, 0,
           strlen(server->revocation_ephemeral_token));
    free(server->revocation_ephemeral_token);
    server->revocation_ephemeral_token = NULL;
}

static const char *room_service_acquire_sfu_revocation_token(
    void *context, const char *target_id, unsigned int attempt) {
    room_service_app_server_t *server =
        (room_service_app_server_t *)context;
    turbo_media_auth_config_t auth = {0};
    turbo_media_auth_claims_t claims = {0};
    int64_t now;

    (void)attempt;
    if (!server || !target_id || target_id[0] == '\0' ||
        !room_service_app_server_has_sfu_node(server, target_id) ||
        !server->config.sfu_auth_key_id ||
        !server->config.sfu_auth_secret) {
        return NULL;
    }

    room_service_clear_revocation_token(server);
    auth.issuer = server->config.sfu_auth_issuer;
    auth.active_key_id = server->config.sfu_auth_key_id;
    auth.active_secret = server->config.sfu_auth_secret;
    auth.clock_skew_seconds = 0;
    auth.max_ttl_seconds = server->config.sfu_auth_ttl_seconds;
    now = (int64_t)time(NULL);
    claims.subject = server->config.node_id;
    claims.audience = ROOM_SERVICE_SECURITY_CONTROL_AUDIENCE;
    claims.scope = ROOM_SERVICE_SECURITY_REVOCATION_SCOPE;
    claims.issued_at = now;
    claims.expires_at = now + server->config.sfu_auth_ttl_seconds;
    server->revocation_ephemeral_token =
        turbo_media_auth_issue(&auth, &claims);
    return server->revocation_ephemeral_token;
}

static void room_service_destroy_revocation_fanout_locked(
    room_service_app_server_t *server) {
    if (!server) {
        return;
    }
    turbo_media_revocation_fanout_destroy(server->revocation_fanout);
    server->revocation_fanout = NULL;
    turbo_media_revocation_https_destroy(server->revocation_https);
    server->revocation_https = NULL;
    server->revocation_membership_version = 0U;
    room_service_clear_revocation_token(server);
}

static int room_service_rebuild_revocation_fanout_locked(
    room_service_app_server_t *server) {
    turbo_media_revocation_https_target_config_t
        targets[TURBO_MEDIA_REVOCATION_FANOUT_MAX_TARGETS];
    turbo_media_revocation_fanout_target_t
        fanout_targets[TURBO_MEDIA_REVOCATION_FANOUT_MAX_TARGETS];
    turbo_media_revocation_https_config_t https_config = {0};
    turbo_media_revocation_fanout_config_t fanout_config = {0};
    turbo_media_revocation_https_t *https = NULL;
    turbo_media_revocation_fanout_t *fanout = NULL;
    uint64_t membership_version;
    size_t count;

    if (!server || !server->config.sfu_revocation_server_names ||
        !server->config.sfu_ca_file) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    if (server->sfu_node_count <= 0 ||
        server->sfu_node_count >
            (int)TURBO_MEDIA_REVOCATION_FANOUT_MAX_TARGETS) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }
    count = (size_t)server->sfu_node_count;
    membership_version = server->sfu_membership_version;
    for (size_t index = 0U; index < count; ++index) {
        room_service_sfu_node_entry_t *entry = &server->sfu_nodes[index];
        if (!entry->security_server_name[0]) {
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
        targets[index].target_id = entry->node_id;
        targets[index].base_url = entry->control_url;
        targets[index].ca_file = server->config.sfu_ca_file;
        targets[index].server_name = entry->security_server_name;
    }

    https_config.timeout_ms =
        (unsigned int)server->config.sfu_revocation_timeout_ms;
    https_config.acquire_token =
        room_service_acquire_sfu_revocation_token;
    https_config.token_context = server;
    https = turbo_media_revocation_https_create(
        &https_config, targets, count);
    if (!https) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    for (size_t index = 0U; index < count; ++index) {
        if (turbo_media_revocation_https_get_fanout_target(
                https, index, &fanout_targets[index]) != 0) {
            turbo_media_revocation_https_destroy(https);
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
    }
    fanout_config.max_attempts =
        (unsigned int)server->config.sfu_revocation_max_attempts;
    fanout_config.send_snapshot =
        turbo_media_revocation_https_send_snapshot;
    fanout_config.send_revoke =
        turbo_media_revocation_https_send_revoke;
    fanout_config.transport_context = https;
    fanout = turbo_media_revocation_fanout_create(
        &fanout_config, fanout_targets, count);
    if (!fanout) {
        turbo_media_revocation_https_destroy(https);
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    room_service_destroy_revocation_fanout_locked(server);
    server->revocation_https = https;
    server->revocation_fanout = fanout;
    server->revocation_membership_version = membership_version;
    sync_mutex_unlock(&server->mutex);
    return 0;
}

static int room_service_ensure_revocation_fanout_locked(
    room_service_app_server_t *server, int *rebuilt) {
    uint64_t membership_version;

    if (rebuilt) {
        *rebuilt = 0;
    }
    if (!server || !server->config.sfu_revocation_server_names) {
        return -1;
    }
    membership_version =
        room_service_app_server_sfu_membership_version(server);
    if (server->revocation_fanout &&
        server->revocation_https &&
        server->revocation_membership_version == membership_version) {
        return 0;
    }
    if (room_service_rebuild_revocation_fanout_locked(server) != 0) {
        return -1;
    }
    if (rebuilt) {
        *rebuilt = 1;
    }
    return 0;
}

int room_service_app_server_publish_sfu_revocation_snapshot(
    room_service_app_server_t *server, uint64_t epoch,
    uint64_t sequence, const char *const *sha256_hex,
    size_t count, turbo_media_revocation_fanout_report_t *report) {
    int result;

    if (!server || !report) {
        return -1;
    }
    sync_mutex_lock(&server->revocation_mutex);
    if (room_service_ensure_revocation_fanout_locked(
            server, NULL) != 0) {
        sync_mutex_unlock(&server->revocation_mutex);
        return -1;
    }
    result = turbo_media_revocation_fanout_publish_snapshot(
        server->revocation_fanout, epoch, sequence,
        sha256_hex, count, report);
    room_service_clear_revocation_token(server);
    sync_mutex_unlock(&server->revocation_mutex);
    return result;
}

static int room_service_covering_snapshot_contains_digest(
    const char *sha256_hex, const char *const *covering_sha256_hex,
    size_t covering_count) {
    if (!sha256_hex || !covering_sha256_hex || covering_count == 0U) {
        return 0;
    }
    for (size_t index = 0U; index < covering_count; ++index) {
        if (covering_sha256_hex[index] &&
            strcmp(covering_sha256_hex[index], sha256_hex) == 0) {
            return 1;
        }
    }
    return 0;
}

int room_service_app_server_publish_sfu_revocation(
    room_service_app_server_t *server, uint64_t epoch,
    uint64_t sequence, const char *sha256_hex,
    const char *const *covering_sha256_hex,
    size_t covering_count,
    turbo_media_revocation_fanout_report_t *report) {
    int rebuilt = 0;
    int result;

    if (!server || !report ||
        !room_service_covering_snapshot_contains_digest(
            sha256_hex, covering_sha256_hex, covering_count)) {
        return -1;
    }
    sync_mutex_lock(&server->revocation_mutex);
    if (room_service_ensure_revocation_fanout_locked(
            server, &rebuilt) != 0) {
        sync_mutex_unlock(&server->revocation_mutex);
        return -1;
    }
    if (rebuilt) {
        result = turbo_media_revocation_fanout_publish_snapshot(
            server->revocation_fanout, epoch, sequence,
            covering_sha256_hex, covering_count, report);
    } else {
        result = turbo_media_revocation_fanout_publish_revoke(
            server->revocation_fanout, epoch, sequence, sha256_hex,
            covering_sha256_hex, covering_count, report);
    }
    room_service_clear_revocation_token(server);
    sync_mutex_unlock(&server->revocation_mutex);
    return result;
}

static int room_service_copy_sfu_route_for_room(room_service_app_server_t *server,
                                                const char *room_id,
                                                char *control_url,
                                                size_t control_url_size,
                                                char *control_token,
                                                size_t control_token_size) {
    turbo_room_summary_t room_summary;
    turbo_room_service_t *service;
    room_service_sfu_node_entry_t *entry;
    int sfu_node_count;

    if (!server || !room_id || !control_url || control_url_size == 0 ||
        !control_token || control_token_size == 0) {
        return -1;
    }

    control_url[0] = '\0';
    control_token[0] = '\0';
    service = room_service_app_server_get_service(server);
    if (!service ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        room_summary.assigned_sfu_node[0] == '\0') {
        if (server->config.sfu_control_url && server->config.sfu_control_url[0] != '\0') {
            room_service_copy_string(control_url, control_url_size,
                                     server->config.sfu_control_url);
            room_service_copy_string(control_token, control_token_size,
                                     server->config.sfu_control_token);
        }
        return 0;
    }

    sync_mutex_lock(&server->mutex);
    sfu_node_count = server->sfu_node_count;
    entry = room_service_find_sfu_node_locked(server, room_summary.assigned_sfu_node);
    if (entry) {
        room_service_copy_string(control_url, control_url_size, entry->control_url);
        room_service_copy_string(control_token, control_token_size, entry->control_token);
        sync_mutex_unlock(&server->mutex);
        return 0;
    }
    sync_mutex_unlock(&server->mutex);

    if (sfu_node_count == 0 && server->config.sfu_control_url &&
        server->config.sfu_control_url[0] != '\0') {
        room_service_copy_string(control_url, control_url_size,
                                 server->config.sfu_control_url);
        room_service_copy_string(control_token, control_token_size,
                                 server->config.sfu_control_token);
        return 0;
    }

    return -1;
}

static int room_service_copy_sfu_route_for_node(
    room_service_app_server_t *server, const char *node_id,
    char *control_url, size_t control_url_size,
    char *control_token, size_t control_token_size) {
    room_service_sfu_node_entry_t *entry;
    int sfu_node_count;

    if (!control_url || control_url_size == 0 ||
        !control_token || control_token_size == 0) {
        return -1;
    }
    control_url[0] = '\0';
    control_token[0] = '\0';

    if (!server || !node_id || node_id[0] == '\0') {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    sfu_node_count = server->sfu_node_count;
    entry = room_service_find_sfu_node_locked(server, node_id);
    if (entry) {
        room_service_copy_string(control_url, control_url_size, entry->control_url);
        room_service_copy_string(control_token, control_token_size, entry->control_token);
        sync_mutex_unlock(&server->mutex);
        return 0;
    }
    sync_mutex_unlock(&server->mutex);

    if (sfu_node_count == 0 && server->config.sfu_control_url &&
        server->config.sfu_control_url[0] != '\0') {
        room_service_copy_string(control_url, control_url_size,
                                 server->config.sfu_control_url);
        room_service_copy_string(control_token, control_token_size,
                                 server->config.sfu_control_token);
        return 0;
    }

    return -1;
}

static void room_service_http_response_free(chttp_response *response) {
    if (!response) return;
    chttp_response_destroy(response);
    free(response);
}

static int room_service_http_response_is_json(const chttp_response *response) {
    static const char json_type[] = "application/json";
    const char *content_type = response
                                   ? chttp_response_header(response,
                                                           "Content-Type")
                                   : NULL;
    size_t index;
    if (!content_type) return 0;
    for (index = 0u; index + 1u < sizeof(json_type); ++index) {
        if (tolower((unsigned char)content_type[index]) != json_type[index])
            return 0;
    }
    return content_type[index] == '\0' || content_type[index] == ';' ||
           isspace((unsigned char)content_type[index]);
}

static json_value_t *room_service_http_response_parse_json(
    const chttp_response *response) {
    if (!response || !response->body || response->body_size == 0u) return NULL;
    return json_parse((const char *)response->body, response->body_size);
}

static chttp_response *room_service_http_post_json(
    turbo_transport_t *client, const char *path, const char *json) {
    const char *headers[] = {"Content-Type", "application/json"};
    if (!client || !path || !json) return NULL;
    return turbo_transport_http_request(
        client, TURBO_HTTP_POST, path, (const uint8_t *)json, strlen(json),
        headers, 2);
}

static int room_service_release_sfu_http_client(
    room_service_app_server_t *server, turbo_transport_t *client) {
    room_service_sfu_http_client_owner_t *owner = NULL;
    size_t index;
    int destroy_status;
    if (!server || !client) return -1;
    sync_mutex_lock(&server->mutex);
    for (index = 0u; index < ROOM_SERVICE_SFU_HTTP_CLIENT_CAPACITY; ++index) {
        if (server->sfu_http_clients[index].client == client &&
            !server->sfu_http_clients[index].releasing) {
            owner = &server->sfu_http_clients[index];
            owner->releasing = 1;
            break;
        }
    }
    sync_mutex_unlock(&server->mutex);
    if (!owner) return -1;
    destroy_status = turbo_transport_destroy(client);
    sync_mutex_lock(&server->mutex);
    if (destroy_status == 0) {
        memset(owner, 0, sizeof(*owner));
    } else {
        owner->releasing = 0;
    }
    sync_mutex_unlock(&server->mutex);
    return destroy_status;
}

static int room_service_drain_sfu_http_clients(
    room_service_app_server_t *server) {
    for (;;) {
        room_service_sfu_http_client_owner_t *owner = NULL;
        turbo_transport_t *client;
        size_t index;
        sync_mutex_lock(&server->mutex);
        for (index = 0u; index < ROOM_SERVICE_SFU_HTTP_CLIENT_CAPACITY;
             ++index) {
            if (server->sfu_http_clients[index].reserved) {
                owner = &server->sfu_http_clients[index];
                break;
            }
        }
        if (!owner) {
            sync_mutex_unlock(&server->mutex);
            return 0;
        }
        if (!owner->client || owner->releasing) {
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
        owner->releasing = 1;
        client = owner->client;
        sync_mutex_unlock(&server->mutex);
        if (turbo_transport_destroy(client) != 0) {
            sync_mutex_lock(&server->mutex);
            owner->releasing = 0;
            sync_mutex_unlock(&server->mutex);
            return -1;
        }
        sync_mutex_lock(&server->mutex);
        memset(owner, 0, sizeof(*owner));
        sync_mutex_unlock(&server->mutex);
    }
}

static turbo_transport_t *room_service_create_sfu_client_for_route(
    room_service_app_server_t *server, const char *control_url,
    const char *control_token) {
    turbo_transport_config_t config = {0};
    turbo_transport_t *client;
    cnet_tls_client_config tls_config = {0};
    const char *ca_file;
    room_service_sfu_http_client_owner_t *owner = NULL;
    size_t index;

    if (!server || !control_url || control_url[0] == '\0') {
        return NULL;
    }

    sync_mutex_lock(&server->mutex);
    for (index = 0u; index < ROOM_SERVICE_SFU_HTTP_CLIENT_CAPACITY; ++index) {
        if (!server->sfu_http_clients[index].reserved) {
            owner = &server->sfu_http_clients[index];
            owner->reserved = 1;
            break;
        }
    }
    sync_mutex_unlock(&server->mutex);
    if (!owner) return NULL;

    if (turbo_transport_parse_url(control_url, &config) != 0 ||
        config.type != TURBO_TRANSPORT_HTTP) {
        free((void *)config.host);
        free((void *)config.path);
        goto fail;
    }

    ca_file = server ? server->config.sfu_ca_file : NULL;
    if (config.use_tls) {
        tls_config.size = sizeof(tls_config);
        tls_config.ca_file = ca_file;
        config.tls = &tls_config;
    } else if (ca_file && ca_file[0]) {
        free((void *)config.host);
        free((void *)config.path);
        goto fail;
    }

    config.connect_timeout_ms = 3000;
    config.read_timeout_ms = 3000;
    config.write_timeout_ms = 3000;
    config.user_agent = "TurboRoomService/0.1";
    config.auth_token = control_token;
    client = turbo_transport_create(&config);
    free((void *)config.host);
    free((void *)config.path);
    if (!client) goto fail;
    sync_mutex_lock(&server->mutex);
    owner->client = client;
    sync_mutex_unlock(&server->mutex);
    return client;

fail:
    sync_mutex_lock(&server->mutex);
    memset(owner, 0, sizeof(*owner));
    sync_mutex_unlock(&server->mutex);
    return NULL;
}

static int room_service_sfu_command_is_dangerous(const char *type) {
    return type &&
           (strcmp(type, "force_close_room") == 0 ||
            strcmp(type, "detach_room") == 0 ||
            strcmp(type, "set_node_drain") == 0 ||
            strcmp(type, "start_recording") == 0 ||
            strcmp(type, "stop_recording") == 0);
}

static int room_service_issue_sfu_command_token(
    room_service_app_server_t *server, const char *room_id,
    const char *command_json, char **out_token) {
    turbo_media_auth_config_t auth = {0};
    turbo_media_auth_claims_t claims = {0};
    json_value_t *root = NULL;
    const char *command_room_id;
    const char *participant_id;
    const char *type;
    int64_t now;

    if (!server || !room_id || !command_json || !out_token) {
        return -1;
    }
    *out_token = NULL;
    if (!server->config.sfu_auth_secret ||
        server->config.sfu_auth_secret[0] == '\0') {
        return 0;
    }
    if (((root = json_parse((const char *)((const uint8_t *)command_json), strlen(command_json))) ? 0 : -1) != 0 ||
        !root || json_type(root) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        return -1;
    }
    type = room_service_json_string_field(root, "type");
    command_room_id = room_service_json_string_field(root, "room_id");
    participant_id = room_service_json_string_field(root, "participant_id");
    if (!type || !command_room_id || strcmp(command_room_id, room_id) != 0) {
        json_free(root);
        root = NULL;
        return -1;
    }

    auth.issuer = server->config.sfu_auth_issuer;
    auth.active_key_id = server->config.sfu_auth_key_id;
    auth.active_secret = server->config.sfu_auth_secret;
    auth.clock_skew_seconds = 0;
    auth.max_ttl_seconds = server->config.sfu_auth_ttl_seconds;
    now = (int64_t)time(NULL);
    claims.subject = server->config.node_id;
    claims.audience = ROOM_SERVICE_SFU_CONTROL_AUDIENCE;
    claims.scope = room_service_sfu_command_is_dangerous(type)
                       ? ROOM_SERVICE_SFU_SCOPE_CONTROL_DANGEROUS
                       : ROOM_SERVICE_SFU_SCOPE_CONTROL_WRITE;
    claims.room_id = command_room_id;
    claims.participant_id = participant_id;
    claims.issued_at = now;
    int ttl = server->config.sfu_auth_ttl_seconds;
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
    const char *call_scope = turbo_media_call_command_scope(type);
    if (call_scope) {
        claims.subject = room_service_json_string_field(root, "grant_id");
        claims.scope = call_scope;
        if (ttl > TURBO_MEDIA_CALL_CONTROL_TTL_SECONDS) {
            ttl = TURBO_MEDIA_CALL_CONTROL_TTL_SECONDS;
        }
    }
#endif
    claims.expires_at = now + ttl;
    *out_token = turbo_media_auth_issue(&auth, &claims);
    json_free(root);
    root = NULL;
    return *out_token ? 0 : -1;
}

static int room_service_post_sfu_command_to_route(room_service_app_server_t *server,
                                                  const char *control_url,
                                                  const char *control_token,
                                                  const char *room_id,
                                                  const char *command_json,
                                                  unsigned int *http_status) {
    turbo_transport_t *client;
    chttp_response *response;
    char *signed_token = NULL;
    const char *request_token;

    if (room_service_issue_sfu_command_token(server, room_id, command_json,
                                             &signed_token) != 0) {
        return -1;
    }
    request_token = signed_token ? signed_token : control_token;

    client = room_service_create_sfu_client_for_route(
        server, control_url, request_token);
    free(signed_token);
    if (!client) {
        return -1;
    }

    response = room_service_http_post_json(client, "/api/v1/commands",
                                           command_json);
    if (!response) {
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    if (http_status) *http_status = response->status_code;
    if (response->status_code < 200u || response->status_code >= 300u) {
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    room_service_http_response_free(response);
    return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
}

static int room_service_post_sfu_command(room_service_app_server_t *server,
                                         const char *room_id,
                                         const char *command_json) {
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    if (!server || !room_id || !command_json) return 0;
    if (room_service_copy_sfu_route_for_room(server, room_id, control_url,
                                             sizeof(control_url), control_token,
                                             sizeof(control_token)) != 0) return -1;
    if (!control_url[0]) return 0;
    return room_service_post_sfu_command_to_route(server, control_url, control_token,
                                                   room_id, command_json, NULL);
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
int room_service_resolve_call_media_route(room_service_app_server_t *server,
                                          const char *room_id,
                                          char url[ROOM_SERVICE_SFU_CONTROL_URL_MAX]) {
    turbo_room_summary_t room;
    char unused_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    if (!server->config.sfu_auth_secret || !server->config.sfu_auth_secret[0] ||
        turbo_room_service_get_room_summary(server->service, room_id, &room) != 0 ||
        !room.assigned_sfu_node[0] ||
        room_service_copy_sfu_route_for_room(server, room_id, url,
                                             ROOM_SERVICE_SFU_CONTROL_URL_MAX,
                                             unused_token, sizeof(unused_token)) != 0 ||
        !url[0]) {
        return -1;
    }
    return 0;
}

int room_service_switch_call_media(room_service_app_server_t *server, const char *url,
                                   const char *receiver, const char *subject) {
    const char *room = server->config.ccxml_room_id;
    tstr json = tstr_format("{{\"type\":\"{}\",\"room_id\":\"{}\",\"participant_id\":\"{}\","
                            "\"grant_id\":\"{}\"}}", TURBO_MEDIA_CALL_SWITCH_COMMAND, room, receiver, subject);
    if (!json) return -1;
    unsigned int status = 0;
    const int rc = room_service_post_sfu_command_to_route(server, url, NULL, room, json, &status);
    tstr_free(json);
    if (status >= 400u && status < 500u) return ROOM_SERVICE_CALL_MEDIA_REJECTED;
    return rc == 0 && status == 200u ? 0 : -1;
}

int room_service_update_call_media_grant(room_service_app_server_t *server,
                                        const char *url, const char *room_id,
                                        const char *participant_id,
                                        const char *subject, int bind,
                                        const char *prompt_grant_id) {
    if (!turbo_media_path_id_valid(room_id, TURBO_ROOM_ID_MAX) ||
        !turbo_media_path_id_valid(participant_id, TURBO_PARTICIPANT_ID_MAX)) {
        return -1;
    }
    tstr json = prompt_grant_id ? tstr_format("{{\"type\":\"{}\",\"room_id\":\"{}\","
                            "\"participant_id\":\"{}\",\"grant_id\":\"{}\",\"prompt_grant_id\":\"{}\"}}",
                            TURBO_MEDIA_CALL_BIND_COMMAND, room_id, participant_id,
                            subject, prompt_grant_id) :
                            tstr_format("{{\"type\":\"{}\",\"room_id\":\"{}\","
                            "\"participant_id\":\"{}\",\"grant_id\":\"{}\"}}",
                            bind ? TURBO_MEDIA_CALL_BIND_COMMAND : TURBO_MEDIA_CALL_REVOKE_COMMAND,
                            room_id, participant_id, subject);
    if (!json) return -1;
    unsigned int status = 0;
    const int rc = room_service_post_sfu_command_to_route(server, url, NULL, room_id, json, &status);
    tstr_free(json);
    if (status >= 400u && status < 500u) return ROOM_SERVICE_CALL_MEDIA_REJECTED;
    return rc == 0 && status == 200u ? 0 : -1;
}
#endif

static turbo_room_video_layer_t room_service_parse_video_layer(const char *value) {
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

static const char *room_service_video_layer_name(turbo_room_video_layer_t layer) {
    switch (layer) {
        case TURBO_ROOM_VIDEO_LAYER_NONE: return "none";
        case TURBO_ROOM_VIDEO_LAYER_LOW: return "low";
        case TURBO_ROOM_VIDEO_LAYER_MEDIUM: return "medium";
        case TURBO_ROOM_VIDEO_LAYER_HIGH: return "high";
        default: return "unknown";
    }
}

static turbo_room_video_layer_t room_service_resolve_subscription_max_layer(
    const turbo_room_subscription_summary_t *subscription) {
    if (!subscription || !subscription->enabled || subscription->muted) {
        return TURBO_ROOM_VIDEO_LAYER_NONE;
    }

    if (subscription->target_layer != TURBO_ROOM_VIDEO_LAYER_NONE) {
        return subscription->target_layer;
    }
    if (subscription->preferred_layer != TURBO_ROOM_VIDEO_LAYER_NONE) {
        return subscription->preferred_layer;
    }

    return TURBO_ROOM_VIDEO_LAYER_HIGH;
}

static const char *room_service_json_string_field(const json_value_t *obj, const char *key) {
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

static int room_service_json_bool_field(const json_value_t *obj, const char *key, int def) {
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

static int64_t room_service_json_int64_field(const json_value_t *obj, const char *key,
                                             int64_t def) {
    json_value_t *value;

    if (!obj || !key) {
        return def;
    }

    value = json_object_get(obj, key);
    if (!value || json_type(value) != JSON_NUMBER) {
        return def;
    }

    return (int64_t)json_number(value);
}

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
static ivr_status_t room_service_prepare_ivr_caller_audio(
    void *context, const char *room_id, const char *call_id, char *error,
    size_t error_capacity) {
    room_service_app_server_t *server =
        (room_service_app_server_t *)context;
    turbo_room_summary_t room;
    turbo_room_track_summary_t selected;
    turbo_room_participant_summary_t receiver;
    char receiver_id[TURBO_PARTICIPANT_ID_MAX];
    int selected_count = 0;
    int receiver_length;

    if (!server || !room_id || !call_id || !error || error_capacity == 0) {
        return IVR_EINVAL;
    }
    error[0] = '\0';
    receiver_length = snprintf(receiver_id, sizeof(receiver_id), "%s-rx",
                               call_id);
    if (receiver_length < 0 ||
        (size_t)receiver_length >= sizeof(receiver_id)) {
        snprintf(error, error_capacity, "IVR receiver participant id too long");
        return IVR_EINVAL;
    }
    if (turbo_room_service_get_room_summary(server->service, room_id,
                                            &room) != 0) {
        snprintf(error, error_capacity, "room not found: %s", room_id);
        return IVR_ESTATE;
    }
    memset(&selected, 0, sizeof(selected));
    for (int i = 0; i < room.published_track_count; ++i) {
        turbo_room_track_summary_t track;
        if (turbo_room_service_get_track_summary_at(server->service, room_id,
                                                    i, &track) != 0) {
            snprintf(error, error_capacity,
                     "failed to inspect caller media tracks");
            return IVR_ESTATE;
        }
        if (strcmp(track.owner_participant_id, call_id) == 0 &&
            track.kind == TURBO_ROOM_TRACK_AUDIO && !track.muted) {
            selected = track;
            selected_count++;
        }
    }
    if (selected_count != 1) {
        snprintf(error, error_capacity,
                 "caller %s has %d eligible audio tracks; expected exactly one",
                 call_id, selected_count);
        return IVR_ESTATE;
    }

    if (turbo_room_service_get_participant_summary(
            server->service, room_id, receiver_id, &receiver) != 0) {
        turbo_room_participant_config_t participant;
        memset(&participant, 0, sizeof(participant));
        participant.participant_id = receiver_id;
        participant.user_id = "";
        participant.display_name = receiver_id;
        participant.role = TURBO_PARTICIPANT_ROLE_BOT;
        if (turbo_room_service_add_participant(server->service, room_id,
                                               &participant) != 0) {
            snprintf(error, error_capacity,
                     "failed to create IVR receiver participant %s",
                     receiver_id);
            return IVR_ESTATE;
        }
    } else if (receiver.role != TURBO_PARTICIPANT_ROLE_BOT) {
        snprintf(error, error_capacity,
                 "IVR receiver participant %s has incompatible role",
                 receiver_id);
        return IVR_ESTATE;
    }

    turbo_room_subscription_config_t subscription;
    turbo_room_subscription_summary_t committed;
    memset(&subscription, 0, sizeof(subscription));
    subscription.subscriber_participant_id = receiver_id;
    subscription.track_id = selected.track_id;
    subscription.enabled = 1;
    subscription.muted = 0;
    subscription.policy_source = "ivr";
    if (turbo_room_service_set_subscription(server->service, room_id,
                                            &subscription) != 0) {
        snprintf(error, error_capacity,
                 "failed to commit IVR audio subscription");
        return IVR_ESTATE;
    }
    if (turbo_room_service_get_subscription_summary(
            server->service, room_id, receiver_id, selected.track_id,
            &committed) != 0 ||
        room_service_app_server_sync_apply_track_subscription(
            server, room_id, &committed) != 0) {
        /* The authoritative desired subscription remains committed and can be
           replayed after SFU recovery; this attempt is not dispatched. */
        snprintf(error, error_capacity,
                 "IVR audio subscription was committed but SFU sync failed");
        return IVR_ESTATE;
    }
    return IVR_OK;
}

static ivr_status_t room_service_release_ivr_caller_audio(
    void *context, const char *room_id, const char *call_id, char *error,
    size_t error_capacity) {
    room_service_app_server_t *server =
        (room_service_app_server_t *)context;
    turbo_room_summary_t room;
    turbo_room_participant_summary_t receiver;
    char receiver_id[TURBO_PARTICIPANT_ID_MAX];
    int receiver_length;

    if (!server || !room_id || !call_id || !error || error_capacity == 0) {
        return IVR_EINVAL;
    }
    error[0] = '\0';
    receiver_length = snprintf(receiver_id, sizeof(receiver_id), "%s-rx",
                               call_id);
    if (receiver_length < 0 ||
        (size_t)receiver_length >= sizeof(receiver_id)) {
        snprintf(error, error_capacity, "IVR receiver participant id too long");
        return IVR_EINVAL;
    }
    if (turbo_room_service_get_participant_summary(
            server->service, room_id, receiver_id, &receiver) != 0) {
        return IVR_OK;
    }
    if (receiver.role != TURBO_PARTICIPANT_ROLE_BOT ||
        turbo_room_service_get_room_summary(server->service, room_id,
                                            &room) != 0) {
        snprintf(error, error_capacity,
                 "IVR receiver participant %s has incompatible state",
                 receiver_id);
        return IVR_ESTATE;
    }

    for (int i = room.subscription_count - 1; i >= 0; --i) {
        turbo_room_subscription_summary_t subscription;
        if (turbo_room_service_get_subscription_summary_at(
                server->service, room_id, i, &subscription) != 0) {
            snprintf(error, error_capacity,
                     "failed to inspect IVR audio subscriptions");
            return IVR_ESTATE;
        }
        if (strcmp(subscription.subscriber_participant_id, receiver_id) != 0) {
            continue;
        }
        subscription.enabled = 0;
        subscription.muted = 1;
        if (room_service_app_server_sync_apply_track_subscription(
                server, room_id, &subscription) != 0) {
            snprintf(error, error_capacity,
                     "failed to disable IVR audio subscription in SFU");
            return IVR_ESTATE;
        }
        if (turbo_room_service_remove_subscription(
                server->service, room_id, receiver_id,
                subscription.track_id) != 0) {
            snprintf(error, error_capacity,
                     "failed to remove IVR audio subscription");
            return IVR_ESTATE;
        }
    }
    if (turbo_room_service_remove_participant(server->service, room_id,
                                              receiver_id) != 0) {
        snprintf(error, error_capacity,
                 "failed to remove IVR receiver participant %s", receiver_id);
        return IVR_ESTATE;
    }
    return IVR_OK;
}

static room_service_ivr_reconcile_slot_t *
room_service_find_or_alloc_reconcile_slot_locked(
    room_service_app_server_t *server, const char *worker_id,
    const char *instance_id, uint64_t epoch) {
    room_service_ivr_reconcile_slot_t *free_slot = NULL;
    for (size_t i = 0; i < ROOM_SERVICE_IVR_WORKER_CAPACITY; ++i) {
        room_service_ivr_reconcile_slot_t *slot = &server->ivr_reconcile_slots[i];
        if (!slot->active) {
            if (!free_slot) {
                free_slot = slot;
            }
            continue;
        }
        if (strcmp(slot->worker_id, worker_id) == 0) {
            if (strcmp(slot->instance_id, instance_id) != 0 ||
                slot->epoch != epoch) {
                memset(slot, 0, sizeof(*slot));
                slot->active = 1;
                room_service_copy_string(slot->worker_id,
                                         sizeof(slot->worker_id), worker_id);
                room_service_copy_string(slot->instance_id,
                                         sizeof(slot->instance_id), instance_id);
                slot->epoch = epoch;
            }
            return slot;
        }
    }
    if (!free_slot) {
        return NULL;
    }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->active = 1;
    room_service_copy_string(free_slot->worker_id,
                             sizeof(free_slot->worker_id), worker_id);
    room_service_copy_string(free_slot->instance_id,
                             sizeof(free_slot->instance_id), instance_id);
    free_slot->epoch = epoch;
    return free_slot;
}

static void room_service_clear_reconcile_slot_locked(
    room_service_app_server_t *server, const char *worker_id) {
    for (size_t i = 0; i < ROOM_SERVICE_IVR_WORKER_CAPACITY; ++i) {
        room_service_ivr_reconcile_slot_t *slot = &server->ivr_reconcile_slots[i];
        if (slot->active && strcmp(slot->worker_id, worker_id) == 0) {
            memset(slot, 0, sizeof(*slot));
            return;
        }
    }
}

static ivr_status_t room_service_on_ivr_inventory_page(
    void *context, const ivr_worker_inventory_envelope_t *result) {
    room_service_app_server_t *server = (room_service_app_server_t *)context;
    ivr_control_worker_snapshot_t worker;
    room_service_ivr_reconcile_slot_t *slot;

    if (!server || !server->ivr_control || !result || !result->worker_id[0]) {
        return IVR_EINVAL;
    }
    if (!atomic_load_explicit(&server->ivr_reconcile_running,
                              memory_order_acquire)) {
        return IVR_ECLOSED;
    }
    if (ivr_control_adapter_get_worker(server->ivr_control, result->worker_id,
                                       &worker) != IVR_OK) {
        return IVR_EVERSION;
    }
    if (result->status_code != IVR_OK) {
        sync_mutex_lock(&server->ivr_reconcile_mutex);
        slot = room_service_find_or_alloc_reconcile_slot_locked(
            server, worker.worker_id, worker.instance_id,
            worker.connection_generation);
        if (slot) {
            slot->expected_revision = 0u;
            slot->next_cursor = 0u;
            slot->query_in_flight = 0;
            slot->saw_final_page = 0;
        }
        sync_cond_signal(&server->ivr_reconcile_cond);
        sync_mutex_unlock(&server->ivr_reconcile_mutex);
        return IVR_OK;
    }

    for (uint32_t i = 0u; i < result->page.count; ++i) {
        const ivr_worker_inventory_record_t *record = &result->page.records[i];
        if (record->state != IVR_WORKER_RESOURCE_ACTIVE || !record->rebindable) {
            continue;
        }
        if (room_service_http_api_owns_ivr_dialog(
                server->http_api, record->room_id, record->call_id,
                record->call_generation, record->provider_session_id,
                record->dialog_id)) {
            (void)ivr_control_adapter_rebind_dialog(server->ivr_control, record);
        } else {
            char close_msg_id[128];
            uint64_t seq;
            sync_mutex_lock(&server->ivr_reconcile_mutex);
            seq = ++server->ivr_reconcile_message_seq;
            sync_mutex_unlock(&server->ivr_reconcile_mutex);
            snprintf(close_msg_id, sizeof(close_msg_id),
                     "reconcile-close-%llu", (unsigned long long)seq);
            (void)ivr_control_adapter_close_orphan(
                server->ivr_control, record, close_msg_id,
                ROOM_SERVICE_IVR_RECONCILE_ORPHAN_CLOSE_TIMEOUT_MS);
        }
    }

    sync_mutex_lock(&server->ivr_reconcile_mutex);
    slot = room_service_find_or_alloc_reconcile_slot_locked(
        server, worker.worker_id, worker.instance_id,
        worker.connection_generation);
    if (slot) {
        slot->query_in_flight = 0;
        if (result->page.has_more) {
            slot->expected_revision = result->page.revision;
            slot->next_cursor = result->page.next_cursor;
            slot->saw_final_page = 0;
        } else {
            slot->expected_revision = 0u;
            slot->next_cursor = 0u;
            slot->saw_final_page = 1;
        }
    }
    sync_cond_signal(&server->ivr_reconcile_cond);
    sync_mutex_unlock(&server->ivr_reconcile_mutex);
    return IVR_OK;
}

static void room_service_ivr_reconcile_step(room_service_app_server_t *server) {
    ivr_control_worker_snapshot_t workers[ROOM_SERVICE_IVR_WORKER_CAPACITY];
    uint32_t count = 0u;
    uint32_t total = 0u;
    uint64_t now_ms;

    if (!server || !server->ivr_control ||
        !ivr_control_adapter_reconcile_required(server->ivr_control)) {
        return;
    }
    if (ivr_control_adapter_list_workers(
            server->ivr_control, workers, ROOM_SERVICE_IVR_WORKER_CAPACITY,
            &count, &total) != IVR_OK) {
        return;
    }
    now_ms = monotonic_ms();
    for (uint32_t i = 0u; i < count; ++i) {
        const ivr_control_worker_snapshot_t *w = &workers[i];
        int should_complete = 0;
        int should_query = 0;
        ivr_worker_inventory_request_t req;

        if (!w->requires_reconcile ||
            w->state != IVR_CONTROL_WORKER_RECONCILING) {
            continue;
        }
        if (w->pending_recovery_results > 0u || w->reserved_sessions > 0u) {
            continue;
        }
        if (w->active_sessions == 0u) {
            if (ivr_control_adapter_complete_worker_reconcile(
                    server->ivr_control, w->worker_id, w->instance_id,
                    w->connection_generation) == IVR_OK) {
                sync_mutex_lock(&server->ivr_reconcile_mutex);
                room_service_clear_reconcile_slot_locked(server, w->worker_id);
                sync_mutex_unlock(&server->ivr_reconcile_mutex);
            }
            continue;
        }

        memset(&req, 0, sizeof(req));
        sync_mutex_lock(&server->ivr_reconcile_mutex);
        room_service_ivr_reconcile_slot_t *slot =
            room_service_find_or_alloc_reconcile_slot_locked(
                server, w->worker_id, w->instance_id,
                w->connection_generation);
        if (slot) {
            if (slot->saw_final_page) {
                should_complete = 1;
            } else if (!slot->query_in_flight ||
                       now_ms - slot->last_query_ms >=
                           ROOM_SERVICE_IVR_RECONCILE_QUERY_TIMEOUT_MS) {
                uint64_t seq = ++server->ivr_reconcile_message_seq;
                snprintf(req.message_id, sizeof(req.message_id),
                         "reconcile-inv-%llu", (unsigned long long)seq);
                room_service_copy_string(req.worker_id, sizeof(req.worker_id),
                                         w->worker_id);
                req.query.inventory_version = IVR_WORKER_INVENTORY_VERSION;
                req.query.expected_revision = slot->expected_revision;
                req.query.cursor = slot->next_cursor;
                req.query.limit = ROOM_SERVICE_RECONCILE_INVENTORY_PAGE_SIZE;
                slot->query_in_flight = 1;
                slot->last_query_ms = now_ms;
                should_query = 1;
            }
        }
        sync_mutex_unlock(&server->ivr_reconcile_mutex);

        if (should_complete) {
            if (ivr_control_adapter_complete_worker_reconcile(
                    server->ivr_control, w->worker_id, w->instance_id,
                    w->connection_generation) == IVR_OK) {
                sync_mutex_lock(&server->ivr_reconcile_mutex);
                room_service_clear_reconcile_slot_locked(server, w->worker_id);
                sync_mutex_unlock(&server->ivr_reconcile_mutex);
            } else {
                sync_mutex_lock(&server->ivr_reconcile_mutex);
                slot = room_service_find_or_alloc_reconcile_slot_locked(
                    server, w->worker_id, w->instance_id,
                    w->connection_generation);
                if (slot &&
                    now_ms - slot->last_query_ms >=
                        ROOM_SERVICE_IVR_RECONCILE_RETRY_MS) {
                    slot->saw_final_page = 0;
                    slot->expected_revision = 0u;
                    slot->next_cursor = 0u;
                }
                sync_mutex_unlock(&server->ivr_reconcile_mutex);
            }
        } else if (should_query) {
            if (ivr_control_adapter_request_inventory(server->ivr_control,
                                                      &req) != IVR_OK) {
                sync_mutex_lock(&server->ivr_reconcile_mutex);
                slot = room_service_find_or_alloc_reconcile_slot_locked(
                    server, w->worker_id, w->instance_id,
                    w->connection_generation);
                if (slot) {
                    slot->query_in_flight = 0;
                }
                sync_mutex_unlock(&server->ivr_reconcile_mutex);
            }
        }
    }
}

static void room_service_ivr_reconcile_thread(void *arg) {
    room_service_app_server_t *server = (room_service_app_server_t *)arg;
    if (!server) {
        return;
    }
    while (atomic_load_explicit(&server->ivr_reconcile_running,
                                memory_order_acquire)) {
        room_service_ivr_reconcile_step(server);
        sync_mutex_lock(&server->ivr_reconcile_mutex);
        if (atomic_load_explicit(&server->ivr_reconcile_running,
                                 memory_order_acquire)) {
            (void)sync_cond_timedwait(&server->ivr_reconcile_cond,
                                      &server->ivr_reconcile_mutex,
                                      ROOM_SERVICE_IVR_RECONCILE_POLL_NS);
        }
        sync_mutex_unlock(&server->ivr_reconcile_mutex);
    }
}

static void room_service_stop_ivr_reconcile_thread(
    room_service_app_server_t *server) {
    if (!server || !server->ivr_reconcile_sync_initialized) {
        return;
    }
    atomic_store_explicit(&server->ivr_reconcile_running, 0,
                          memory_order_release);
    sync_mutex_lock(&server->ivr_reconcile_mutex);
    sync_cond_broadcast(&server->ivr_reconcile_cond);
    sync_mutex_unlock(&server->ivr_reconcile_mutex);
    if (server->ivr_reconcile_thread_started) {
        (void)sync_thread_join(&server->ivr_reconcile_thread);
        server->ivr_reconcile_thread_started = 0;
    }
}

int room_service_app_server_get_ivr_worker_snapshot(
    room_service_app_server_t *server, const char *worker_id,
    ivr_control_worker_snapshot_t *out) {
    if (!server || !server->ivr_control || !worker_id || !out) {
        return -1;
    }
    return ivr_control_adapter_get_worker(server->ivr_control, worker_id,
                                          out) == IVR_OK
               ? 0
               : -1;
}

#endif

room_service_app_server_t *room_service_app_server_create(
    const room_service_app_config_t *config) {
    room_service_app_server_t *server;

    if (!config || room_service_app_config_validate(config) != 0) {
        return NULL;
    }

    server = (room_service_app_server_t *)calloc(1, sizeof(*server));
    if (!server) {
        return NULL;
    }

    memcpy(&server->config, config, sizeof(*config));
    atomic_init(&server->running, 0);
    sync_mutex_init(&server->mutex);
    server->service = turbo_room_service_create();
    if (!server->service) {
        sync_mutex_destroy(&server->mutex);
        free(server);
        return NULL;
    }
    room_service_protect_call_room(server->service, config->ccxml_room_id);
    if (room_service_register_sfu_nodes_from_config(
            server, config->sfu_nodes,
            config->sfu_revocation_server_names) != 0) {
        turbo_room_service_destroy(server->service);
        free(server->sfu_nodes);
        sync_mutex_destroy(&server->mutex);
        free(server);
        return NULL;
    }
    server->http_api = room_service_http_api_create(server);
    if (!server->http_api) {
        turbo_room_service_destroy(server->service);
        free(server->sfu_nodes);
        sync_mutex_destroy(&server->mutex);
        free(server);
        return NULL;
    }
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    if (config->control_ws_bind_port > 0) {
        ivr_control_adapter_config_t control_ws_config;
        cnet_tls_server_config control_ws_tls;
        ivr_certificate_identity_entry_t
            identities[ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES];
        ivr_control_worker_acl_entry_t
            worker_acls[ROOM_SERVICE_CONTROL_MAX_WORKER_IDENTITIES];
        int i;
        memset(&control_ws_config, 0, sizeof(control_ws_config));
        memset(&control_ws_tls, 0, sizeof(control_ws_tls));
        control_ws_config.bind_host = config->control_ws_bind_host;
        control_ws_config.bind_port = config->control_ws_bind_port;
        control_ws_config.path = config->control_ws_path;
        control_ws_config.worker_lease_ms =
            (uint64_t)config->control_ws_worker_lease_ms;
        control_ws_config.worker_capacity = ROOM_SERVICE_IVR_WORKER_CAPACITY;
        control_ws_config.dispatch_deadline_ms =
            (uint64_t)config->control_ws_dispatch_deadline_ms;
        control_ws_config.dialog_capacity = (uint32_t)config->control_ws_dialog_capacity;
        control_ws_config.media.context = server;
        control_ws_config.media.prepare_caller_audio =
            room_service_prepare_ivr_caller_audio;
        control_ws_config.media.release_caller_audio =
            room_service_release_ivr_caller_audio;
        control_ws_config.inventory_observer.context = server;
        control_ws_config.inventory_observer.on_inventory_page =
            room_service_on_ivr_inventory_page;
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
        if (config->ccxml_prompt_worker_tenant) {
            control_ws_config.media_observer = room_service_prompt_observer(server->http_api);
        }
#endif
        if (config->control_ws_use_tls) {
            ivr_certificate_identity_config_t identity_config =
                IVR_CERTIFICATE_IDENTITY_CONFIG_INIT;
            memset(identities, 0, sizeof(identities));
            memset(worker_acls, 0, sizeof(worker_acls));
            for (i = 0; i < config->control_ws_worker_identity_count; ++i) {
                identities[i].worker_id =
                    config->control_ws_worker_identities[i].worker_id;
                identities[i].active_certificate_sha256 =
                    config->control_ws_worker_identities[i]
                        .active_certificate_sha256;
                identities[i].previous_certificate_sha256 =
                    config->control_ws_worker_identities[i]
                        .previous_certificate_sha256;
                identities[i].previous_expires_at_ms =
                    config->control_ws_worker_identities[i].previous_expires_at_ms;
                identities[i].generation =
                    config->control_ws_worker_identities[i].generation;
            }
            identity_config.entries = identities;
            identity_config.entry_count =
                (size_t)config->control_ws_worker_identity_count;
            int identity_status = ivr_certificate_identity_create(
                &identity_config, &server->ivr_control_identity);
            if (identity_status != SALTS_OK) {
                fprintf(stderr,
                        "RoomService create failed: control WebSocket identity "
                        "status=%d\n",
                        identity_status);
                room_service_http_api_destroy(server->http_api);
                server->http_api = NULL;
                turbo_room_service_destroy(server->service);
                server->service = NULL;
                free(server->sfu_nodes);
                sync_mutex_destroy(&server->mutex);
                free(server);
                return NULL;
            }
            control_ws_tls.ca_file = config->control_ws_ca_file;
            control_ws_tls.cert_file = config->control_ws_cert_file;
            control_ws_tls.key_file = config->control_ws_key_file;
            control_ws_tls.key_password = config->control_ws_key_password;
            control_ws_tls.size = sizeof(control_ws_tls);
            control_ws_tls.client_auth = CNET_TLS_CLIENT_AUTH_REQUIRED;
            control_ws_config.tls = &control_ws_tls;
            control_ws_config.verify_peer_identity =
                ivr_certificate_identity_verify;
            control_ws_config.verify_peer_identity_context =
                server->ivr_control_identity;
        }
        for (i = 0; i < config->control_ws_worker_identity_count; ++i) {
            worker_acls[i].worker_id =
                config->control_ws_worker_identities[i].worker_id;
            worker_acls[i].tenant_id =
                config->control_ws_worker_identities[i].tenant_id;
            worker_acls[i].room_scope =
                config->control_ws_worker_identities[i].room_scope;
            worker_acls[i].call_scope =
                config->control_ws_worker_identities[i].call_scope;
            worker_acls[i].content_capabilities =
                config->control_ws_worker_identities[i].content_capabilities;
        }
        control_ws_config.worker_acls = worker_acls;
        control_ws_config.worker_acl_count =
            (size_t)config->control_ws_worker_identity_count;
        ivr_status_t control_status = ivr_control_adapter_create(
            server->service, &control_ws_config, &server->ivr_control);
        if (control_status != IVR_OK) {
            fprintf(stderr,
                    "RoomService create failed: control WebSocket adapter "
                    "status=%d\n",
                    (int)control_status);
            ivr_certificate_identity_destroy(server->ivr_control_identity);
            server->ivr_control_identity = NULL;
            room_service_http_api_destroy(server->http_api);
            server->http_api = NULL;
            turbo_room_service_destroy(server->service);
            server->service = NULL;
            free(server->sfu_nodes);
            sync_mutex_destroy(&server->mutex);
            free(server);
            return NULL;
        }
        sync_mutex_init(&server->ivr_reconcile_mutex);
        sync_cond_init(&server->ivr_reconcile_cond);
        atomic_init(&server->ivr_reconcile_running, 0);
        server->ivr_reconcile_sync_initialized = 1;
    }
#endif

    sync_mutex_init(&server->revocation_mutex);
    return server;
}

int room_service_app_server_start(room_service_app_server_t *server) {
    if (!server || !server->service) {
        return -1;
    }

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    if (server->ivr_control) {
        if (ivr_control_adapter_start(server->ivr_control) != IVR_OK) {
            fprintf(stderr, "RoomService startup failed: CHttp control WebSocket\n");
            return -1;
        }
        atomic_store_explicit(&server->ivr_reconcile_running, 1,
                              memory_order_release);
        if (sync_thread_create(&server->ivr_reconcile_thread,
                               room_service_ivr_reconcile_thread,
                               server) != 0) {
            atomic_store_explicit(&server->ivr_reconcile_running, 0,
                                  memory_order_release);
            (void)ivr_control_adapter_stop(server->ivr_control);
            return -1;
        }
        server->ivr_reconcile_thread_started = 1;
    }
#endif
    if (room_service_http_api_start(server->http_api, server->config.bind_host,
                                    server->config.bind_port) != 0) {
        fprintf(stderr, "RoomService startup failed: HTTP API\n");
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
        room_service_stop_ivr_reconcile_thread(server);
        if (server->ivr_control) {
            ivr_control_adapter_stop(server->ivr_control);
        }
#endif
        return -1;
    }

    atomic_store_explicit(&server->running, 1, memory_order_release);
    return 0;
}

int room_service_app_server_run(room_service_app_server_t *server,
    const volatile sig_atomic_t *stop_requested) {
    if (!server || !stop_requested ||
        !atomic_load_explicit(&server->running, memory_order_acquire)) {
        return -1;
    }

    if (server->config.dry_run) {
        printf("room_service: dry-run complete\n");
        return 0;
    }

    printf("room_service: running on %s:%d with node_id=%s\n",
           server->config.bind_host,
           server->config.bind_port,
           server->config.node_id);

    while (!*stop_requested && atomic_load_explicit(&server->running, memory_order_acquire)) {
        room_service_sleep_ms(100);
    }

    return 0;
}

int room_service_app_server_stop(room_service_app_server_t *server) {
    int status = 0;
    if (!server) {
        return 0;
    }

    atomic_store_explicit(&server->running, 0, memory_order_release);
    /* An incomplete HTTP stop can still have a live call owner using the
       IVR control bridge and SFU clients. Preserve both until it drains. */
    if (server->http_api && room_service_http_api_stop(server->http_api) != 0) return -1;
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    room_service_stop_ivr_reconcile_thread(server);
    if (server->ivr_control &&
        ivr_control_adapter_stop(server->ivr_control) != IVR_OK) {
        status = -1;
    }
#endif
    if (room_service_drain_sfu_http_clients(server) != 0) status = -1;
    return status;
}

int room_service_app_server_destroy(room_service_app_server_t *server) {
    if (!server) {
        return 0;
    }

    if (room_service_app_server_stop(server) != 0) {
        return -1;
    }

    if (server->http_api) {
        if (room_service_http_api_destroy(server->http_api) != 0) return -1;
        server->http_api = NULL;
    }
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    if (server->ivr_control) {
        if (ivr_control_adapter_destroy(server->ivr_control) != IVR_OK) {
            return -1;
        }
        server->ivr_control = NULL;
    }
    if (server->ivr_reconcile_sync_initialized) {
        sync_cond_destroy(&server->ivr_reconcile_cond);
        sync_mutex_destroy(&server->ivr_reconcile_mutex);
        server->ivr_reconcile_sync_initialized = 0;
    }
    ivr_certificate_identity_destroy(server->ivr_control_identity);
    server->ivr_control_identity = NULL;
#endif
    if (server->service) {
        turbo_room_service_destroy(server->service);
    }
    sync_mutex_lock(&server->revocation_mutex);
    room_service_destroy_revocation_fanout_locked(server);
    sync_mutex_unlock(&server->revocation_mutex);
    sync_mutex_destroy(&server->revocation_mutex);
    free(server->sfu_nodes);
    free(server->call_center_events);
    free(server->conference_policies);
    free(server->room_sync_diagnostics);
    sync_mutex_destroy(&server->mutex);
    free(server);
    return 0;
}

turbo_room_service_t *room_service_app_server_get_service(
    room_service_app_server_t *server) {
    if (!server) {
        return NULL;
    }

    return server->service;
}

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
ivr_status_t room_service_app_server_send_ivr_media_command(
    room_service_app_server_t *server, const ivr_media_command_t *command,
    char *out_worker_id, size_t out_worker_id_capacity) {
    if (!server || !server->ivr_control) {
        return IVR_ESTATE;
    }
    return ivr_control_adapter_send_media_command(
        server->ivr_control, command, out_worker_id, out_worker_id_capacity);
}


#endif

const room_service_app_config_t *room_service_app_server_get_config(
    room_service_app_server_t *server) {
    return server ? &server->config : NULL;
}

int room_service_app_server_get_stats(room_service_app_server_t *server,
                                      room_service_app_stats_t *stats) {
    if (!server || !stats) {
        return -1;
    }

    memset(stats, 0, sizeof(*stats));
    sync_mutex_lock(&server->mutex);
    stats->running =
        atomic_load_explicit(&server->running, memory_order_acquire);
    stats->room_sync_diagnostic_count = server->room_sync_diagnostic_count;
    stats->call_center_event_count = server->call_center_event_count;
    stats->conference_policy_count = server->conference_policy_count;
    stats->sfu_node_count = server->sfu_node_count;
    sync_mutex_unlock(&server->mutex);
    return 0;
}

int room_service_app_server_get_ivr_metrics(
    room_service_app_server_t *server, room_service_ivr_metrics_t *metrics) {
    if (!server || !metrics) {
        return -1;
    }

    memset(metrics, 0, sizeof(*metrics));
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
    if (server->ivr_control) {
        ivr_control_adapter_stats_t stats;
        ivr_control_adapter_get_stats(server->ivr_control, &stats);
        metrics->enabled = 1;
        metrics->workers = stats.workers;
        metrics->worker_capacity = stats.worker_capacity;
        metrics->worker_high_water = stats.worker_high_water;
        metrics->assignments = stats.assignments;
        metrics->assignment_capacity = stats.assignment_capacity;
        metrics->assignment_high_water = stats.assignment_high_water;
        metrics->dialogs = stats.dialogs;
        metrics->dialog_capacity = stats.dialog_capacity;
        metrics->dialog_high_water = stats.dialog_high_water;
        metrics->lease_expired_total = stats.lease_expired_total;
        metrics->dispatch_timeout_total = stats.dispatch_timeout_total;
        metrics->release_timeout_total = stats.release_timeout_total;
        metrics->request_queue_items = stats.bridge.request_queue_items;
        metrics->request_queue_capacity = stats.bridge.request_queue_capacity;
        metrics->request_queue_high_water =
            stats.bridge.request_queue_high_water;
        metrics->request_queue_drops_total = stats.bridge.request_queue_drops;
        metrics->peer_event_queue_items =
            stats.bridge.peer_event_queue_items;
        metrics->peer_event_queue_capacity =
            stats.bridge.peer_event_queue_capacity;
        metrics->peer_event_queue_high_water =
            stats.bridge.peer_event_queue_high_water;
        metrics->peer_event_queue_drops_total =
            stats.bridge.peer_event_queue_drops;
        metrics->peer_event_queue_overflowed =
            stats.bridge.peer_event_queue_overflowed;
    }
#endif
    return 0;
}

int room_service_app_server_sync_attach_room_on_node(
    room_service_app_server_t *server, const char *node_id, const char *room_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char json[512];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    unsigned int http_status = 0u;
    int written;
    int rc;

    if (!server || !node_id || !room_id) {
        return -1;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }
    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"attach_room\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }
    if (room_service_copy_sfu_route_for_node(
            server, node_id, control_url, sizeof(control_url),
            control_token, sizeof(control_token)) != 0) {
        return -1;
    }
    if (!control_url[0]) {
        return 0;
    }
    rc = room_service_post_sfu_command_to_route(
        server, control_url, control_token, room_id, json, &http_status);
    if (rc != 0 && http_status == 409u) {
        return ROOM_SERVICE_SFU_SYNC_DRAINING;
    }
    return rc;
}

int room_service_app_server_sync_attach_room(room_service_app_server_t *server,
                                             const char *room_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char json[512];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    unsigned int http_status = 0u;
    int written;
    int rc;

    if (!server || !room_id) {
        return -1;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }
    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"attach_room\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }
    if (room_service_copy_sfu_route_for_room(server, room_id, control_url,
                                             sizeof(control_url), control_token,
                                             sizeof(control_token)) != 0) {
        return -1;
    }
    if (!control_url[0]) {
        return 0;
    }
    rc = room_service_post_sfu_command_to_route(
        server, control_url, control_token, room_id, json, &http_status);
    if (rc != 0 && http_status == 409u) {
        return ROOM_SERVICE_SFU_SYNC_DRAINING;
    }
    return rc;
}

int room_service_app_server_sync_detach_room(room_service_app_server_t *server,
                                             const char *room_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char json[512];
    int written;

    if (!server || !room_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"detach_room\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_force_close_room(room_service_app_server_t *server,
                                                  const char *room_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char json[512];
    int written;

    if (!server || !room_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"force_close_room\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_add_session(room_service_app_server_t *server,
                                             const char *room_id,
                                             const char *participant_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_participant[TURBO_PARTICIPANT_ID_MAX * 6];
    char json[1024];
    int written;

    if (!server || !room_id || !participant_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(participant_id, escaped_participant,
                                        sizeof(escaped_participant)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"add_session\","
                       "\"room_id\":\"%s\","
                       "\"participant_id\":\"%s\","
                       "\"session_id\":\"%s\""
                       "}",
                       escaped_room, escaped_participant, escaped_participant);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_remove_session(room_service_app_server_t *server,
                                                const char *room_id,
                                                const char *participant_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_participant[TURBO_PARTICIPANT_ID_MAX * 6];
    char json[1024];
    int written;

    if (!server || !room_id || !participant_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(participant_id, escaped_participant,
                                        sizeof(escaped_participant)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"remove_session\","
                       "\"room_id\":\"%s\","
                       "\"session_id\":\"%s\""
                       "}",
                       escaped_room, escaped_participant);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_set_receiver_bandwidth(
    room_service_app_server_t *server, const char *room_id, const char *participant_id,
    int bandwidth_bps) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_participant[TURBO_PARTICIPANT_ID_MAX * 6];
    char json[1024];
    int written;

    if (!server || !room_id || !participant_id || bandwidth_bps < 0 ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(participant_id, escaped_participant,
                                        sizeof(escaped_participant)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"set_receiver_bandwidth\","
                       "\"room_id\":\"%s\","
                       "\"participant_id\":\"%s\","
                       "\"bandwidth_bps\":%d"
                       "}",
                       escaped_room, escaped_participant, bandwidth_bps);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_set_track_subscription(
    room_service_app_server_t *server, const char *room_id,
    const char *receiver_participant_id, const char *track_id, int enabled,
    turbo_room_video_layer_t max_layer) {
    turbo_room_subscription_summary_t subscription;

    memset(&subscription, 0, sizeof(subscription));
    room_service_copy_string(subscription.subscriber_participant_id,
                             sizeof(subscription.subscriber_participant_id),
                             receiver_participant_id);
    room_service_copy_string(subscription.track_id, sizeof(subscription.track_id),
                             track_id);
    subscription.enabled = enabled ? 1 : 0;
    subscription.preferred_layer = max_layer;
    subscription.target_layer = max_layer;
    subscription.muted = enabled ? 0 : 1;
    return room_service_app_server_sync_apply_track_subscription(server, room_id,
                                                                 &subscription);
}

int room_service_app_server_sync_apply_track_subscription(
    room_service_app_server_t *server, const char *room_id,
    const turbo_room_subscription_summary_t *subscription) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_receiver[TURBO_PARTICIPANT_ID_MAX * 6];
    char escaped_track[TURBO_TRACK_ID_MAX * 6];
    char escaped_policy[TURBO_POLICY_SOURCE_MAX * 6];
    char json[2048];
    const char *preferred_layer_name;
    const char *target_layer_name;
    const char *max_layer_name;
    turbo_room_video_layer_t max_layer;
    int written;

    if (!server || !room_id || !subscription ||
        !subscription->subscriber_participant_id[0] || !subscription->track_id[0]) {
        return -1;
    }

    max_layer = room_service_resolve_subscription_max_layer(subscription);
    if (max_layer < TURBO_ROOM_VIDEO_LAYER_NONE ||
        max_layer > TURBO_ROOM_VIDEO_LAYER_HIGH) {
        return -1;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(subscription->subscriber_participant_id,
                                        escaped_receiver,
                                        sizeof(escaped_receiver)) != 0 ||
        room_service_escape_json_string(subscription->track_id, escaped_track,
                                        sizeof(escaped_track)) != 0 ||
        room_service_escape_json_string(subscription->policy_source,
                                        escaped_policy,
                                        sizeof(escaped_policy)) != 0) {
        return -1;
    }
    preferred_layer_name = room_service_video_layer_name(subscription->preferred_layer);
    target_layer_name = room_service_video_layer_name(subscription->target_layer);
    max_layer_name = room_service_video_layer_name(max_layer);

    if (escaped_policy[0] != '\0') {
        written = snprintf(json, sizeof(json),
                           "{"
                           "\"type\":\"set_track_subscription\","
                           "\"room_id\":\"%s\","
                           "\"receiver_participant_id\":\"%s\","
                           "\"track_id\":\"%s\","
                           "\"enabled\":%s,"
                           "\"priority\":%d,"
                           "\"preferred_layer\":\"%s\","
                           "\"target_layer\":\"%s\","
                           "\"muted\":%s,"
                           "\"policy_source\":\"%s\","
                           "\"max_layer\":\"%s\""
                           "}",
                           escaped_room, escaped_receiver, escaped_track,
                           subscription->enabled ? "true" : "false",
                           subscription->priority,
                           preferred_layer_name,
                           target_layer_name,
                           subscription->muted ? "true" : "false",
                           escaped_policy,
                           max_layer_name);
    } else {
        written = snprintf(json, sizeof(json),
                           "{"
                           "\"type\":\"set_track_subscription\","
                           "\"room_id\":\"%s\","
                           "\"receiver_participant_id\":\"%s\","
                           "\"track_id\":\"%s\","
                           "\"enabled\":%s,"
                           "\"priority\":%d,"
                           "\"preferred_layer\":\"%s\","
                           "\"target_layer\":\"%s\","
                           "\"muted\":%s,"
                           "\"max_layer\":\"%s\""
                           "}",
                           escaped_room, escaped_receiver, escaped_track,
                           subscription->enabled ? "true" : "false",
                           subscription->priority,
                           preferred_layer_name,
                           target_layer_name,
                           subscription->muted ? "true" : "false",
                           max_layer_name);
    }
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_start_recording(room_service_app_server_t *server,
                                                 const char *room_id,
                                                 const char *recording_id,
                                                 const char *mode) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_recording[TURBO_RECORDING_ID_MAX * 6];
    char escaped_mode[TURBO_RECORDING_MODE_MAX * 6];
    char json[1536];
    int written;

    if (!server || !room_id || !recording_id || !mode ||
        room_service_call_room_protected(server->service, room_id) ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(recording_id, escaped_recording,
                                        sizeof(escaped_recording)) != 0 ||
        room_service_escape_json_string(mode, escaped_mode,
                                        sizeof(escaped_mode)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"start_recording\","
                       "\"room_id\":\"%s\","
                       "\"recording_id\":\"%s\","
                       "\"mode\":\"%s\""
                       "}",
                       escaped_room, escaped_recording, escaped_mode);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_stop_recording(room_service_app_server_t *server,
                                                const char *room_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char json[512];
    int written;

    if (!server || !room_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"stop_recording\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_ensure_recording(
    room_service_app_server_t *server, const char *room_id,
    const char *recording_id, const char *mode, int *started) {
    room_service_sfu_recording_status_t status;

    if (started) {
        *started = 0;
    }
    if (!server || !room_id || !recording_id || !recording_id[0] ||
        !mode || !mode[0]) {
        return -1;
    }

    memset(&status, 0, sizeof(status));
    if (room_service_app_server_fetch_recording_status(server, room_id,
                                                       &status) != 0) {
        return -1;
    }

    if (status.found && status.active) {
        if (strcmp(status.recording_id, recording_id) == 0 &&
            strcmp(status.mode, mode) == 0) {
            return 0;
        }
        if (room_service_app_server_sync_stop_recording(server, room_id) != 0) {
            return -1;
        }
    }

    if (room_service_app_server_sync_start_recording(server, room_id,
                                                     recording_id, mode) != 0) {
        return -1;
    }
    if (started) {
        *started = 1;
    }
    return 0;
}

int room_service_app_server_sync_register_track(room_service_app_server_t *server,
                                                const char *room_id,
                                                const turbo_room_track_summary_t *track) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_owner[TURBO_PARTICIPANT_ID_MAX * 6];
    char escaped_track[TURBO_TRACK_ID_MAX * 6];
    char escaped_codec[TURBO_CODEC_NAME_MAX * 6];
    char json[2048];
    int written;
    int i;

    if (!server || !room_id || !track || track->main_ssrc == 0 ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(track->owner_participant_id,
                                        escaped_owner,
                                        sizeof(escaped_owner)) != 0 ||
        room_service_escape_json_string(track->track_id, escaped_track,
                                        sizeof(escaped_track)) != 0 ||
        room_service_escape_json_string(track->codec_name, escaped_codec,
                                        sizeof(escaped_codec)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"register_published_track\","
                       "\"room_id\":\"%s\","
                       "\"participant_id\":\"%s\","
                       "\"track_id\":\"%s\","
                       "\"kind\":\"%s\","
                       "\"codec_name\":\"%s\","
                       "\"main_ssrc\":%u,"
                       "\"layer_ssrcs\":[",
                       escaped_room, escaped_owner, escaped_track,
                       track->kind == TURBO_ROOM_TRACK_AUDIO ? "audio" : "video",
                       escaped_codec,
                       (unsigned)track->main_ssrc);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    for (i = 0; i < track->layer_count && i < 3; ++i) {
        int rc = snprintf(json + written, sizeof(json) - (size_t)written,
                          "%s%u", i == 0 ? "" : ",",
                          (unsigned)track->layer_ssrcs[i]);
        if (rc < 0 || rc >= (int)(sizeof(json) - (size_t)written)) {
            return -1;
        }
        written += rc;
    }

    if (track->layer_count <= 0) {
        int rc = snprintf(json + written, sizeof(json) - (size_t)written, "%u",
                          (unsigned)track->main_ssrc);
        if (rc < 0 || rc >= (int)(sizeof(json) - (size_t)written)) {
            return -1;
        }
        written += rc;
    }

    if (snprintf(json + written, sizeof(json) - (size_t)written, "]}")
        >= (int)(sizeof(json) - (size_t)written)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

int room_service_app_server_sync_unregister_track(room_service_app_server_t *server,
                                                  const char *room_id,
                                                  const char *track_id) {
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_track[TURBO_TRACK_ID_MAX * 6];
    char json[1024];
    int written;

    if (!server || !room_id || !track_id ||
        room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(track_id, escaped_track,
                                        sizeof(escaped_track)) != 0) {
        return -1;
    }

    written = snprintf(json, sizeof(json),
                       "{"
                       "\"type\":\"unregister_published_track\","
                       "\"room_id\":\"%s\","
                       "\"track_id\":\"%s\""
                       "}",
                       escaped_room, escaped_track);
    if (written < 0 || written >= (int)sizeof(json)) {
        return -1;
    }

    return room_service_post_sfu_command(server, room_id, json);
}

static int room_service_sync_replay_room_state_internal(
    room_service_app_server_t *server, const char *room_id, int skip_attach,
    room_service_sfu_replay_stats_t *out_stats) {
    turbo_room_service_t *service;
    turbo_room_summary_t room_summary;
    room_service_sfu_replay_stats_t stats;
    int i;

    memset(&stats, 0, sizeof(stats));

    if (!server || !room_id) {
        return -1;
    }

    service = room_service_app_server_get_service(server);
    if (!service ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0) {
        return -1;
    }

    if (!skip_attach) {
        int attach_rc = room_service_app_server_sync_attach_room(server, room_id);
        if (attach_rc != 0) {
            return attach_rc;
        }
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        int effective_bandwidth_bps = 0;

        if (turbo_room_service_get_participant_summary_at(service, room_id, i,
                                                          &participant_summary) != 0) {
            return -1;
        }

        if (participant_summary.call_generation) continue;
        if (room_service_app_server_sync_add_session(server, room_id,
                                                     participant_summary.participant_id) != 0) {
            return -1;
        }
        stats.participants_replayed++;

        if (turbo_room_service_get_effective_receiver_bandwidth(
                service, room_id, participant_summary.participant_id,
                &effective_bandwidth_bps, NULL) != 0) {
            return -1;
        }

        if (room_service_app_server_sync_set_receiver_bandwidth(
                server, room_id, participant_summary.participant_id,
                effective_bandwidth_bps) != 0) {
            return -1;
        }
        stats.receiver_bandwidths_replayed++;
    }

    for (i = 0; i < room_summary.published_track_count; ++i) {
        turbo_room_track_summary_t track_summary;

        if (turbo_room_service_get_track_summary_at(service, room_id, i, &track_summary) != 0) {
            return -1;
        }

        if (track_summary.main_ssrc == 0) {
            stats.skipped_items++;
            continue;
        }

        if (room_service_app_server_sync_register_track(server, room_id, &track_summary) != 0) {
            return -1;
        }
        stats.tracks_replayed++;
    }

    for (i = 0; i < room_summary.subscription_count; ++i) {
        turbo_room_subscription_summary_t subscription_summary;
        turbo_room_track_summary_t track_summary;

        if (turbo_room_service_get_subscription_summary_at(service, room_id, i,
                                                           &subscription_summary) != 0) {
            return -1;
        }

        if (turbo_room_service_get_track_summary(service, room_id, subscription_summary.track_id,
                                                 &track_summary) != 0 ||
            track_summary.main_ssrc == 0) {
            stats.skipped_items++;
            continue;
        }

        if (track_summary.muted) {
            subscription_summary.muted = 1;
        }
        if (room_service_app_server_sync_apply_track_subscription(
                server, room_id, &subscription_summary) != 0) {
            return -1;
        }
        stats.subscriptions_replayed++;
    }

    if (room_summary.recording_state == TURBO_ROOM_RECORDING_ACTIVE) {
        int recording_started = 0;

        if (room_summary.recording_id[0] == '\0' ||
            room_summary.recording_mode[0] == '\0' ||
            stats.tracks_replayed == 0) {
            stats.skipped_items++;
        } else if (room_service_app_server_sync_ensure_recording(
                       server, room_id, room_summary.recording_id,
                       room_summary.recording_mode, &recording_started) != 0) {
            return -1;
        } else if (recording_started) {
            stats.recordings_replayed++;
        }
    }

    if (out_stats) {
        *out_stats = stats;
    }
    return 0;
}

int room_service_app_server_sync_replay_room_state(
    room_service_app_server_t *server, const char *room_id,
    room_service_sfu_replay_stats_t *out_stats) {
    return room_service_sync_replay_room_state_internal(server, room_id, 0,
                                                        out_stats);
}

int room_service_app_server_sync_replay_room_state_attached(
    room_service_app_server_t *server, const char *room_id,
    room_service_sfu_replay_stats_t *out_stats) {
    return room_service_sync_replay_room_state_internal(server, room_id, 1,
                                                        out_stats);
}

int room_service_app_server_sync_resync_room(
    room_service_app_server_t *server, const char *room_id,
    room_service_sfu_replay_stats_t *out_stats) {
    turbo_room_service_t *service;
    turbo_room_summary_t room_summary;

    if (out_stats) {
        memset(out_stats, 0, sizeof(*out_stats));
    }

    if (!server || !room_id) {
        return -1;
    }

    service = room_service_app_server_get_service(server);
    if (!service ||
        turbo_room_service_get_room_summary(service, room_id, &room_summary) != 0 ||
        room_summary.assigned_sfu_node[0] == '\0') {
        return -1;
    }

    if (room_service_app_server_sync_force_close_room(server, room_id) != 0) {
        return -1;
    }

    return room_service_app_server_sync_replay_room_state(server, room_id,
                                                          out_stats);
}

int room_service_app_server_fetch_track_subscription(
    room_service_app_server_t *server, const char *room_id,
    const char *receiver_participant_id, const char *track_id,
    room_service_sfu_track_subscription_t *subscription) {
    turbo_transport_t *client;
    chttp_response *response;
    json_value_t *root = NULL;
    json_value_t *track_subscription;
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_receiver[TURBO_PARTICIPANT_ID_MAX * 6];
    char escaped_track[TURBO_TRACK_ID_MAX * 6];
    char command_json[1536];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    int written;

    if (!subscription) {
        return -1;
    }

    memset(subscription, 0, sizeof(*subscription));
    if (!server || !room_id || !receiver_participant_id || !track_id) {
        return 0;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(receiver_participant_id,
                                        escaped_receiver,
                                        sizeof(escaped_receiver)) != 0 ||
        room_service_escape_json_string(track_id, escaped_track,
                                        sizeof(escaped_track)) != 0) {
        return -1;
    }

    if (room_service_copy_sfu_route_for_room(server, room_id, control_url,
                                             sizeof(control_url), control_token,
                                             sizeof(control_token)) != 0) {
        return -1;
    }
    if (control_url[0] == '\0') {
        return 0;
    }

    written = snprintf(command_json, sizeof(command_json),
                       "{"
                       "\"type\":\"get_track_subscription\","
                       "\"room_id\":\"%s\","
                       "\"receiver_participant_id\":\"%s\","
                       "\"track_id\":\"%s\""
                       "}",
                       escaped_room, escaped_receiver, escaped_track);
    if (written < 0 || written >= (int)sizeof(command_json)) {
        return -1;
    }

    client = room_service_create_sfu_client_for_route(
        server, control_url, control_token);
    if (!client) {
        return -1;
    }

    response = room_service_http_post_json(client, "/api/v1/commands",
                                           command_json);
    if (!response) {
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    if (response->status_code == 404) {
        subscription->available = 1;
        room_service_http_response_free(response);
        return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
    }

    if (response->status_code < 200u || response->status_code >= 300u ||
        !room_service_http_response_is_json(response)) {
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    root = room_service_http_response_parse_json(response);
    if (!root || json_type(root) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    track_subscription = json_object_get(root, "track_subscription");
    if (!track_subscription || json_type(track_subscription) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    subscription->available = 1;
    subscription->found = 1;
    subscription->enabled =
        room_service_json_bool_field(track_subscription, "enabled", 0);
    subscription->priority = json_get_int(track_subscription, "priority", 0);
    subscription->preferred_layer = room_service_parse_video_layer(
        room_service_json_string_field(track_subscription, "preferred_layer"));
    subscription->target_layer = room_service_parse_video_layer(
        room_service_json_string_field(track_subscription, "target_layer"));
    subscription->muted =
        room_service_json_bool_field(track_subscription, "muted", 0);
    subscription->max_layer = room_service_parse_video_layer(
        room_service_json_string_field(track_subscription, "max_layer"));

    if (room_service_json_string_field(track_subscription, "receiver_participant_id")) {
        strncpy(subscription->receiver_participant_id,
                room_service_json_string_field(track_subscription,
                                               "receiver_participant_id"),
                sizeof(subscription->receiver_participant_id) - 1);
    }
    if (room_service_json_string_field(track_subscription, "sender_participant_id")) {
        strncpy(subscription->sender_participant_id,
                room_service_json_string_field(track_subscription,
                                               "sender_participant_id"),
                sizeof(subscription->sender_participant_id) - 1);
    }
    if (room_service_json_string_field(track_subscription, "track_id")) {
        strncpy(subscription->track_id,
                room_service_json_string_field(track_subscription, "track_id"),
                sizeof(subscription->track_id) - 1);
    }
    if (room_service_json_string_field(track_subscription, "policy_source")) {
        strncpy(subscription->policy_source,
                room_service_json_string_field(track_subscription, "policy_source"),
                sizeof(subscription->policy_source) - 1);
    }

    json_free(root);

    root = NULL;
    room_service_http_response_free(response);
    return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
}

int room_service_app_server_fetch_participant_stats(
    room_service_app_server_t *server, const char *room_id, const char *participant_id,
    room_service_sfu_participant_stats_t *stats) {
    turbo_transport_t *client;
    chttp_response *response;
    json_value_t *root = NULL;
    json_value_t *participant_stats;
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char escaped_participant[TURBO_PARTICIPANT_ID_MAX * 6];
    char command_json[1024];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    int written;

    if (!stats) {
        return -1;
    }

    memset(stats, 0, sizeof(*stats));
    if (!server || !room_id || !participant_id) {
        return 0;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0 ||
        room_service_escape_json_string(participant_id, escaped_participant,
                                        sizeof(escaped_participant)) != 0) {
        return -1;
    }

    if (room_service_copy_sfu_route_for_room(server, room_id, control_url,
                                             sizeof(control_url), control_token,
                                             sizeof(control_token)) != 0) {
        return -1;
    }
    if (control_url[0] == '\0') {
        return 0;
    }

    written = snprintf(command_json, sizeof(command_json),
                       "{"
                       "\"type\":\"get_participant_stats\","
                       "\"room_id\":\"%s\","
                       "\"participant_id\":\"%s\""
                       "}",
                       escaped_room, escaped_participant);
    if (written < 0 || written >= (int)sizeof(command_json)) {
        return -1;
    }

    client = room_service_create_sfu_client_for_route(
        server, control_url, control_token);
    if (!client) {
        return -1;
    }

    response = room_service_http_post_json(client, "/api/v1/commands",
                                           command_json);
    if (!response) {
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    if (response->status_code == 404) {
        stats->available = 1;
        room_service_http_response_free(response);
        return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
    }

    if (response->status_code < 200u || response->status_code >= 300u ||
        !room_service_http_response_is_json(response)) {
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    root = room_service_http_response_parse_json(response);
    if (!root || json_type(root) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    participant_stats = json_object_get(root, "participant_stats");
    if (!participant_stats || json_type(participant_stats) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    stats->available = 1;
    stats->found = 1;
    if (room_service_json_string_field(participant_stats, "participant_id")) {
        strncpy(stats->participant_id,
                room_service_json_string_field(participant_stats, "participant_id"),
                sizeof(stats->participant_id) - 1);
    }
    stats->stream_count = json_get_int(participant_stats, "stream_count", 0);
    stats->available_bandwidth =
        json_get_int(participant_stats, "available_bandwidth", 0);
    stats->packets_sent =
        room_service_json_int64_field(participant_stats, "packets_sent", 0);
    stats->bytes_sent =
        room_service_json_int64_field(participant_stats, "bytes_sent", 0);
    stats->packets_received =
        room_service_json_int64_field(participant_stats, "packets_received", 0);
    stats->bytes_received =
        room_service_json_int64_field(participant_stats, "bytes_received", 0);

    json_free(root);

    root = NULL;
    room_service_http_response_free(response);
    return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
}

int room_service_app_server_fetch_recording_status(
    room_service_app_server_t *server, const char *room_id,
    room_service_sfu_recording_status_t *status) {
    turbo_transport_t *client;
    chttp_response *response;
    json_value_t *root = NULL;
    json_value_t *recording_status;
    char escaped_room[TURBO_ROOM_ID_MAX * 6];
    char command_json[512];
    char control_url[ROOM_SERVICE_SFU_CONTROL_URL_MAX];
    char control_token[ROOM_SERVICE_SFU_CONTROL_TOKEN_MAX];
    int written;

    if (!status) {
        return -1;
    }

    memset(status, 0, sizeof(*status));
    if (!server || !room_id) {
        return 0;
    }
    if (room_service_escape_json_string(room_id, escaped_room,
                                        sizeof(escaped_room)) != 0) {
        return -1;
    }

    if (room_service_copy_sfu_route_for_room(server, room_id, control_url,
                                             sizeof(control_url), control_token,
                                             sizeof(control_token)) != 0) {
        return -1;
    }
    if (control_url[0] == '\0') {
        return 0;
    }

    written = snprintf(command_json, sizeof(command_json),
                       "{"
                       "\"type\":\"get_recording_status\","
                       "\"room_id\":\"%s\""
                       "}",
                       escaped_room);
    if (written < 0 || written >= (int)sizeof(command_json)) {
        return -1;
    }

    client = room_service_create_sfu_client_for_route(
        server, control_url, control_token);
    if (!client) {
        return -1;
    }

    response = room_service_http_post_json(client, "/api/v1/commands",
                                           command_json);
    if (!response) {
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    if (response->status_code == 404) {
        status->available = 1;
        room_service_http_response_free(response);
        return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
    }

    if (response->status_code < 200u || response->status_code >= 300u ||
        !room_service_http_response_is_json(response)) {
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    root = room_service_http_response_parse_json(response);
    if (!root || json_type(root) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    recording_status = json_object_get(root, "recording_status");
    if (!recording_status || json_type(recording_status) != JSON_OBJECT) {
        json_free(root);
        root = NULL;
        room_service_http_response_free(response);
        (void)room_service_release_sfu_http_client(server, client);
        return -1;
    }

    status->available = 1;
    status->found = 1;
    status->active = room_service_json_bool_field(recording_status, "active", 0);
    status->track_count = json_get_int(recording_status, "track_count", 0);
    room_service_copy_string(status->room_id, sizeof(status->room_id),
                             room_service_json_string_field(recording_status, "room_id"));
    room_service_copy_string(
        status->recording_id, sizeof(status->recording_id),
        room_service_json_string_field(recording_status, "recording_id"));
    room_service_copy_string(status->mode, sizeof(status->mode),
                             room_service_json_string_field(recording_status, "mode"));

    json_free(root);

    root = NULL;
    room_service_http_response_free(response);
    return room_service_release_sfu_http_client(server, client) == 0 ? 0 : -1;
}

int room_service_app_server_record_room_sync(
    room_service_app_server_t *server, const char *room_id, const char *operation,
    const room_service_sfu_replay_stats_t *stats, const char *warning_code,
    const char *warning_message) {
    room_service_room_sync_diagnostic_t *diagnostic;
    int rc = -1;

    if (!server || !room_id || !operation || !stats) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    diagnostic = room_service_find_room_sync_diagnostic(server, room_id);
    if (!diagnostic) {
        if (room_service_ensure_capacity((void **)&server->room_sync_diagnostics,
                                         &server->room_sync_diagnostic_capacity,
                                         sizeof(*server->room_sync_diagnostics),
                                         server->room_sync_diagnostic_count + 1) != 0) {
            goto out;
        }

        diagnostic = &server->room_sync_diagnostics[server->room_sync_diagnostic_count++];
        memset(diagnostic, 0, sizeof(*diagnostic));
    }

    diagnostic->available = 1;
    room_service_copy_string(diagnostic->room_id, sizeof(diagnostic->room_id), room_id);
    room_service_copy_string(diagnostic->operation, sizeof(diagnostic->operation), operation);
    diagnostic->replay_stats = *stats;
    diagnostic->had_warning = (warning_code && warning_message) ? 1 : 0;
    room_service_copy_string(diagnostic->warning_code, sizeof(diagnostic->warning_code),
                             warning_code);
    room_service_copy_string(diagnostic->warning_message,
                             sizeof(diagnostic->warning_message), warning_message);
    diagnostic->sequence = ++server->room_sync_sequence;
    rc = 0;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

int room_service_app_server_get_room_sync_diagnostic(
    room_service_app_server_t *server, const char *room_id,
    room_service_room_sync_diagnostic_t *diagnostic) {
    room_service_room_sync_diagnostic_t *stored;

    if (!server || !room_id || !diagnostic) {
        return -1;
    }

    memset(diagnostic, 0, sizeof(*diagnostic));
    sync_mutex_lock(&server->mutex);
    stored = room_service_find_room_sync_diagnostic(server, room_id);
    if (!stored) {
        sync_mutex_unlock(&server->mutex);
        return -1;
    }

    *diagnostic = *stored;
    sync_mutex_unlock(&server->mutex);
    return 0;
}

int room_service_app_server_record_call_center_event(
    room_service_app_server_t *server, const char *room_id, const char *event_type,
    const char *participant_id, const char *peer_participant_id, const char *state,
    const char *detail) {
    room_service_call_center_event_t *event;
    int rc = -1;

    if (!server || !room_id || !room_id[0] || !event_type || !event_type[0]) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    if (room_service_ensure_capacity((void **)&server->call_center_events,
                                     &server->call_center_event_capacity,
                                     sizeof(*server->call_center_events),
                                     server->call_center_event_count + 1) != 0) {
        goto out;
    }

    event = &server->call_center_events[server->call_center_event_count++];
    memset(event, 0, sizeof(*event));
    event->available = 1;
    room_service_copy_string(event->room_id, sizeof(event->room_id), room_id);
    room_service_copy_string(event->event_type, sizeof(event->event_type), event_type);
    room_service_copy_string(event->participant_id, sizeof(event->participant_id),
                             participant_id);
    room_service_copy_string(event->peer_participant_id,
                             sizeof(event->peer_participant_id), peer_participant_id);
    room_service_copy_string(event->state, sizeof(event->state), state);
    room_service_copy_string(event->detail, sizeof(event->detail), detail);
    event->sequence = ++server->call_center_event_sequence;
    room_service_prune_call_center_events_locked(server);
    rc = 0;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

int room_service_app_server_list_call_center_events(
    room_service_app_server_t *server, const char *room_id, int64_t after_sequence,
    int limit, room_service_call_center_event_t *events, int event_capacity,
    int *out_count, int64_t *out_latest_sequence) {
    int count = 0;
    int i;

    if (out_count) {
        *out_count = 0;
    }
    if (out_latest_sequence) {
        *out_latest_sequence = 0;
    }
    if (!server || !room_id || !events || event_capacity <= 0 || limit < 0) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    if (limit == 0 || limit > event_capacity) {
        limit = event_capacity;
    }

    for (i = 0; i < server->call_center_event_count; ++i) {
        room_service_call_center_event_t *event = &server->call_center_events[i];

        if (!event->available || strcmp(event->room_id, room_id) != 0) {
            continue;
        }
        if (event->sequence > after_sequence) {
            if (count < limit) {
                events[count++] = *event;
            }
        }
        if (out_latest_sequence && event->sequence > *out_latest_sequence) {
            *out_latest_sequence = event->sequence;
        }
    }

    sync_mutex_unlock(&server->mutex);

    if (out_count) {
        *out_count = count;
    }
    return 0;
}

int room_service_app_server_set_conference_layout_mode(
    room_service_app_server_t *server, const char *room_id, const char *layout_mode) {
    room_service_conference_policy_t *policy;
    const char *normalized_layout;
    int rc = -1;

    if (!server || !room_id || !room_service_layout_mode_is_valid(layout_mode) ||
        !room_service_room_exists(server, room_id)) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    policy = room_service_get_or_create_conference_policy_locked(server, room_id);
    if (!policy) {
        goto out;
    }

    normalized_layout = room_service_normalize_layout_mode(layout_mode);
    if (strcmp(policy->layout_mode, normalized_layout) == 0) {
        rc = 0;
        goto out;
    }

    if (turbo_room_service_set_layout_mode(server->service, room_id,
                                           room_service_layout_mode_to_core(
                                               normalized_layout)) != 0) {
        goto out;
    }

    room_service_copy_string(policy->layout_mode, sizeof(policy->layout_mode),
                             normalized_layout);
    policy->version = ++server->conference_policy_sequence;
    rc = 0;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

int room_service_app_server_set_conference_active_speaker(
    room_service_app_server_t *server, const char *room_id, const char *participant_id) {
    room_service_conference_policy_t *policy;
    const char *normalized_participant_id = participant_id ? participant_id : "";
    int rc = -1;

    if (!server || !room_id || !room_service_room_exists(server, room_id)) {
        return -1;
    }

    if (normalized_participant_id[0] != '\0' &&
        !room_service_participant_exists(server, room_id, normalized_participant_id)) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    policy = room_service_get_or_create_conference_policy_locked(server, room_id);
    if (!policy) {
        goto out;
    }

    if (strcmp(policy->active_speaker_participant_id, normalized_participant_id) == 0) {
        rc = 0;
        goto out;
    }

    if (turbo_room_service_set_active_speaker(
            server->service, room_id,
            normalized_participant_id[0] != '\0' ? normalized_participant_id : NULL) != 0) {
        goto out;
    }

    room_service_copy_string(policy->active_speaker_participant_id,
                             sizeof(policy->active_speaker_participant_id),
                             normalized_participant_id);
    policy->version = ++server->conference_policy_sequence;
    rc = 0;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

int room_service_app_server_set_conference_pin(room_service_app_server_t *server,
                                               const char *room_id,
                                               const char *participant_id) {
    room_service_conference_policy_t *policy;
    const char *normalized_participant_id = participant_id ? participant_id : "";
    int rc = -1;

    if (!server || !room_id || !room_service_room_exists(server, room_id)) {
        return -1;
    }

    if (normalized_participant_id[0] != '\0' &&
        !room_service_participant_exists(server, room_id, normalized_participant_id)) {
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    policy = room_service_get_or_create_conference_policy_locked(server, room_id);
    if (!policy) {
        goto out;
    }

    if (strcmp(policy->pinned_participant_id, normalized_participant_id) == 0) {
        rc = 0;
        goto out;
    }

    if (turbo_room_service_pin_participant(
            server->service, room_id,
            normalized_participant_id[0] != '\0' ? normalized_participant_id : NULL) != 0) {
        goto out;
    }

    room_service_copy_string(policy->pinned_participant_id,
                             sizeof(policy->pinned_participant_id),
                             normalized_participant_id);
    policy->version = ++server->conference_policy_sequence;
    rc = 0;

out:
    sync_mutex_unlock(&server->mutex);
    return rc;
}

int room_service_app_server_get_conference_policy(
    room_service_app_server_t *server, const char *room_id,
    room_service_conference_policy_t *policy) {
    if (!policy) {
        return -1;
    }

    return room_service_fill_conference_policy(server, room_id, policy);
}

int room_service_app_server_apply_conference_policy(
    room_service_app_server_t *server, const char *room_id,
    room_service_conference_policy_apply_result_t *result) {
    turbo_room_summary_t room_summary;
    room_service_conference_policy_t policy;
    room_service_policy_subscription_t *desired_subscriptions = NULL;
    room_service_policy_subscription_t *stale_subscriptions = NULL;
    int desired_count = 0;
    int desired_capacity = 0;
    int stale_count = 0;
    int stale_capacity = 0;
    int i;

    if (result) {
        memset(result, 0, sizeof(*result));
    }

    if (!server || !server->service || !room_id ||
        turbo_room_service_get_room_summary(server->service, room_id, &room_summary) != 0 ||
        room_service_fill_conference_policy(server, room_id, &policy) != 0) {
        return -1;
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        int j;

        if (turbo_room_service_get_participant_summary_at(server->service, room_id, i,
                                                          &participant_summary) != 0) {
            free(desired_subscriptions);
            return -1;
        }

        for (j = 0; j < room_summary.published_track_count; ++j) {
            turbo_room_track_summary_t track_summary;
            room_service_policy_subscription_t desired;

            if (turbo_room_service_get_track_summary_at(server->service, room_id, j,
                                                        &track_summary) != 0) {
                free(desired_subscriptions);
                return -1;
            }

            if (strcmp(participant_summary.participant_id,
                       track_summary.owner_participant_id) == 0) {
                continue;
            }

            room_service_build_policy_subscription(&policy, &track_summary,
                                                   participant_summary.participant_id,
                                                   &desired);
            if (room_service_ensure_capacity((void **)&desired_subscriptions, &desired_capacity,
                                             sizeof(*desired_subscriptions),
                                             desired_count + 1) != 0) {
                free(desired_subscriptions);
                return -1;
            }
            desired_subscriptions[desired_count++] = desired;
        }
    }

    for (i = 0; i < desired_count; ++i) {
        turbo_room_subscription_summary_t existing_summary;
        turbo_room_subscription_config_t config;
        const char *warning_code = NULL;
        const char *warning_message = NULL;
        int already_matches = 0;

        memset(&config, 0, sizeof(config));
        if (turbo_room_service_get_subscription_summary(server->service, room_id,
                                                        desired_subscriptions[i]
                                                            .subscriber_participant_id,
                                                        desired_subscriptions[i].track_id,
                                                        &existing_summary) == 0) {
            already_matches = room_service_desired_subscription_matches(
                &existing_summary, &desired_subscriptions[i]);
        }

        if (already_matches) {
            continue;
        }

        config.subscriber_participant_id =
            desired_subscriptions[i].subscriber_participant_id;
        config.track_id = desired_subscriptions[i].track_id;
        config.enabled = desired_subscriptions[i].enabled;
        config.priority = desired_subscriptions[i].priority;
        config.preferred_layer = desired_subscriptions[i].preferred_layer;
        config.target_layer = desired_subscriptions[i].target_layer;
        config.muted = desired_subscriptions[i].muted;
        config.policy_source = desired_subscriptions[i].policy_source;

        if (turbo_room_service_set_subscription(server->service, room_id, &config) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        if (result) {
            result->subscriptions_applied++;
        }

        if (room_summary.assigned_sfu_node[0] != '\0') {
            turbo_room_subscription_summary_t applied_summary;
            if (turbo_room_service_get_subscription_summary(
                    server->service, room_id, config.subscriber_participant_id,
                    config.track_id, &applied_summary) != 0 ||
                room_service_app_server_sync_apply_track_subscription(
                    server, room_id, &applied_summary) != 0) {
                warning_code = "SFU_SYNC_FAILED";
                warning_message =
                    "conference policy committed locally; set_track_subscription was not forwarded to sfu node";
            }
            room_service_capture_policy_warning(result, warning_code, warning_message);
        }
    }

    if (turbo_room_service_get_room_summary(server->service, room_id, &room_summary) != 0) {
        free(stale_subscriptions);
        free(desired_subscriptions);
        return -1;
    }

    for (i = 0; i < room_summary.subscription_count; ++i) {
        turbo_room_subscription_summary_t subscription_summary;

        if (turbo_room_service_get_subscription_summary_at(server->service, room_id, i,
                                                           &subscription_summary) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        if (!room_service_policy_has_managed_source(subscription_summary.policy_source) ||
            room_service_policy_has_desired_subscription(
                desired_subscriptions, desired_count,
                subscription_summary.subscriber_participant_id,
                subscription_summary.track_id)) {
            continue;
        }

        if (room_service_ensure_capacity((void **)&stale_subscriptions, &stale_capacity,
                                         sizeof(*stale_subscriptions),
                                         stale_count + 1) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        memset(&stale_subscriptions[stale_count], 0, sizeof(stale_subscriptions[stale_count]));
        room_service_copy_string(stale_subscriptions[stale_count].subscriber_participant_id,
                                 sizeof(stale_subscriptions[stale_count]
                                            .subscriber_participant_id),
                                 subscription_summary.subscriber_participant_id);
        room_service_copy_string(stale_subscriptions[stale_count].track_id,
                                 sizeof(stale_subscriptions[stale_count].track_id),
                                 subscription_summary.track_id);
        stale_count++;
    }

    for (i = 0; i < stale_count; ++i) {
        if (turbo_room_service_remove_subscription(
                server->service, room_id,
                stale_subscriptions[i].subscriber_participant_id,
                stale_subscriptions[i].track_id) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        if (result) {
            result->subscriptions_removed++;
        }

        if (room_summary.assigned_sfu_node[0] != '\0') {
            turbo_room_subscription_summary_t disabled_summary;

            memset(&disabled_summary, 0, sizeof(disabled_summary));
            room_service_copy_string(disabled_summary.subscriber_participant_id,
                                     sizeof(disabled_summary.subscriber_participant_id),
                                     stale_subscriptions[i].subscriber_participant_id);
            room_service_copy_string(disabled_summary.track_id,
                                     sizeof(disabled_summary.track_id),
                                     stale_subscriptions[i].track_id);
            disabled_summary.enabled = 0;
            disabled_summary.muted = 1;
            disabled_summary.preferred_layer = TURBO_ROOM_VIDEO_LAYER_NONE;
            disabled_summary.target_layer = TURBO_ROOM_VIDEO_LAYER_NONE;
            if (room_service_app_server_sync_apply_track_subscription(
                    server, room_id, &disabled_summary) != 0) {
                room_service_capture_policy_warning(
                    result, "SFU_SYNC_FAILED",
                    "conference policy committed locally; track unsubscribe was not forwarded to sfu node");
            }
        }
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        int effective_bandwidth_bps = 0;
        int is_explicit_bandwidth = 0;

        if (turbo_room_service_get_participant_summary_at(server->service, room_id, i,
                                                          &participant_summary) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        if (turbo_room_service_get_effective_receiver_bandwidth(
                server->service, room_id, participant_summary.participant_id,
                &effective_bandwidth_bps, &is_explicit_bandwidth) != 0) {
            free(stale_subscriptions);
            free(desired_subscriptions);
            return -1;
        }

        if (result) {
            result->receiver_bandwidths_reconciled++;
        }

        if (room_summary.assigned_sfu_node[0] != '\0' && !is_explicit_bandwidth &&
            room_service_app_server_sync_set_receiver_bandwidth(
                server, room_id, participant_summary.participant_id,
                effective_bandwidth_bps) != 0) {
            room_service_capture_policy_warning(
                result, "SFU_SYNC_FAILED",
                "conference policy committed locally; derived receiver bandwidth was not forwarded to sfu node");
        }
    }

    free(stale_subscriptions);
    free(desired_subscriptions);
    return 0;
}

int room_service_app_server_apply_call_center_policy(
    room_service_app_server_t *server, const char *room_id,
    turbo_call_center_supervisor_mode_t supervisor_mode,
    room_service_conference_policy_apply_result_t *result) {
    turbo_room_summary_t room_summary;
    room_service_conference_policy_t *policy;
    room_service_policy_subscription_t *before_subscriptions = NULL;
    room_service_policy_subscription_t *after_subscriptions = NULL;
    int before_count = 0;
    int after_count = 0;
    int i;

    if (result) {
        memset(result, 0, sizeof(*result));
    }

    if (!server || !server->service || !room_id ||
        turbo_room_service_get_room_summary(server->service, room_id, &room_summary) != 0) {
        return -1;
    }

    if (room_service_capture_policy_subscriptions(
            server->service, room_id, room_service_policy_has_call_center_source,
            &before_subscriptions, &before_count) != 0) {
        return -1;
    }

    if (turbo_room_service_reconcile_call_center_subscriptions(
            server->service, room_id, supervisor_mode) != 0) {
        free(before_subscriptions);
        return -1;
    }

    sync_mutex_lock(&server->mutex);
    policy = room_service_get_or_create_conference_policy_locked(server, room_id);
    if (!policy) {
        sync_mutex_unlock(&server->mutex);
        free(before_subscriptions);
        return -1;
    }
    policy->supervisor_mode = supervisor_mode;
    policy->version = ++server->conference_policy_sequence;
    sync_mutex_unlock(&server->mutex);

    if (room_service_capture_policy_subscriptions(
            server->service, room_id, room_service_policy_has_call_center_source,
            &after_subscriptions, &after_count) != 0) {
        free(before_subscriptions);
        return -1;
    }

    for (i = 0; i < after_count; ++i) {
        turbo_room_subscription_summary_t subscription_summary;

        if (turbo_room_service_get_subscription_summary(
                server->service, room_id,
                after_subscriptions[i].subscriber_participant_id,
                after_subscriptions[i].track_id, &subscription_summary) != 0) {
            free(after_subscriptions);
            free(before_subscriptions);
            return -1;
        }

        if (result) {
            result->subscriptions_applied++;
        }

        if (room_summary.assigned_sfu_node[0] != '\0' &&
            room_service_app_server_sync_apply_track_subscription(
                server, room_id, &subscription_summary) != 0) {
            room_service_capture_policy_warning(
                result, "SFU_SYNC_FAILED",
                "call-center policy committed locally; set_track_subscription was not forwarded to sfu node");
        }
    }

    for (i = 0; i < before_count; ++i) {
        turbo_room_subscription_summary_t disabled_summary;

        if (room_service_policy_has_desired_subscription(
                after_subscriptions, after_count,
                before_subscriptions[i].subscriber_participant_id,
                before_subscriptions[i].track_id)) {
            continue;
        }

        if (result) {
            result->subscriptions_removed++;
        }

        if (room_summary.assigned_sfu_node[0] == '\0') {
            continue;
        }

        memset(&disabled_summary, 0, sizeof(disabled_summary));
        room_service_copy_string(disabled_summary.subscriber_participant_id,
                                 sizeof(disabled_summary.subscriber_participant_id),
                                 before_subscriptions[i].subscriber_participant_id);
        room_service_copy_string(disabled_summary.track_id,
                                 sizeof(disabled_summary.track_id),
                                 before_subscriptions[i].track_id);
        disabled_summary.enabled = 0;
        disabled_summary.muted = 1;
        disabled_summary.preferred_layer = TURBO_ROOM_VIDEO_LAYER_NONE;
        disabled_summary.target_layer = TURBO_ROOM_VIDEO_LAYER_NONE;
        room_service_copy_string(disabled_summary.policy_source,
                                 sizeof(disabled_summary.policy_source),
                                 before_subscriptions[i].policy_source);
        if (room_service_app_server_sync_apply_track_subscription(
                server, room_id, &disabled_summary) != 0) {
            room_service_capture_policy_warning(
                result, "SFU_SYNC_FAILED",
                "call-center policy committed locally; track unsubscribe was not forwarded to sfu node");
        }
    }

    if (turbo_room_service_get_room_summary(server->service, room_id, &room_summary) != 0) {
        free(after_subscriptions);
        free(before_subscriptions);
        return -1;
    }

    for (i = 0; i < room_summary.participant_count; ++i) {
        turbo_room_participant_summary_t participant_summary;
        int effective_bandwidth_bps = 0;
        int is_explicit_bandwidth = 0;

        if (turbo_room_service_get_participant_summary_at(server->service, room_id, i,
                                                          &participant_summary) != 0 ||
            turbo_room_service_get_effective_receiver_bandwidth(
                server->service, room_id, participant_summary.participant_id,
                &effective_bandwidth_bps, &is_explicit_bandwidth) != 0) {
            free(after_subscriptions);
            free(before_subscriptions);
            return -1;
        }

        if (result) {
            result->receiver_bandwidths_reconciled++;
        }

        if (room_summary.assigned_sfu_node[0] != '\0' && !is_explicit_bandwidth &&
            room_service_app_server_sync_set_receiver_bandwidth(
                server, room_id, participant_summary.participant_id,
                effective_bandwidth_bps) != 0) {
            room_service_capture_policy_warning(
                result, "SFU_SYNC_FAILED",
                "call-center policy committed locally; derived receiver bandwidth was not forwarded to sfu node");
        }
    }

    free(after_subscriptions);
    free(before_subscriptions);
    return 0;
}
