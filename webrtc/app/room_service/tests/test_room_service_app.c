#include "tinytest.h"
#include "room_service/config.h"
#include "room_service/http_api.h"
#include "room_service/server.h"
#include "sfu_node/config.h"
#include "sfu_node/server.h"
#include "turbo_transport.h"
#include "turbo_media_auth.h"
#include <json_parser.h>
#include <stdatomic.h>
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
#include "ivr_room_bridge.h"
#include "ivr_control_gateway.h"
#include "ivr_frame.h"
#include "ivr_thread.h"
#include "turbomedia_ivr_v2.h"
#include "../src/room_service_call_media.h"
#endif
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#include "turbo_media_call_grant.h"
#include "../src/room_service_customers.h"
#include "../src/room_service_handoff.h"
#include "../src/room_service_queue.h"
#include "turbo_peer_connection.h"
#include <core/clock.h>
#include <core/fmt.h>
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ROOM_SERVICE_HTTP_LIFECYCLE_STRESS_ITERATIONS 32
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_HTTP_PORT 19435
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_CONTROL_WS_PORT 19436
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_PUB_PORT 19437
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_IRIS_PORT 19438
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_WAIT_ATTEMPTS 1000
#define ROOM_SERVICE_PROVIDER_LIFECYCLE_WAIT_MS 5

#ifndef ROOM_SERVICE_TEST_TLS_CERT_PATH
#error "ROOM_SERVICE_TEST_TLS_CERT_PATH must identify the test certificate"
#endif

#ifndef ROOM_SERVICE_TEST_TLS_KEY_PATH
#error "ROOM_SERVICE_TEST_TLS_KEY_PATH must identify the test private key"
#endif

#ifdef _WIN32
#include <windows.h>
static void app_test_sleep_ms(unsigned int ms) { Sleep(ms); }
#define app_strdup _strdup
#else
#include <unistd.h>
static void app_test_sleep_ms(unsigned int ms) { usleep(ms * 1000); }
#define app_strdup strdup
#endif

static void app_test_set_env(const char *name, const char *value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

static char *app_test_save_env(const char *name) {
  const char *value = getenv(name);
  return value ? app_strdup(value) : NULL;
}

static void app_test_restore_env(const char *name, char *saved_value) {
  app_test_set_env(name, saved_value);
  free(saved_value);
}


void test_room_service_rejects_identifiers_that_do_not_fit_storage(void) {
  turbo_room_service_t *service = NULL;
  turbo_room_config_t room_config;
  turbo_room_participant_config_t participant_config;
  turbo_room_track_config_t track_config;
  turbo_call_center_queue_entry_config_t queue_config;
  char valid_room_id[TURBO_ROOM_ID_MAX];
  char long_id_a[TURBO_ROOM_ID_MAX + 1];
  char long_id_b[TURBO_ROOM_ID_MAX + 1];

  memset(valid_room_id, 'r', sizeof(valid_room_id) - 1);
  valid_room_id[sizeof(valid_room_id) - 1] = '\0';
  memset(long_id_a, 'x', sizeof(long_id_a) - 1);
  long_id_a[sizeof(long_id_a) - 1] = '\0';
  memcpy(long_id_b, long_id_a, sizeof(long_id_a));
  long_id_b[sizeof(long_id_b) - 2] = 'y';

  service = turbo_room_service_create();
  check_not_null(service);

  memset(&room_config, 0, sizeof(room_config));
  room_config.room_type = TURBO_ROOM_TYPE_CONFERENCE;
  room_config.room_id = long_id_a;
  check_equal((int)(turbo_room_service_create_room(service, &room_config)), (int)(-1));
  room_config.room_id = long_id_b;
  check_equal((int)(turbo_room_service_create_room(service, &room_config)), (int)(-1));
  room_config.room_id = valid_room_id;
  check_equal((int)(turbo_room_service_create_room(service, &room_config)), (int)(0));

  check_equal((int)(turbo_room_service_assign_sfu_node(service, valid_room_id,
                                                           long_id_a)), (int)(-1));

  memset(&participant_config, 0, sizeof(participant_config));
  participant_config.participant_id = long_id_a;
  participant_config.role = TURBO_PARTICIPANT_ROLE_HOST;
  check_equal((int)(turbo_room_service_add_participant(
                                service, valid_room_id, &participant_config)), (int)(-1));
  participant_config.participant_id = "alice";
  check_equal((int)(turbo_room_service_add_participant(
                               service, valid_room_id, &participant_config)), (int)(0));

  memset(&track_config, 0, sizeof(track_config));
  track_config.track_id = long_id_a;
  track_config.owner_participant_id = "alice";
  track_config.kind = TURBO_ROOM_TRACK_VIDEO;
  track_config.codec_name = "vp8";
  check_equal((int)(turbo_room_service_publish_track(
                                service, valid_room_id, &track_config)), (int)(-1));

  check_equal((int)(turbo_room_service_start_recording(
                                service, valid_room_id, long_id_a, "archive")), (int)(-1));

  memset(&queue_config, 0, sizeof(queue_config));
  queue_config.queue_id = long_id_a;
  queue_config.side = TURBO_CALL_CENTER_QUEUE_CALLER;
  queue_config.entry_id = "entry-1";
  queue_config.endpoint_id = "endpoint-1";
  check_equal((int)(turbo_room_service_enqueue_call_center_queue_entry(
                                service, &queue_config)), (int)(-1));

  turbo_room_service_destroy(service);
}

static char *issue_room_control_token(
    const char *key_id, const char *secret, const char *scope,
    const char *room_id, const char *participant_id,
    int64_t issued_at, int64_t expires_at) {
  turbo_media_auth_config_t config = {
      .issuer = "turbomedia",
      .active_key_id = key_id,
      .active_secret = secret,
      .clock_skew_seconds = 0,
      .max_ttl_seconds = 3600,
  };
  turbo_media_auth_claims_t claims = {
      .subject = "room-control-test",
      .audience = "turbomedia-room-control",
      .scope = scope,
      .room_id = room_id,
      .participant_id = participant_id,
      .issued_at = issued_at,
      .expires_at = expires_at,
  };

  return turbo_media_auth_issue(&config, &claims);
}

static json_value_t *json_object_field(const json_value_t *obj, const char *key) {
  json_value_t *value;

  if (!obj || !key) {
    return NULL;
  }

  value = json_object_get(obj, key);
  if (!value || json_type(value) != JSON_OBJECT) {
    return NULL;
  }

  return value;
}

static int json_bool_value(const json_value_t *obj, const char *key, int def) {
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

static int json_int_value(const json_value_t *obj, const char *key, int def) {
  json_value_t *value;

  if (!obj || !key) {
    return def;
  }

  value = json_object_get(obj, key);
  if (!value || json_type(value) != JSON_NUMBER) {
    return def;
  }

  return (int)json_number(value);
}

static size_t json_array_count(const json_value_t *obj, const char *key) {
  json_value_t *value;

  if (!obj || !key) {
    return 0;
  }

  value = json_object_get(obj, key);
  if (!value || json_type(value) != JSON_ARRAY) {
    return 0;
  }

  return json_array_size(value);
}

static json_value_t *json_array_field(const json_value_t *obj, const char *key) {
  json_value_t *value;

  if (!obj || !key) {
    return NULL;
  }

  value = json_object_get(obj, key);
  if (!value || json_type(value) != JSON_ARRAY) {
    return NULL;
  }

  return value;
}

static json_value_t *json_array_object_at(const json_value_t *array, size_t index) {
  json_value_t *value;

  if (!array || json_type(array) != JSON_ARRAY ||
      index >= json_array_size(array)) {
    return NULL;
  }

  value = json_array_get(array, index);
  if (!value || json_type(value) != JSON_OBJECT) {
    return NULL;
  }

  return value;
}

static const char *json_string_value(const json_value_t *obj, const char *key) {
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

static int json_is_null_field(const json_value_t *obj, const char *key) {
  json_value_t *value;

  if (!obj || !key) {
    return 0;
  }

  value = json_object_get(obj, key);
  return value && json_type(value) == JSON_NULL;
}

static json_value_t *find_call_center_event(const json_value_t *events_view,
                                            const char *event_type,
                                            const char *participant_id,
                                            const char *state) {
  json_value_t *events;
  size_t i;

  events = json_array_field(events_view, "events");
  if (!events || !event_type) {
    return NULL;
  }

  for (i = 0; i < json_array_size(events); ++i) {
    json_value_t *event = json_array_object_at(events, i);
    const char *current_type;

    if (!event) {
      continue;
    }

    current_type = json_string_value(event, "event_type");
    if (!current_type || strcmp(current_type, event_type) != 0) {
      continue;
    }
    if (participant_id) {
      const char *current_participant = json_string_value(event, "participant_id");

      if (!current_participant || strcmp(current_participant, participant_id) != 0) {
        continue;
      }
    }
    if (state) {
      const char *current_state = json_string_value(event, "state");

      if (!current_state || strcmp(current_state, state) != 0) {
        continue;
      }
    }

    return event;
  }

  return NULL;
}

static int parse_json_text(const char *json_text, json_value_t **out_root) {
  json_value_t *root = NULL;

  if (out_root) {
    *out_root = NULL;
  }
  if (!json_text || !out_root) {
    return -1;
  }

  if (((root = json_parse((const char *)((const uint8_t *)json_text), strlen(json_text))) ? 0 : -1) != 0 ||
      !root || json_type(root) != JSON_OBJECT) {
    json_free(root);
    root = NULL;
    return -1;
  }

  *out_root = root;
  return 0;
}

static void test_http_response_free(chttp_response *response) {
  if (!response) {
    return;
  }
  chttp_response_destroy(response);
  free(response);
}

static int test_http_response_is_json(const chttp_response *response) {
  static const char json_type[] = "application/json";
  const char *content_type =
      response ? chttp_response_header(response, "Content-Type") : NULL;
  size_t index;

  if (!content_type) {
    return 0;
  }
  for (index = 0u; index + 1u < sizeof(json_type); ++index) {
    unsigned char actual = (unsigned char)content_type[index];
    unsigned char expected = (unsigned char)json_type[index];
    if (actual >= 'A' && actual <= 'Z') {
      actual = (unsigned char)(actual - 'A' + 'a');
    }
    if (actual != expected) {
      return 0;
    }
  }
  return content_type[index] == '\0' || content_type[index] == ';' ||
         content_type[index] == ' ' || content_type[index] == '\t';
}

static json_value_t *test_http_response_parse_json(
    const chttp_response *response) {
  if (!response || !response->body || response->body_size == 0u) {
    return NULL;
  }
  return json_parse((const char *)response->body, response->body_size);
}

static chttp_response *test_http_request_with_content_type(
    const char *base_url, const char *path, turbo_http_method_t method,
    const char *request_body, const char *content_type, const char *ca_file,
    const char *bearer_token, int timeout_ms) {
  const char *headers[] = {
      "Content-Type", content_type
  };
  turbo_transport_config_t config = {0};
  turbo_transport_t *transport;
  chttp_response *response;
  const uint8_t *body = (const uint8_t *)request_body;
  size_t body_size = request_body ? strlen(request_body) : 0u;

  if (!base_url || !path || timeout_ms <= 0 ||
      turbo_transport_parse_url(base_url, &config) != 0 ||
      config.type != TURBO_TRANSPORT_HTTP ||
      (ca_file && !config.use_tls)) {
    return NULL;
  }
  config.connect_timeout_ms = timeout_ms;
  config.read_timeout_ms = timeout_ms;
  config.write_timeout_ms = timeout_ms;
  config.ca_cert_path = ca_file;
  config.user_agent = "TurboRoomServiceTest/0.1";
  config.auth_token = bearer_token;
  transport = turbo_transport_create(&config);
  if (!transport) {
    return NULL;
  }
  response = turbo_transport_http_request(
      transport, method, path, body, body_size,
      request_body ? headers : NULL, request_body ? 2 : 0);
  turbo_transport_destroy(transport);
  return response;
}

static chttp_response *test_http_request(
    const char *base_url, const char *path, turbo_http_method_t method,
    const char *json_body, const char *ca_file, const char *bearer_token,
    int timeout_ms) {
  return test_http_request_with_content_type(base_url, path, method, json_body,
                                              "application/json", ca_file,
                                              bearer_token, timeout_ms);
}

static json_value_t *http_get_json(const char *base_url, const char *path) {
  chttp_response *response;
  json_value_t *root = NULL;

  if (!base_url || !path) {
    return NULL;
  }

  response = test_http_request(base_url, path, TURBO_HTTP_GET, NULL, NULL,
                               NULL, 3000);
  if (!response ||
      response->status_code < 200 || response->status_code >= 300 ||
      !test_http_response_is_json(response)) {
    test_http_response_free(response);
    return NULL;
  }

  root = test_http_response_parse_json(response);
  test_http_response_free(response);
  if (!root || json_type(root) != JSON_OBJECT) {
    json_free(root);
    root = NULL;
    return NULL;
  }

  return root;
}

static char *http_get_text(const char *base_url, const char *path) {
  chttp_response *response;
  char *body = NULL;

  if (!base_url || !path) {
    return NULL;
  }
  response = test_http_request(base_url, path, TURBO_HTTP_GET, NULL, NULL,
                               NULL, 3000);
  if (response &&
      response->status_code >= 200 && response->status_code < 300 &&
      response->body && response->body_size < SIZE_MAX) {
    body = (char *)malloc(response->body_size + 1u);
    if (body) {
      memcpy(body, response->body, response->body_size);
      body[response->body_size] = '\0';
    }
  }
  test_http_response_free(response);
  return body;
}

static int wait_for_http_status_ok(const char *base_url, const char *path,
                                   int attempts, unsigned int sleep_ms) {
  int i;

  if (!base_url || !path || attempts <= 0) {
    return -1;
  }

  for (i = 0; i < attempts; ++i) {
    chttp_response *response = test_http_request(
        base_url, path, TURBO_HTTP_GET, NULL, NULL, NULL, 1000);
    int ok = response && response->status_code >= 200 &&
             response->status_code < 300;

    test_http_response_free(response);
    if (ok) {
      return 0;
    }

    app_test_sleep_ms(sleep_ms);
  }

  return -1;
}

static int wait_for_https_status_ok(const char *base_url, const char *path,
                                    const char *ca_file, int attempts,
                                    unsigned int sleep_ms) {
  int i;

  if (!base_url || !path || !ca_file || attempts <= 0) {
    return -1;
  }

  for (i = 0; i < attempts; ++i) {
    chttp_response *response = test_http_request(
        base_url, path, TURBO_HTTP_GET, NULL, ca_file, NULL, 1000);
    int ok = response && response->status_code >= 200 &&
             response->status_code < 300;

    test_http_response_free(response);
    if (ok) {
      return 0;
    }
    app_test_sleep_ms(sleep_ms);
  }

  return -1;
}

static json_value_t *https_post_json_result(
    const char *base_url, const char *path, const char *json_body,
    const char *ca_file) {
  chttp_response *response;
  json_value_t *root = NULL;

  if (!base_url || !path || !json_body || !ca_file) {
    return NULL;
  }
  response = test_http_request(base_url, path, TURBO_HTTP_POST, json_body,
                               ca_file, NULL, 3000);
  if (response &&
      response->status_code >= 200 && response->status_code < 300 &&
      test_http_response_is_json(response)) {
    root = test_http_response_parse_json(response);
  }
  test_http_response_free(response);
  return root;
}

static json_value_t *http_post_json_result(const char *base_url, const char *path,
                                           const char *json_body) {
  chttp_response *response;
  json_value_t *root = NULL;

  if (!base_url || !path || !json_body) {
    return NULL;
  }

  response = test_http_request(base_url, path, TURBO_HTTP_POST, json_body,
                               NULL, NULL, 3000);
  if (!response ||
      response->status_code < 200 || response->status_code >= 300 ||
      !test_http_response_is_json(response)) {
    test_http_response_free(response);
    return NULL;
  }

  root = test_http_response_parse_json(response);
  test_http_response_free(response);
  if (!root || json_type(root) != JSON_OBJECT) {
    json_free(root);
    root = NULL;
    return NULL;
  }

  return root;
}

static int http_post_json_status(const char *base_url, const char *path,
                                 const char *json_body, json_value_t **out_root) {
  chttp_response *response;
  json_value_t *root = NULL;
  int status = -1;

  if (out_root) {
    *out_root = NULL;
  }
  if (!base_url || !path || !json_body) {
    return -1;
  }

  response = test_http_request(base_url, path, TURBO_HTTP_POST, json_body,
                               NULL, NULL, 3000);
  if (response && test_http_response_is_json(response)) {
    status = response->status_code;
    root = test_http_response_parse_json(response);
  }

  test_http_response_free(response);

  if (root && json_type(root) == JSON_OBJECT && out_root) {
    *out_root = root;
  } else {
    json_free(root);
    root = NULL;
  }

  return status;
}

static int http_post_json_status_with_token(const char *base_url, const char *path,
                                            const char *json_body,
                                            const char *bearer_token,
                                            json_value_t **out_root) {
  chttp_response *response;
  json_value_t *root = NULL;
  int status = -1;

  if (out_root) {
    *out_root = NULL;
  }
  if (!base_url || !path || !json_body) {
    return -1;
  }

  response = test_http_request(base_url, path, TURBO_HTTP_POST, json_body,
                               NULL, bearer_token, 3000);
  if (response && test_http_response_is_json(response)) {
    status = response->status_code;
    root = test_http_response_parse_json(response);
  }

  test_http_response_free(response);

  if (root && json_type(root) == JSON_OBJECT && out_root) {
    *out_root = root;
  } else {
    json_free(root);
    root = NULL;
  }

  return status;
}

static void seed_room_runtime(room_service_app_server_t *room_server,
                              turbo_room_service_t *service) {
  turbo_room_config_t room = {
      .room_id = "room-replay",
      .room_type = TURBO_ROOM_TYPE_CONFERENCE,
      .created_by = "host-1",
  };
  turbo_room_participant_config_t alice = {
      .participant_id = "alice",
      .user_id = "u-alice",
      .display_name = "Alice",
      .role = TURBO_PARTICIPANT_ROLE_HOST,
  };
  turbo_room_participant_config_t bob = {
      .participant_id = "bob",
      .user_id = "u-bob",
      .display_name = "Bob",
      .role = TURBO_PARTICIPANT_ROLE_GUEST,
  };
  turbo_room_track_config_t cam = {
      .track_id = "track-cam",
      .owner_participant_id = "alice",
      .kind = TURBO_ROOM_TRACK_VIDEO,
      .source = TURBO_ROOM_SOURCE_CAMERA,
      .codec_name = "vp9",
      .simulcast_enabled = 1,
      .main_ssrc = 8195,
      .layer_ssrcs = (uint32_t[]){8193, 8194, 8195},
      .layer_count = 3,
  };
  turbo_room_subscription_config_t cam_sub = {
      .subscriber_participant_id = "bob",
      .track_id = "track-cam",
      .enabled = 1,
      .priority = 80,
      .target_layer = TURBO_ROOM_VIDEO_LAYER_MEDIUM,
      .policy_source = "layout_speaker",
  };

  check_not_null(room_server);
  check_not_null(service);
  check_equal((int)(turbo_room_service_create_room(service, &room)), (int)(0));
  check_equal((int)(turbo_room_service_add_participant(service, "room-replay", &alice)), (int)(0));
  check_equal((int)(turbo_room_service_add_participant(service, "room-replay", &bob)), (int)(0));
  check_equal((int)(turbo_room_service_publish_track(service, "room-replay", &cam)), (int)(0));
  check_equal((int)(turbo_room_service_set_subscription(service, "room-replay", &cam_sub)), (int)(0));
  check_equal((int)(turbo_room_service_assign_sfu_node(service, "room-replay",
                                                              "node-eu-1")), (int)(0));
  {
    room_service_sfu_replay_stats_t replay_stats;
    memset(&replay_stats, 0, sizeof(replay_stats));
    check_equal((int)(room_service_app_server_sync_replay_room_state(
                                 room_server, "room-replay", &replay_stats)), (int)(0));
    check_equal((int)(replay_stats.participants_replayed), (int)(2));
    check_equal((int)(replay_stats.receiver_bandwidths_replayed), (int)(2));
    check_equal((int)(replay_stats.tracks_replayed), (int)(1));
    check_equal((int)(replay_stats.subscriptions_replayed), (int)(1));
    check_equal((int)(replay_stats.skipped_items), (int)(0));
    check_equal((int)(room_service_app_server_record_room_sync(
                                 room_server, "room-replay", "replay", &replay_stats,
                                 NULL, NULL)), (int)(0));
  }
}

void test_room_service_assign_replays_existing_state_and_closed_room_diag_stays_green(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  json_value_t *root = NULL;
  json_value_t *diag = NULL;
  json_value_t *last_sync = NULL;
  json_value_t *last_sync_stats = NULL;
  char *diag_json = NULL;

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19331;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19332;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19331";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_config.sfu_control_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);

  seed_room_runtime(room_server, service);
  app_test_sleep_ms(100);

  diag_json = room_service_http_api_build_room_diagnostic(room_server, "room-replay");
  check_not_null(diag_json);
  check_equal((int)(parse_json_text(diag_json, &root)), (int)(0));
  free(diag_json);
  diag_json = NULL;
  diag = root;
  check_not_null(diag);
  check_true(json_bool_value(diag, "runtime_sync_expected", 0));
  check_true(json_bool_value(diag, "in_sync", 0));
  check_equal((int)(json_int_value(diag, "participant_mismatch_count", -1)), (int)(0));
  check_equal((int)(json_int_value(diag, "subscription_mismatch_count", -1)), (int)(0));
  check_equal((size_t)(json_array_count(diag, "participant_bandwidth_diagnostics")), (size_t)(2));
  check_equal((size_t)(json_array_count(diag, "subscription_diagnostics")), (size_t)(1));
  last_sync = json_object_field(diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "replay");
  check_false(json_bool_value(last_sync, "had_warning", 1));
  last_sync_stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(last_sync_stats);
  check_equal((int)(json_int_value(last_sync_stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(last_sync_stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(last_sync_stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(last_sync_stats, "subscriptions_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(last_sync_stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;

  check_equal((int)(turbo_room_service_close_room(service, "room-replay")), (int)(0));
  check_equal((int)(room_service_app_server_sync_force_close_room(room_server,
                                                                         "room-replay")), (int)(0));
  app_test_sleep_ms(100);

  diag_json = room_service_http_api_build_room_diagnostic(room_server, "room-replay");
  check_not_null(diag_json);
  check_equal((int)(parse_json_text(diag_json, &root)), (int)(0));
  free(diag_json);
  diag_json = NULL;
  diag = root;
  check_not_null(diag);
  check_false(json_bool_value(diag, "runtime_sync_expected", 1));
  check_true(json_bool_value(diag, "in_sync", 0));
  check_equal((int)(json_int_value(diag, "participant_mismatch_count", -1)), (int)(0));
  check_equal((int)(json_int_value(diag, "subscription_mismatch_count", -1)), (int)(0));
  check_equal((size_t)(json_array_count(diag, "participant_bandwidth_diagnostics")), (size_t)(0));
  check_equal((size_t)(json_array_count(diag, "subscription_diagnostics")), (size_t)(0));
  last_sync = json_object_field(diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "replay");
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_sync_diagnostic_reports_null_when_room_has_no_sync_history(void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  turbo_room_config_t room = {
      .room_id = "room-no-sync",
      .room_type = TURBO_ROOM_TYPE_CONFERENCE,
      .created_by = "host-1",
  };
  json_value_t *root = NULL;
  json_value_t *diag = NULL;
  char *diag_json = NULL;

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19335;
  room_config.node_id = "room-service-test";

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);
  check_equal((int)(turbo_room_service_create_room(service, &room)), (int)(0));

  diag_json = room_service_http_api_build_room_sync_diagnostic(room_server, "room-no-sync");
  check_not_null(diag_json);
  check_equal((int)(parse_json_text(diag_json, &root)), (int)(0));
  free(diag_json);
  diag_json = NULL;
  diag = root;

  check_not_null(diag);
  check_false(json_bool_value(diag, "has_last_sfu_sync", 1));
  check_true(json_is_null_field(diag, "last_sfu_sync"));
  json_free(root);
  root = NULL;

  room_service_app_server_destroy(room_server);
}

void test_room_sync_diagnostic_http_endpoints_expose_latest_sync_state(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  json_value_t *get_root = NULL;
  json_value_t *post_root = NULL;
  json_value_t *post_diag = NULL;
  json_value_t *last_sync = NULL;
  json_value_t *stats = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19351";
  const char *room_service_base_url = "http://127.0.0.1:19352";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19351;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19352;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19351";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);

  seed_room_runtime(room_server, service);
  app_test_sleep_ms(100);

  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  get_root = http_get_json(room_service_base_url,
                           "/api/v1/rooms/room-replay/room_sync_diagnostic");
  check_not_null(get_root);
  check_true(json_bool_value(get_root, "has_last_sfu_sync", 0));
  last_sync = json_object_field(get_root, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "replay");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));

  post_root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{\"type\":\"get_room_sync_diagnostic\",\"room_id\":\"room-replay\"}");
  check_not_null(post_root);
  post_diag = json_object_field(post_root, "room_sync_diagnostic");
  check_not_null(post_diag);
  check_true(json_bool_value(post_diag, "has_last_sfu_sync", 0));
  last_sync = json_object_field(post_diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "replay");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(1));

  json_free(post_root);

  post_root = NULL;
  json_free(get_root);
  get_root = NULL;
  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_sync_http_assign_and_resync_results_match_room_sync_diagnostic(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *sync_diag_root = NULL;
  json_value_t *room_sync_diag = NULL;
  json_value_t *stats = NULL;
  json_value_t *last_sync = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19361";
  const char *room_service_base_url = "http://127.0.0.1:19362";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19361;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19362;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19361";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-http-sync\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-sync\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-sync\","
      "\"participant\":{"
      "\"participant_id\":\"bob\","
      "\"user_id\":\"u-bob\","
      "\"display_name\":\"Bob\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-sync\","
      "\"track\":{"
      "\"track_id\":\"track-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":true,"
      "\"main_ssrc\":8195,"
      "\"layer_ssrcs\":[8193,8194,8195]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_subscription\","
      "\"room_id\":\"room-http-sync\","
      "\"subscription\":{"
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"track-cam\","
      "\"enabled\":true,"
      "\"priority\":80,"
      "\"target_layer\":\"medium\","
      "\"policy_source\":\"layout_speaker\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-http-sync\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;
  root = NULL;

  sync_diag_root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_sync_diagnostic\","
      "\"room_id\":\"room-http-sync\""
      "}");
  check_not_null(sync_diag_root);
  room_sync_diag = json_object_field(sync_diag_root, "room_sync_diagnostic");
  check_not_null(room_sync_diag);
  check_true(json_bool_value(room_sync_diag, "has_last_sfu_sync", 0));
  last_sync = json_object_field(room_sync_diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "assign");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(1));
  json_free(sync_diag_root);
  sync_diag_root = NULL;
  sync_diag_root = NULL;

  root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_receiver_bandwidth\","
      "\"room_id\":\"room-http-sync\","
      "\"participant_id\":\"bob\","
      "\"bandwidth_bps\":123000"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_track_subscription\","
      "\"room_id\":\"room-http-sync\","
      "\"receiver_participant_id\":\"bob\","
      "\"track_id\":\"track-cam\","
      "\"enabled\":false,"
      "\"max_layer\":\"none\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"resync_room\","
      "\"room_id\":\"room-http-sync\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;
  root = NULL;

  sync_diag_root = http_get_json(room_service_base_url,
                                 "/api/v1/rooms/room-http-sync/room_sync_diagnostic");
  check_not_null(sync_diag_root);
  check_true(json_bool_value(sync_diag_root, "has_last_sfu_sync", 0));
  last_sync = json_object_field(sync_diag_root, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "resync");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(1));
  json_free(sync_diag_root);
  sync_diag_root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_issues_scoped_sfu_command_tokens(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *stats = NULL;
  const char *sfu_node_base_url = "https://localhost:19418";
  const char *room_service_base_url = "http://127.0.0.1:19419";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "::1";
  sfu_config.bind_port = 19418;
  sfu_config.node_id = "node-auth-forward";
  sfu_config.control_token = "legacy-sfu-token";
  sfu_config.auth_issuer = "turbomedia";
  sfu_config.auth_active_key_id = "sfu-command-2026-07";
  sfu_config.auth_active_secret =
      "sfu-command-active-secret-at-least-32-bytes";
  sfu_config.use_tls = 1;
  sfu_config.tls_cert_file = ROOM_SERVICE_TEST_TLS_CERT_PATH;
  sfu_config.tls_key_file = ROOM_SERVICE_TEST_TLS_KEY_PATH;

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19419;
  room_config.node_id = "room-service-auth-forward";
  room_config.sfu_control_url = "https://localhost:19418";
  room_config.sfu_control_token = "wrong-legacy-token";
  room_config.sfu_ca_file = ROOM_SERVICE_TEST_TLS_CERT_PATH;
  room_config.sfu_auth_issuer = "turbomedia";
  room_config.sfu_auth_key_id = "sfu-command-2026-07";
  room_config.sfu_auth_secret =
      "sfu-command-active-secret-at-least-32-bytes";
  room_config.sfu_auth_ttl_seconds = 30;

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_https_status_ok(
             sfu_node_base_url, "/health", ROOM_SERVICE_TEST_TLS_CERT_PATH,
             30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-auth-forward\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-auth-forward\","
      "\"node_id\":\"node-auth-forward\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = https_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_stats\","
      "\"room_id\":\"room-auth-forward\""
      "}",
      ROOM_SERVICE_TEST_TLS_CERT_PATH);
  check_not_null(root);
  stats = json_object_field(root, "room_stats");
  check_not_null(stats);
  check_equal(json_string_value(stats, "room_id"), "room-auth-forward");
  check_equal((int)(json_int_value(stats, "participant_count", -1)), (int)(0));
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_http_control_token_protects_modifying_commands(void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  char *write_token = NULL;
  char *cross_room_token = NULL;
  char *expired_token = NULL;
  char *previous_dangerous_token = NULL;
  char *alice_token = NULL;
  char *bob_token = NULL;
  int64_t now = (int64_t)time(NULL);
  const char *room_service_base_url = "http://127.0.0.1:19420";
  const char *get_queue_depth_command =
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}";
  const char *create_room_command =
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-control-auth\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}";
  const char *create_static_room_command =
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-static-auth\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}";
  const char *close_room_command =
      "{"
      "\"type\":\"close_room\","
      "\"room_id\":\"room-control-auth\""
      "}";
  const char *join_alice_request =
      "{"
      "\"room_id\":\"room-static-auth\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"guest\""
      "}"
      "}";
  const char *peek_queue_command =
      "{"
      "\"type\":\"peek_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\""
      "}";
  const char *pop_queue_command =
      "{"
      "\"type\":\"pop_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\""
      "}";
  const char *unknown_get_command =
      "{"
      "\"type\":\"get_mutating_like_name\""
      "}";


  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19420;
  room_config.node_id = "room-service-control-auth";
  room_config.control_token = "room-service-control-token";
  room_config.auth_active_key_id = "room-control-2026-07";
  room_config.auth_active_secret =
      "room-control-active-secret-at-least-32-bytes";
  room_config.auth_previous_key_id = "room-control-2026-06";
  room_config.auth_previous_secret =
      "room-control-previous-secret-at-least-32-bytes";

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/metrics", 30, 100)), (int)(0));
  write_token = issue_room_control_token(
      "room-control-2026-07",
      "room-control-active-secret-at-least-32-bytes",
      "room.control.write", "room-control-auth", NULL, now, now + 60);
  cross_room_token = issue_room_control_token(
      "room-control-2026-07",
      "room-control-active-secret-at-least-32-bytes",
      "room.control.write", "another-room", NULL, now, now + 60);
  expired_token = issue_room_control_token(
      "room-control-2026-07",
      "room-control-active-secret-at-least-32-bytes",
      "room.control.write", "room-control-auth", NULL, now - 120, now - 60);
  previous_dangerous_token = issue_room_control_token(
      "room-control-2026-06",
      "room-control-previous-secret-at-least-32-bytes",
      "room.control.dangerous", "room-control-auth", NULL, now, now + 60);
  alice_token = issue_room_control_token(
      "room-control-2026-07",
      "room-control-active-secret-at-least-32-bytes",
      "room.control.write", "room-static-auth", "alice", now, now + 60);
  bob_token = issue_room_control_token(
      "room-control-2026-07",
      "room-control-active-secret-at-least-32-bytes",
      "room.control.write", "room-static-auth", "bob", now, now + 60);
  check_not_null(write_token);
  check_not_null(cross_room_token);
  check_not_null(expired_token);
  check_not_null(previous_dangerous_token);
  check_not_null(alice_token);
  check_not_null(bob_token);

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 get_queue_depth_command, NULL, NULL)), (int)(200));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 peek_queue_command, NULL, NULL)), (int)(404));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 pop_queue_command, NULL, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 unknown_get_command, NULL, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_room_command, NULL, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_room_command, "wrong-token", NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_room_command, cross_room_token, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_room_command, expired_token, NULL)), (int)(401));

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_room_command, write_token, &root)), (int)(200));
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 close_room_command, write_token, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 close_room_command, previous_dangerous_token, NULL)), (int)(200));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/commands",
                                 create_static_room_command,
                                 "room-service-control-token", &root)), (int)(200));
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/join",
                                 join_alice_request, bob_token, NULL)), (int)(401));
  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/join",
                                 join_alice_request, alice_token, NULL)), (int)(200));

  free(bob_token);
  free(alice_token);
  free(previous_dangerous_token);
  free(expired_token);
  free(cross_room_token);
  free(write_token);

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
}

void test_room_service_facade_join_publish_and_subscribe(void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *room = NULL;
  json_value_t *participant = NULL;
  json_value_t *track = NULL;
  json_value_t *subscription = NULL;
  const char *room_service_base_url = "http://127.0.0.1:19422";
  const char *join_alice =
      "{"
      "\"room_id\":\"room-facade\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"alice\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}";
  const char *join_bob =
      "{"
      "\"room_id\":\"room-facade\","
      "\"participant\":{"
      "\"participant_id\":\"bob\","
      "\"user_id\":\"u-bob\","
      "\"display_name\":\"Bob\","
      "\"role\":\"guest\""
      "}"
      "}";
  const char *publish_track =
      "{"
      "\"room_id\":\"room-facade\","
      "\"track\":{"
      "\"track_id\":\"track-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp8\","
      "\"main_ssrc\":1234"
      "}"
      "}";
  const char *subscribe_track =
      "{"
      "\"room_id\":\"room-facade\","
      "\"subscription\":{"
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"track-cam\","
      "\"enabled\":true,"
      "\"preferred_layer\":\"high\","
      "\"policy_source\":\"facade\""
      "}"
      "}";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19422;
  room_config.node_id = "room-service-facade";
  room_config.control_token = "room-service-control-token";

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/join",
                                 join_alice, NULL, NULL)), (int)(401));

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/join",
                                 join_alice, "room-service-control-token", &root)), (int)(200));
  check_not_null(root);
  room = json_object_field(root, "room");
  participant = json_object_field(root, "participant");
  check_not_null(room);
  check_not_null(participant);
  check_equal(json_string_value(room, "room_id"), "room-facade");
  check_equal(json_string_value(participant, "participant_id"), "alice");
  check_equal((int)(json_int_value(room, "participant_count", 0)), (int)(1));
  json_free(root);
  root = NULL;

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/join",
                                 join_bob, "room-service-control-token", &root)), (int)(200));
  check_not_null(root);
  room = json_object_field(root, "room");
  participant = json_object_field(root, "participant");
  check_not_null(room);
  check_not_null(participant);
  check_equal(json_string_value(participant, "participant_id"), "bob");
  check_equal((int)(json_int_value(room, "participant_count", 0)), (int)(2));
  json_free(root);
  root = NULL;

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/publish",
                                 publish_track, "room-service-control-token", &root)), (int)(200));
  check_not_null(root);
  room = json_object_field(root, "room");
  track = json_object_field(root, "track");
  check_not_null(room);
  check_not_null(track);
  check_equal(json_string_value(track, "track_id"), "track-cam");
  check_equal((int)(json_int_value(room, "published_track_count", 0)), (int)(1));
  json_free(root);
  root = NULL;

  check_equal((int)(http_post_json_status_with_token(
                                 room_service_base_url, "/api/v1/subscribe",
                                 subscribe_track, "room-service-control-token", &root)), (int)(200));
  check_not_null(root);
  room = json_object_field(root, "room");
  subscription = json_object_field(root, "subscription");
  check_not_null(room);
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "subscriber_participant_id"), "bob");
  check_equal(json_string_value(subscription, "track_id"), "track-cam");
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal((int)(json_int_value(room, "subscription_count", 0)), (int)(1));
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
}

void test_room_service_revocation_fanout_tracks_live_sfu_membership(void) {
  static const char digest_zero[] =
      "0000000000000000000000000000000000000000000000000000000000000000";
  static const char digest_one[] =
      "1111111111111111111111111111111111111111111111111111111111111111";
  const char *covering_one[] = {digest_zero};
  const char *covering_two[] = {digest_zero, digest_one};
  sfu_node_app_config_t sfu_a_config;
  sfu_node_app_config_t sfu_b_config;
  sfu_node_app_config_t sfu_c_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_a = NULL;
  sfu_node_app_server_t *sfu_b = NULL;
  sfu_node_app_server_t *sfu_c = NULL;
  room_service_app_server_t *room = NULL;
  turbo_media_revocation_fanout_report_t report;
  int synchronized = 0;
  uint64_t epoch = 0U;
  uint64_t sequence = 0U;
  size_t count = 0U;
  uint64_t membership_before;

  sfu_node_app_config_init(&sfu_a_config);
  sfu_a_config.bind_host = "::1";
  sfu_a_config.bind_port = 19440;
  sfu_a_config.node_id = "sfu-rev-a";
  sfu_a_config.use_tls = 1;
  sfu_a_config.tls_cert_file = ROOM_SERVICE_TEST_TLS_CERT_PATH;
  sfu_a_config.tls_key_file = ROOM_SERVICE_TEST_TLS_KEY_PATH;
  sfu_a_config.auth_issuer = "turbomedia";
  sfu_a_config.auth_active_key_id = "sfu-security-2026-09";
  sfu_a_config.auth_active_secret =
      "sfu-security-secret-at-least-32-bytes";
  sfu_a_config.auth_dynamic_revocation_capacity = 8;
  sfu_a_config.auth_max_ttl_seconds = 120;
  sfu_a_config.ice_allow_loopback = 1;

  sfu_b_config = sfu_a_config;
  sfu_b_config.bind_port = 19441;
  sfu_b_config.node_id = "sfu-rev-b";
  sfu_c_config = sfu_a_config;
  sfu_c_config.bind_port = 19442;
  sfu_c_config.node_id = "sfu-rev-c";

  sfu_a = sfu_node_app_server_create(&sfu_a_config);
  sfu_b = sfu_node_app_server_create(&sfu_b_config);
  check_not_null(sfu_a);
  check_not_null(sfu_b);
  check_equal(sfu_node_app_server_start(sfu_a), 0);
  check_equal(sfu_node_app_server_start(sfu_b), 0);
  check_equal(wait_for_https_status_ok(
                  "https://localhost:19440", "/health",
                  ROOM_SERVICE_TEST_TLS_CERT_PATH, 30, 100), 0);
  check_equal(wait_for_https_status_ok(
                  "https://localhost:19441", "/health",
                  ROOM_SERVICE_TEST_TLS_CERT_PATH, 30, 100), 0);

  room_service_app_config_init(&room_config);
  room_config.sfu_nodes =
      "sfu-rev-a=https://localhost:19440,"
      "sfu-rev-b=https://localhost:19441";
  room_config.sfu_revocation_server_names =
      "sfu-rev-a=localhost,sfu-rev-b=localhost";
  room_config.sfu_ca_file = ROOM_SERVICE_TEST_TLS_CERT_PATH;
  room_config.sfu_auth_issuer = "turbomedia";
  room_config.sfu_auth_key_id = "sfu-security-2026-09";
  room_config.sfu_auth_secret =
      "sfu-security-secret-at-least-32-bytes";
  room_config.sfu_auth_ttl_seconds = 30;
  room_config.sfu_revocation_timeout_ms = 3000;
  room_config.sfu_revocation_max_attempts = 2;

  room = room_service_app_server_create(&room_config);
  check_not_null(room);
  membership_before =
      room_service_app_server_sfu_membership_version(room);
  check_true(membership_before >= 2U);

  memset(&report, 0, sizeof(report));
  check_equal(room_service_app_server_publish_sfu_revocation_snapshot(
                  room, 1U, 0U, NULL, 0U, &report), 0);
  check_equal((int)report.target_count, 2);
  check_equal((int)report.synchronized_count, 2);

  memset(&report, 0, sizeof(report));
  check_equal(room_service_app_server_publish_sfu_revocation(
                  room, 1U, 1U, digest_zero,
                  covering_one, 1U, &report), 0);
  check_equal((int)report.target_count, 2);
  check_equal((int)report.synchronized_count, 2);

  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_a, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)epoch, 1);
  check_equal((int)sequence, 1);
  check_equal((int)count, 1);
  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_b, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)sequence, 1);
  check_equal((int)count, 1);

  sfu_c = sfu_node_app_server_create(&sfu_c_config);
  check_not_null(sfu_c);
  check_equal(sfu_node_app_server_start(sfu_c), 0);
  check_equal(wait_for_https_status_ok(
                  "https://localhost:19442", "/health",
                  ROOM_SERVICE_TEST_TLS_CERT_PATH, 30, 100), 0);
  check_equal(room_service_app_server_register_sfu_node_secure(
                  room, "sfu-rev-c", "https://localhost:19442",
                  NULL, "localhost"), 0);
  check_true(room_service_app_server_sfu_membership_version(room) >
             membership_before);

  /*
   * The target set changed. A malformed covering snapshot must be rejected
   * before rebuilding/sending anything, so existing targets stay at seq=1
   * and the newly added target stays UNKNOWN.
   */
  memset(&report, 0, sizeof(report));
  check_equal(room_service_app_server_publish_sfu_revocation(
                  room, 1U, 2U, digest_one,
                  covering_one, 1U, &report), -1);
  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_a, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)sequence, 1);
  check_equal((int)count, 1);
  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_c, &synchronized, &epoch, &sequence, &count), 0);
  check_false(synchronized);

  /*
   * With a valid covering snapshot, sequence-2 rebuilds the adapter and
   * reconciles all three targets instead of sending an incremental event to
   * the newly UNKNOWN node.
   */
  memset(&report, 0, sizeof(report));
  check_equal(room_service_app_server_publish_sfu_revocation(
                  room, 1U, 2U, digest_one,
                  covering_two, 2U, &report), 0);
  check_equal((int)report.target_count, 3);
  check_equal((int)report.synchronized_count, 3);

  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_a, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)sequence, 2);
  check_equal((int)count, 2);
  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_b, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)sequence, 2);
  check_equal((int)count, 2);
  check_equal(sfu_node_app_server_get_revocation_status(
                  sfu_c, &synchronized, &epoch, &sequence, &count), 0);
  check_true(synchronized);
  check_equal((int)epoch, 1);
  check_equal((int)sequence, 2);
  check_equal((int)count, 2);

  check_equal(room_service_app_server_destroy(room), 0);
  sfu_node_app_server_stop(sfu_c);
  sfu_node_app_server_destroy(sfu_c);
  sfu_node_app_server_stop(sfu_b);
  sfu_node_app_server_destroy(sfu_b);
  sfu_node_app_server_stop(sfu_a);
  sfu_node_app_server_destroy(sfu_a);
}

void test_room_service_routes_rooms_to_registered_sfu_nodes(void) {
  sfu_node_app_config_t sfu_a_config;
  sfu_node_app_config_t sfu_b_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_a_server = NULL;
  sfu_node_app_server_t *sfu_b_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *room = NULL;
  json_value_t *node_stats = NULL;
  const char *sfu_a_base_url = "http://127.0.0.1:19431";
  const char *sfu_b_base_url = "http://127.0.0.1:19432";
  const char *room_service_base_url = "http://127.0.0.1:19433";

  sfu_node_app_config_init(&sfu_a_config);
  sfu_a_config.bind_host = "0.0.0.0";
  sfu_a_config.bind_port = 19431;
  sfu_a_config.node_id = "sfu-a";

  sfu_node_app_config_init(&sfu_b_config);
  sfu_b_config.bind_host = "0.0.0.0";
  sfu_b_config.bind_port = 19432;
  sfu_b_config.node_id = "sfu-b";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19433;
  room_config.node_id = "room-service-registry";
  room_config.sfu_nodes =
      "sfu-a=http://127.0.0.1:19431,sfu-b=http://127.0.0.1:19432";

  sfu_a_server = sfu_node_app_server_create(&sfu_a_config);
  check_not_null(sfu_a_server);
  check_equal((int)(sfu_node_app_server_start(sfu_a_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_a_base_url, "/health", 30, 100)), (int)(0));

  sfu_b_server = sfu_node_app_server_create(&sfu_b_config);
  check_not_null(sfu_b_server);
  check_equal((int)(sfu_node_app_server_start(sfu_b_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_b_base_url, "/health", 30, 100)), (int)(0));

  root = http_get_json(sfu_a_base_url, "/health");
  check_not_null(root);
  node_stats = json_object_field(root, "node_stats");
  check_not_null(node_stats);
  check_equal(json_string_value(node_stats, "node_id"), "sfu-a");
  json_free(root);
  root = NULL;

  root = http_get_json(sfu_b_base_url, "/health");
  check_not_null(root);
  node_stats = json_object_field(root, "node_stats");
  check_not_null(node_stats);
  check_equal(json_string_value(node_stats, "node_id"), "sfu-b");
  json_free(root);
  root = NULL;

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_true(room_service_app_server_has_sfu_node(room_server, "sfu-a"));
  check_true(room_service_app_server_has_sfu_node(room_server, "sfu-b"));
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-on-a\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-a\""
      "}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-on-b\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-b\""
      "}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-on-a\""
      "}");
  check_not_null(root);
  room = json_object_field(root, "room");
  check_not_null(room);
  check_equal(json_string_value(room, "assigned_sfu_node"), "sfu-a");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-on-b\""
      "}");
  check_not_null(root);
  room = json_object_field(root, "room");
  check_not_null(room);
  check_equal(json_string_value(room, "assigned_sfu_node"), "sfu-b");
  json_free(root);
  root = NULL;

  check_equal((int)(http_post_json_status(
                                 sfu_a_base_url, "/api/v1/commands",
                                 "{"
                                 "\"type\":\"get_room_stats\","
                                 "\"room_id\":\"room-on-a\""
                                 "}",
                                 NULL)), (int)(200));
  check_equal((int)(http_post_json_status(
                                 sfu_a_base_url, "/api/v1/commands",
                                 "{"
                                 "\"type\":\"get_room_stats\","
                                 "\"room_id\":\"room-on-b\""
                                 "}",
                                 NULL)), (int)(404));
  check_equal((int)(http_post_json_status(
                                 sfu_b_base_url, "/api/v1/commands",
                                 "{"
                                 "\"type\":\"get_room_stats\","
                                 "\"room_id\":\"room-on-a\""
                                 "}",
                                 NULL)), (int)(404));
  check_equal((int)(http_post_json_status(
                                 sfu_b_base_url, "/api/v1/commands",
                                 "{"
                                 "\"type\":\"get_room_stats\","
                                 "\"room_id\":\"room-on-b\""
                                 "}",
                                 NULL)), (int)(200));

  check_equal((int)(http_post_json_status(
                                 room_service_base_url, "/api/v1/commands",
                                 "{"
                                 "\"type\":\"assign_sfu_node\","
                                 "\"room_id\":\"room-on-a\","
                                 "\"node_id\":\"missing-sfu\""
                                 "}",
                                 NULL)), (int)(404));

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_a_server);
  sfu_node_app_server_destroy(sfu_a_server);
  sfu_node_app_server_stop(sfu_b_server);
  sfu_node_app_server_destroy(sfu_b_server);
}

void test_room_service_config_reads_control_tokens_from_env(void) {
  room_service_app_config_t room_config;
  char *saved_control_token = app_test_save_env("TURBO_ROOM_SERVICE_CONTROL_TOKEN");
  char *saved_sfu_control_token =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_CONTROL_TOKEN");
  char *saved_sfu_nodes = app_test_save_env("TURBO_ROOM_SERVICE_SFU_NODES");
  char *saved_sfu_revocation_names =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_SERVER_NAMES");
  char *saved_sfu_revocation_timeout =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_TIMEOUT_MS");
  char *saved_sfu_revocation_attempts =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_MAX_ATTEMPTS");
  char *saved_use_tls = app_test_save_env("TURBO_ROOM_SERVICE_USE_TLS");
  char *saved_tls_cert =
      app_test_save_env("TURBO_ROOM_SERVICE_TLS_CERT_FILE");
  char *saved_tls_key =
      app_test_save_env("TURBO_ROOM_SERVICE_TLS_KEY_FILE");
  char *saved_sfu_ca =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_CA_FILE");
  char *saved_auth_key_id =
      app_test_save_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_KEY_ID");
  char *saved_auth_secret =
      app_test_save_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_SECRET");
  char *saved_sfu_auth_key_id =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_AUTH_KEY_ID");
  char *saved_sfu_auth_secret =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_AUTH_SECRET");
  char *saved_sfu_auth_ttl =
      app_test_save_env("TURBO_ROOM_SERVICE_SFU_AUTH_TTL_SECONDS");

  app_test_set_env("TURBO_ROOM_SERVICE_CONTROL_TOKEN", "env-room-control-token");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_CONTROL_TOKEN", "env-sfu-control-token");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_NODES",
                   "node-a=https://127.0.0.1:19423,node-b=https://127.0.0.1:19424");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_SERVER_NAMES",
                   "node-a=localhost,node-b=localhost");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_TIMEOUT_MS", "2500");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_MAX_ATTEMPTS", "4");
  app_test_set_env("TURBO_ROOM_SERVICE_USE_TLS", "true");
  app_test_set_env("TURBO_ROOM_SERVICE_TLS_CERT_FILE",
                   ROOM_SERVICE_TEST_TLS_CERT_PATH);
  app_test_set_env("TURBO_ROOM_SERVICE_TLS_KEY_FILE",
                   ROOM_SERVICE_TEST_TLS_KEY_PATH);
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_CA_FILE",
                   ROOM_SERVICE_TEST_TLS_CERT_PATH);
  app_test_set_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_KEY_ID",
                   "env-room-key");
  app_test_set_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_SECRET",
                   "env-room-active-secret-at-least-32-bytes");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_AUTH_KEY_ID",
                   "env-sfu-key");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_AUTH_SECRET",
                   "env-sfu-command-secret-at-least-32-bytes");
  app_test_set_env("TURBO_ROOM_SERVICE_SFU_AUTH_TTL_SECONDS", "45");

  room_service_app_config_init(&room_config);
  room_service_app_config_apply_environment(&room_config);
  check_equal(room_config.control_token, "env-room-control-token");
  check_equal(room_config.sfu_control_token, "env-sfu-control-token");
  check_equal(room_config.sfu_nodes, "node-a=https://127.0.0.1:19423,node-b=https://127.0.0.1:19424");
  check_equal(room_config.sfu_revocation_server_names,
              "node-a=localhost,node-b=localhost");
  check_equal((int)(room_config.sfu_revocation_timeout_ms), (int)(2500));
  check_equal((int)(room_config.sfu_revocation_max_attempts), (int)(4));
  check_equal((int)(room_config.use_tls), (int)(1));
  check_equal(room_config.tls_cert_file, ROOM_SERVICE_TEST_TLS_CERT_PATH);
  check_equal(room_config.tls_key_file, ROOM_SERVICE_TEST_TLS_KEY_PATH);
  check_equal(room_config.sfu_ca_file, ROOM_SERVICE_TEST_TLS_CERT_PATH);
  check_equal(room_config.auth_active_key_id, "env-room-key");
  check_equal(room_config.auth_active_secret, "env-room-active-secret-at-least-32-bytes");
  check_equal(room_config.sfu_auth_key_id, "env-sfu-key");
  check_equal(room_config.sfu_auth_secret, "env-sfu-command-secret-at-least-32-bytes");
  check_equal((int)(room_config.sfu_auth_ttl_seconds), (int)(45));
  check_equal((int)(room_service_app_config_validate(&room_config)), (int)(0));

  app_test_restore_env("TURBO_ROOM_SERVICE_CONTROL_TOKEN", saved_control_token);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_CONTROL_TOKEN", saved_sfu_control_token);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_NODES", saved_sfu_nodes);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_SERVER_NAMES",
                       saved_sfu_revocation_names);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_TIMEOUT_MS",
                       saved_sfu_revocation_timeout);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_REVOCATION_MAX_ATTEMPTS",
                       saved_sfu_revocation_attempts);
  app_test_restore_env("TURBO_ROOM_SERVICE_USE_TLS", saved_use_tls);
  app_test_restore_env("TURBO_ROOM_SERVICE_TLS_CERT_FILE", saved_tls_cert);
  app_test_restore_env("TURBO_ROOM_SERVICE_TLS_KEY_FILE", saved_tls_key);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_CA_FILE", saved_sfu_ca);
  app_test_restore_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_KEY_ID",
                       saved_auth_key_id);
  app_test_restore_env("TURBO_ROOM_SERVICE_AUTH_ACTIVE_SECRET",
                       saved_auth_secret);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_AUTH_KEY_ID",
                       saved_sfu_auth_key_id);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_AUTH_SECRET",
                       saved_sfu_auth_secret);
  app_test_restore_env("TURBO_ROOM_SERVICE_SFU_AUTH_TTL_SECONDS",
                       saved_sfu_auth_ttl);
}

void test_room_sync_http_warning_paths_surface_skipped_replay_state(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *sync_diag_root = NULL;
  json_value_t *room_sync_diag = NULL;
  json_value_t *stats = NULL;
  json_value_t *last_sync = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19371";
  const char *room_service_base_url = "http://127.0.0.1:19372";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19371;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19372;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19371";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-http-warning\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-warning\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-warning\","
      "\"participant\":{"
      "\"participant_id\":\"bob\","
      "\"user_id\":\"u-bob\","
      "\"display_name\":\"Bob\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-warning\","
      "\"track\":{"
      "\"track_id\":\"track-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":false"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_subscription\","
      "\"room_id\":\"room-http-warning\","
      "\"subscription\":{"
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"track-cam\","
      "\"enabled\":true,"
      "\"priority\":80,"
      "\"target_layer\":\"medium\","
      "\"policy_source\":\"layout_speaker\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-http-warning\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal(json_string_value(root, "warning_code"), "SFU_SYNC_SKIPPED");
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(2));
  json_free(root);
  root = NULL;
  root = NULL;

  sync_diag_root = http_get_json(room_service_base_url,
                                 "/api/v1/rooms/room-http-warning/room_sync_diagnostic");
  check_not_null(sync_diag_root);
  check_true(json_bool_value(sync_diag_root, "has_last_sfu_sync", 0));
  last_sync = json_object_field(sync_diag_root, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "assign");
  check_true(json_bool_value(last_sync, "had_warning", 0));
  check_equal(json_string_value(last_sync, "warning_code"), "SFU_SYNC_SKIPPED");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(2));
  json_free(sync_diag_root);
  sync_diag_root = NULL;
  sync_diag_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"resync_room\","
      "\"room_id\":\"room-http-warning\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal(json_string_value(root, "warning_code"), "SFU_SYNC_SKIPPED");
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(2));
  json_free(root);
  root = NULL;
  root = NULL;

  sync_diag_root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_sync_diagnostic\","
      "\"room_id\":\"room-http-warning\""
      "}");
  check_not_null(sync_diag_root);
  room_sync_diag = json_object_field(sync_diag_root, "room_sync_diagnostic");
  check_not_null(room_sync_diag);
  check_true(json_bool_value(room_sync_diag, "has_last_sfu_sync", 0));
  last_sync = json_object_field(room_sync_diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "resync");
  check_true(json_bool_value(last_sync, "had_warning", 0));
  check_equal(json_string_value(last_sync, "warning_code"), "SFU_SYNC_SKIPPED");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(2));
  json_free(sync_diag_root);
  sync_diag_root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_sync_http_failed_replay_is_reflected_in_room_sync_diagnostic(
    void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *sync_diag_root = NULL;
  json_value_t *stats = NULL;
  json_value_t *last_sync = NULL;
  const char *room_service_base_url = "http://127.0.0.1:19382";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19382;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19381";

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-http-failed\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-failed\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-failed\","
      "\"participant\":{"
      "\"participant_id\":\"bob\","
      "\"user_id\":\"u-bob\","
      "\"display_name\":\"Bob\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-failed\","
      "\"track\":{"
      "\"track_id\":\"track-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":true,"
      "\"main_ssrc\":8195,"
      "\"layer_ssrcs\":[8193,8194,8195]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_subscription\","
      "\"room_id\":\"room-http-failed\","
      "\"subscription\":{"
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"track-cam\","
      "\"enabled\":true,"
      "\"priority\":80,"
      "\"target_layer\":\"medium\","
      "\"policy_source\":\"layout_speaker\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-http-failed\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal(json_string_value(root, "warning_code"), "SFU_SYNC_FAILED");
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;
  root = NULL;

  sync_diag_root = http_get_json(room_service_base_url,
                                 "/api/v1/rooms/room-http-failed/room_sync_diagnostic");
  check_not_null(sync_diag_root);
  check_true(json_bool_value(sync_diag_root, "has_last_sfu_sync", 0));
  last_sync = json_object_field(sync_diag_root, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "assign");
  check_true(json_bool_value(last_sync, "had_warning", 0));
  check_equal(json_string_value(last_sync, "warning_code"), "SFU_SYNC_FAILED");
  stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "participants_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "receiver_bandwidths_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "subscriptions_replayed", -1)), (int)(0));
  check_equal((int)(json_int_value(stats, "skipped_items", -1)), (int)(0));
  json_free(sync_diag_root);
  sync_diag_root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
}

void test_room_service_resync_room_repairs_sfu_drift(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  turbo_sfu_node_t *node = NULL;
  json_value_t *root = NULL;
  json_value_t *diag = NULL;
  json_value_t *last_sync = NULL;
  json_value_t *last_sync_stats = NULL;
  char *diag_json = NULL;
  room_service_sfu_replay_stats_t replay_stats;

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19341;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19342;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19341";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_config.sfu_control_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);
  node = sfu_node_app_server_get_node(sfu_server);
  check_not_null(node);

  seed_room_runtime(room_server, service);
  app_test_sleep_ms(100);

  check_equal((int)(turbo_sfu_node_set_receiver_bandwidth(node, "room-replay", "bob",
                                                                 123000)), (int)(0));
  check_equal((int)(turbo_sfu_node_set_track_subscription(
                               node, "room-replay", "bob", "track-cam", 0,
                               TURBO_ROOM_VIDEO_LAYER_NONE)), (int)(0));

  diag_json = room_service_http_api_build_room_diagnostic(room_server, "room-replay");
  check_not_null(diag_json);
  check_equal((int)(parse_json_text(diag_json, &root)), (int)(0));
  free(diag_json);
  diag_json = NULL;
  diag = root;
  check_false(json_bool_value(diag, "in_sync", 1));
  check_equal((int)(json_int_value(diag, "participant_mismatch_count", -1)), (int)(1));
  check_equal((int)(json_int_value(diag, "subscription_mismatch_count", -1)), (int)(1));
  json_free(root);
  root = NULL;

  memset(&replay_stats, 0, sizeof(replay_stats));
  check_equal((int)(room_service_app_server_sync_resync_room(
                               room_server, "room-replay", &replay_stats)), (int)(0));
  check_equal((int)(replay_stats.participants_replayed), (int)(2));
  check_equal((int)(replay_stats.receiver_bandwidths_replayed), (int)(2));
  check_equal((int)(replay_stats.tracks_replayed), (int)(1));
  check_equal((int)(replay_stats.subscriptions_replayed), (int)(1));
  check_equal((int)(replay_stats.skipped_items), (int)(0));
  check_equal((int)(room_service_app_server_record_room_sync(
                               room_server, "room-replay", "resync", &replay_stats,
                               NULL, NULL)), (int)(0));
  app_test_sleep_ms(100);

  diag_json = room_service_http_api_build_room_diagnostic(room_server, "room-replay");
  check_not_null(diag_json);
  check_equal((int)(parse_json_text(diag_json, &root)), (int)(0));
  free(diag_json);
  diag_json = NULL;
  diag = root;
  check_true(json_bool_value(diag, "in_sync", 0));
  check_equal((int)(json_int_value(diag, "participant_mismatch_count", -1)), (int)(0));
  check_equal((int)(json_int_value(diag, "subscription_mismatch_count", -1)), (int)(0));
  last_sync = json_object_field(diag, "last_sfu_sync");
  check_not_null(last_sync);
  check_equal(json_string_value(last_sync, "operation"), "resync");
  check_false(json_bool_value(last_sync, "had_warning", 1));
  last_sync_stats = json_object_field(last_sync, "sfu_replay_stats");
  check_not_null(last_sync_stats);
  check_equal((int)(json_int_value(last_sync_stats, "participants_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(last_sync_stats, "receiver_bandwidths_replayed", -1)), (int)(2));
  check_equal((int)(json_int_value(last_sync_stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(last_sync_stats, "subscriptions_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(last_sync_stats, "skipped_items", -1)), (int)(0));
  json_free(root);
  root = NULL;

  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_conference_policy_materializes_and_syncs_screen_pin_and_active_speaker(
    void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *room = NULL;
  json_value_t *policy = NULL;
  json_value_t *subscription = NULL;
  json_value_t *diag = NULL;
  json_value_t *conference_policy = NULL;
  json_value_t *subscription_diag = NULL;
  json_value_t *room_state = NULL;
  json_value_t *state_room = NULL;
  json_value_t *state_policy = NULL;
  json_value_t *sfu_track_subscription = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19391";
  const char *room_service_base_url = "http://127.0.0.1:19392";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19391;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19392;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19391";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-policy\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-policy\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-policy\","
      "\"participant\":{"
      "\"participant_id\":\"bob\","
      "\"user_id\":\"u-bob\","
      "\"display_name\":\"Bob\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-policy\","
      "\"participant\":{"
      "\"participant_id\":\"charlie\","
      "\"user_id\":\"u-charlie\","
      "\"display_name\":\"Charlie\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-policy\","
      "\"participant\":{"
      "\"participant_id\":\"dave\","
      "\"user_id\":\"u-dave\","
      "\"display_name\":\"Dave\","
      "\"role\":\"guest\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-policy\","
      "\"track\":{"
      "\"track_id\":\"alice-audio\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"simulcast_enabled\":false,"
      "\"main_ssrc\":7101"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-policy\","
      "\"track\":{"
      "\"track_id\":\"alice-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":true,"
      "\"main_ssrc\":7203,"
      "\"layer_ssrcs\":[7201,7202,7203]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-policy\","
      "\"track\":{"
      "\"track_id\":\"charlie-cam\","
      "\"owner_participant_id\":\"charlie\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":true,"
      "\"main_ssrc\":7303,"
      "\"layer_ssrcs\":[7301,7302,7303]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-policy\","
      "\"track\":{"
      "\"track_id\":\"dave-screen\","
      "\"owner_participant_id\":\"dave\","
      "\"kind\":\"video\","
      "\"source\":\"screen\","
      "\"codec_name\":\"vp9\","
      "\"simulcast_enabled\":true,"
      "\"main_ssrc\":7403,"
      "\"layer_ssrcs\":[7401,7402,7403]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-policy\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  room = json_object_field(root, "room");
  check_not_null(room);
  check_equal(json_string_value(room, "assigned_sfu_node"), "node-eu-1");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_layout_mode\","
      "\"room_id\":\"room-policy\","
      "\"layout_mode\":\"speaker\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  policy = json_object_field(root, "conference_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "layout_mode"), "speaker");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_active_speaker\","
      "\"room_id\":\"room-policy\","
      "\"participant_id\":\"alice\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  policy = json_object_field(root, "conference_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "active_speaker_participant_id"), "alice");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_pin\","
      "\"room_id\":\"room-policy\","
      "\"participant_id\":\"charlie\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  policy = json_object_field(root, "conference_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "pinned_participant_id"), "charlie");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"apply_conference_policy\","
      "\"room_id\":\"room-policy\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"alice-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(400));
  check_equal(json_string_value(subscription, "target_layer"), "low");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_audio");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"charlie-cam\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(250));
  check_equal(json_string_value(subscription, "target_layer"), "high");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_pin");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"alice-cam\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(100));
  check_equal(json_string_value(subscription, "target_layer"), "low");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_camera");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"dave-screen\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(300));
  check_equal(json_string_value(subscription, "target_layer"), "high");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_screen");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription_diagnostic\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"dave-screen\""
      "}");
  check_not_null(root);
  subscription_diag = json_object_field(root, "subscription_diagnostic");
  check_not_null(subscription_diag);
  check_equal(json_string_value(subscription_diag, "sfu_mirror_status"), "ok");
  check_true(json_bool_value(subscription_diag, "in_sync", 0));
  sfu_track_subscription = json_object_field(subscription_diag, "sfu_track_subscription");
  check_not_null(sfu_track_subscription);
  check_equal((int)(json_int_value(sfu_track_subscription, "priority", -1)), (int)(300));
  check_equal(json_string_value(sfu_track_subscription, "preferred_layer"), "high");
  check_equal(json_string_value(sfu_track_subscription, "target_layer"), "high");
  check_equal((int)(json_bool_value(sfu_track_subscription, "muted", 1)), (int)(0));
  check_equal(json_string_value(sfu_track_subscription, "policy_source"), "conference_policy_screen");
  json_free(root);
  root = NULL;

  root = http_get_json(room_service_base_url, "/api/v1/rooms/room-policy/state");
  check_not_null(root);
  room_state = root;
  state_room = json_object_field(room_state, "room");
  state_policy = json_object_field(room_state, "conference_policy");
  check_not_null(state_room);
  check_not_null(state_policy);
  check_equal(json_string_value(state_room, "room_id"), "room-policy");
  check_equal(json_string_value(state_policy, "layout_mode"), "speaker");
  check_equal(json_string_value(state_policy,
                                             "active_speaker_participant_id"), "alice");
  check_equal(json_string_value(state_policy,
                                             "pinned_participant_id"), "charlie");
  check_equal((int)((int)json_array_count(room_state, "participants")), (int)(4));
  check_equal((int)((int)json_array_count(room_state, "published_tracks")), (int)(4));
  check_equal((int)((int)json_array_count(room_state, "subscriptions")), (int)(12));
  json_free(root);
  root = NULL;
  room_state = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_state\","
      "\"room_id\":\"room-policy\""
      "}");
  check_not_null(root);
  room_state = json_object_field(root, "room_state");
  check_not_null(room_state);
  state_room = json_object_field(room_state, "room");
  state_policy = json_object_field(room_state, "conference_policy");
  check_not_null(state_room);
  check_not_null(state_policy);
  check_equal(json_string_value(state_room, "room_id"), "room-policy");
  check_equal(json_string_value(state_policy, "layout_mode"), "speaker");
  check_equal((int)((int)json_array_count(room_state, "participants")), (int)(4));
  check_equal((int)((int)json_array_count(room_state, "published_tracks")), (int)(4));
  check_equal((int)((int)json_array_count(room_state, "subscriptions")), (int)(12));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_diagnostic\","
      "\"room_id\":\"room-policy\""
      "}");
  check_not_null(root);
  diag = json_object_field(root, "room_diagnostic");
  check_not_null(diag);
  conference_policy = json_object_field(diag, "conference_policy");
  check_not_null(conference_policy);
  check_equal(json_string_value(conference_policy, "layout_mode"), "speaker");
  check_equal(json_string_value(conference_policy,
                                             "active_speaker_participant_id"), "alice");
  check_equal(json_string_value(conference_policy,
                                             "pinned_participant_id"), "charlie");
  check_true(json_bool_value(diag, "in_sync", 0));
  check_equal((int)(json_int_value(diag, "subscription_mismatch_count", -1)), (int)(0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_pin\","
      "\"room_id\":\"room-policy\","
      "\"participant_id\":\"\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  policy = json_object_field(root, "conference_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "pinned_participant_id"), "");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"apply_conference_policy\","
      "\"room_id\":\"room-policy\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"alice-cam\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(200));
  check_equal(json_string_value(subscription, "target_layer"), "high");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_active");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-policy\","
      "\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"charlie-cam\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal((int)(json_int_value(subscription, "priority", -1)), (int)(100));
  check_equal(json_string_value(subscription, "target_layer"), "low");
  check_equal(json_string_value(subscription, "policy_source"), "conference_policy_camera");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_room_diagnostic\","
      "\"room_id\":\"room-policy\""
      "}");
  check_not_null(root);
  diag = json_object_field(root, "room_diagnostic");
  check_not_null(diag);
  conference_policy = json_object_field(diag, "conference_policy");
  check_not_null(conference_policy);
  check_equal(json_string_value(conference_policy,
                                             "active_speaker_participant_id"), "alice");
  check_equal(json_string_value(conference_policy,
                                                  "pinned_participant_id"), "");
  check_true(json_bool_value(diag, "in_sync", 0));
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_call_center_policy_materializes_and_syncs_supervisor_modes(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  room_service_conference_policy_apply_result_t apply_result;
  room_service_sfu_replay_stats_t replay_stats;
  room_service_sfu_track_subscription_t sfu_subscription;
  const char *sfu_node_base_url = "http://127.0.0.1:19395";
  turbo_room_config_t room = {
      .room_id = "room-call-center",
      .room_type = TURBO_ROOM_TYPE_CALL,
      .created_by = "router-1",
  };
  turbo_room_participant_config_t customer = {
      .participant_id = "customer",
      .user_id = "u-customer",
      .display_name = "Customer",
      .role = TURBO_PARTICIPANT_ROLE_CUSTOMER,
  };
  turbo_room_participant_config_t agent = {
      .participant_id = "agent",
      .user_id = "u-agent",
      .display_name = "Agent",
      .role = TURBO_PARTICIPANT_ROLE_AGENT,
  };
  turbo_room_participant_config_t supervisor = {
      .participant_id = "supervisor",
      .user_id = "u-supervisor",
      .display_name = "Supervisor",
      .role = TURBO_PARTICIPANT_ROLE_SUPERVISOR,
  };
  turbo_room_track_config_t customer_audio = {
      .track_id = "customer-audio",
      .owner_participant_id = "customer",
      .kind = TURBO_ROOM_TRACK_AUDIO,
      .source = TURBO_ROOM_SOURCE_MIC,
      .codec_name = "opus",
      .main_ssrc = 9101,
      .layer_ssrcs = (uint32_t[]){9101},
      .layer_count = 1,
  };
  turbo_room_track_config_t agent_audio = {
      .track_id = "agent-audio",
      .owner_participant_id = "agent",
      .kind = TURBO_ROOM_TRACK_AUDIO,
      .source = TURBO_ROOM_SOURCE_MIC,
      .codec_name = "opus",
      .main_ssrc = 9201,
      .layer_ssrcs = (uint32_t[]){9201},
      .layer_count = 1,
  };
  turbo_room_track_config_t supervisor_audio = {
      .track_id = "supervisor-audio",
      .owner_participant_id = "supervisor",
      .kind = TURBO_ROOM_TRACK_AUDIO,
      .source = TURBO_ROOM_SOURCE_MIC,
      .codec_name = "opus",
      .main_ssrc = 9301,
      .layer_ssrcs = (uint32_t[]){9301},
      .layer_count = 1,
  };

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19395;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19396;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19395";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);

  check_equal((int)(turbo_room_service_create_room(service, &room)), (int)(0));
  check_equal((int)(turbo_room_service_add_participant(service, "room-call-center",
                                                              &customer)), (int)(0));
  check_equal((int)(turbo_room_service_add_participant(service, "room-call-center",
                                                              &agent)), (int)(0));
  check_equal((int)(turbo_room_service_add_participant(service, "room-call-center",
                                                              &supervisor)), (int)(0));
  check_equal((int)(turbo_room_service_publish_track(service, "room-call-center",
                                                            &customer_audio)), (int)(0));
  check_equal((int)(turbo_room_service_publish_track(service, "room-call-center",
                                                            &agent_audio)), (int)(0));
  check_equal((int)(turbo_room_service_publish_track(service, "room-call-center",
                                                            &supervisor_audio)), (int)(0));
  check_equal((int)(turbo_room_service_assign_sfu_node(service, "room-call-center",
                                                              "node-eu-1")), (int)(0));
  memset(&replay_stats, 0, sizeof(replay_stats));
  check_equal((int)(room_service_app_server_sync_replay_room_state(
                               room_server, "room-call-center", &replay_stats)), (int)(0));
  check_equal((int)(replay_stats.participants_replayed), (int)(3));
  check_equal((int)(replay_stats.tracks_replayed), (int)(3));

  memset(&apply_result, 0, sizeof(apply_result));
  check_equal((int)(room_service_app_server_apply_call_center_policy(
                               room_server, "room-call-center",
                               TURBO_CALL_CENTER_SUPERVISOR_MONITOR,
                               &apply_result)), (int)(0));
  check_false(apply_result.had_warning);
  check_equal((int)(apply_result.subscriptions_applied), (int)(4));
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "supervisor",
                               "customer-audio", &sfu_subscription)), (int)(0));
  check_true(sfu_subscription.found);
  check_true(sfu_subscription.enabled);
  check_equal(sfu_subscription.policy_source, "call_center_monitor");
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "customer",
                               "supervisor-audio", &sfu_subscription)), (int)(0));
  check_false(sfu_subscription.found);

  memset(&apply_result, 0, sizeof(apply_result));
  check_equal((int)(room_service_app_server_apply_call_center_policy(
                               room_server, "room-call-center",
                               TURBO_CALL_CENTER_SUPERVISOR_WHISPER,
                               &apply_result)), (int)(0));
  check_false(apply_result.had_warning);
  check_equal((int)(apply_result.subscriptions_applied), (int)(5));
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "agent",
                               "supervisor-audio", &sfu_subscription)), (int)(0));
  check_true(sfu_subscription.found);
  check_true(sfu_subscription.enabled);
  check_equal(sfu_subscription.policy_source, "call_center_whisper");

  memset(&apply_result, 0, sizeof(apply_result));
  check_equal((int)(room_service_app_server_apply_call_center_policy(
                               room_server, "room-call-center",
                               TURBO_CALL_CENTER_SUPERVISOR_BARGE,
                               &apply_result)), (int)(0));
  check_false(apply_result.had_warning);
  check_equal((int)(apply_result.subscriptions_applied), (int)(6));
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "customer",
                               "supervisor-audio", &sfu_subscription)), (int)(0));
  check_true(sfu_subscription.found);
  check_true(sfu_subscription.enabled);
  check_equal(sfu_subscription.policy_source, "call_center_barge");

  memset(&apply_result, 0, sizeof(apply_result));
  check_equal((int)(room_service_app_server_apply_call_center_policy(
                               room_server, "room-call-center",
                               TURBO_CALL_CENTER_SUPERVISOR_NONE,
                               &apply_result)), (int)(0));
  check_false(apply_result.had_warning);
  check_equal((int)(apply_result.subscriptions_applied), (int)(2));
  check_equal((int)(apply_result.subscriptions_removed), (int)(4));
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "customer",
                               "supervisor-audio", &sfu_subscription)), (int)(0));
  check_true(sfu_subscription.found);
  check_false(sfu_subscription.enabled);
  check_true(sfu_subscription.muted);
  check_equal((int)(room_service_app_server_fetch_track_subscription(
                               room_server, "room-call-center", "supervisor",
                               "customer-audio", &sfu_subscription)), (int)(0));
  check_true(sfu_subscription.found);
  check_false(sfu_subscription.enabled);
  check_true(sfu_subscription.muted);

  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_http_call_center_policy_command_syncs_to_sfu_node(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *participant = NULL;
  json_value_t *subscription = NULL;
  json_value_t *policy = NULL;
  json_value_t *apply_result = NULL;
  json_value_t *subscription_diag = NULL;
  json_value_t *sfu_track_subscription = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19397";
  const char *room_service_base_url = "http://127.0.0.1:19398";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19397;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19398;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19397";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-http-call-center\","
      "\"room_type\":\"call\","
      "\"created_by\":\"router-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-call-center\","
      "\"participant\":{"
      "\"participant_id\":\"customer\","
      "\"user_id\":\"u-customer\","
      "\"display_name\":\"Customer\","
      "\"role\":\"customer\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-call-center\","
      "\"participant\":{"
      "\"participant_id\":\"agent\","
      "\"user_id\":\"u-agent\","
      "\"display_name\":\"Agent\","
      "\"role\":\"agent\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-http-call-center\","
      "\"participant\":{"
      "\"participant_id\":\"supervisor\","
      "\"user_id\":\"u-supervisor\","
      "\"display_name\":\"Supervisor\","
      "\"role\":\"supervisor\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-call-center\","
      "\"track\":{"
      "\"track_id\":\"customer-audio\","
      "\"owner_participant_id\":\"customer\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9501,"
      "\"layer_ssrcs\":[9501]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-call-center\","
      "\"track\":{"
      "\"track_id\":\"agent-audio\","
      "\"owner_participant_id\":\"agent\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9601,"
      "\"layer_ssrcs\":[9601]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-http-call-center\","
      "\"track\":{"
      "\"track_id\":\"supervisor-audio\","
      "\"owner_participant_id\":\"supervisor\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9701,"
      "\"layer_ssrcs\":[9701]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-http-call-center\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_participant\","
      "\"room_id\":\"room-http-call-center\","
      "\"participant_id\":\"customer\""
      "}");
  check_not_null(root);
  participant = json_object_field(root, "participant");
  check_not_null(participant);
  check_equal(json_string_value(participant, "role"), "customer");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"apply_call_center_policy\","
      "\"room_id\":\"room-http-call-center\","
      "\"supervisor_mode\":\"barge\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  policy = json_object_field(root, "call_center_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "supervisor_mode"), "barge");
  apply_result = json_object_field(root, "policy_apply_result");
  check_not_null(apply_result);
  check_equal((int)(json_int_value(apply_result, "subscriptions_applied", -1)), (int)(6));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-http-call-center\","
      "\"subscriber_participant_id\":\"customer\","
      "\"track_id\":\"supervisor-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal(json_string_value(subscription, "policy_source"), "call_center_barge");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription_diagnostic\","
      "\"room_id\":\"room-http-call-center\","
      "\"subscriber_participant_id\":\"customer\","
      "\"track_id\":\"supervisor-audio\""
      "}");
  check_not_null(root);
  subscription_diag = json_object_field(root, "subscription_diagnostic");
  check_not_null(subscription_diag);
  check_true(json_bool_value(subscription_diag, "in_sync", 0));
  sfu_track_subscription = json_object_field(subscription_diag, "sfu_track_subscription");
  check_not_null(sfu_track_subscription);
  check_equal(json_string_value(sfu_track_subscription, "policy_source"), "call_center_barge");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"apply_call_center_policy\","
      "\"room_id\":\"room-http-call-center\","
      "\"supervisor_mode\":\"none\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  policy = json_object_field(root, "call_center_policy");
  check_not_null(policy);
  check_equal(json_string_value(policy, "supervisor_mode"), "none");
  apply_result = json_object_field(root, "policy_apply_result");
  check_not_null(apply_result);
  check_equal((int)(json_int_value(apply_result, "subscriptions_removed", -1)), (int)(4));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_track_subscription\","
      "\"room_id\":\"room-http-call-center\","
      "\"receiver_participant_id\":\"customer\","
      "\"track_id\":\"supervisor-audio\""
      "}");
  check_not_null(root);
  sfu_track_subscription = json_object_field(root, "track_subscription");
  check_not_null(sfu_track_subscription);
  check_false(json_bool_value(sfu_track_subscription, "enabled", 1));
  check_true(json_bool_value(sfu_track_subscription, "muted", 0));
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

static void test_call_center_claim_pairing(void) {
  turbo_room_service_t *service = turbo_room_service_create();
  check_not_null(service);
  const turbo_call_center_queue_entry_config_t entries[] = {
      {"support", TURBO_CALL_CENTER_QUEUE_CALLER, "customer-a", "alice", 1},
      {"support", TURBO_CALL_CENTER_QUEUE_CALLER, "customer-b", "bob", 1},
      {"support", TURBO_CALL_CENTER_QUEUE_CALLEE, "seat-a", "agent-a", 1},
      {"support", TURBO_CALL_CENTER_QUEUE_CALLEE, "seat-b", "agent-b", 1}
  };
  for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i)
    check_equal(turbo_room_service_enqueue_call_center_queue_entry(service, &entries[i]), 0);
  turbo_call_center_queue_match_summary_t first, second;
  check_equal(turbo_room_service_claim_call_center_queue_match(service, "support", &first), 0);
  check_true(first.matched);
  check_equal(turbo_room_service_claim_call_center_queue_match(service, "support", &second), 0);
  check_true(second.matched);
  check_equal(turbo_room_service_complete_call_center_queue_match(
      service, "support", first.caller.entry_id, second.callee.entry_id), -1);
  check_equal(turbo_room_service_rollback_call_center_queue_match(
      service, "support", second.caller.entry_id, first.callee.entry_id), -1);
  check_equal(turbo_room_service_complete_call_center_queue_match(
      service, "support", first.caller.entry_id, first.callee.entry_id), 0);
  check_equal(turbo_room_service_rollback_call_center_queue_match(
      service, "support", second.caller.entry_id, second.callee.entry_id), 0);
  turbo_room_service_destroy(service);
}

void test_room_service_http_call_center_priority_queue_commands(void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  const char *room_service_base_url = "http://127.0.0.1:19408";
  json_value_t *root = NULL;
  json_value_t *queue_entry = NULL;
  json_value_t *match = NULL;
  json_value_t *caller = NULL;
  json_value_t *callee = NULL;
  json_value_t *route = NULL;
  json_value_t *agent_state = NULL;
  json_value_t *call_center_room = NULL;
  json_value_t *call_center_events = NULL;
  json_value_t *event = NULL;
  json_value_t *participant = NULL;
  json_value_t *subscription = NULL;
  json_value_t *room = NULL;
  int latest_event_sequence = 0;
  char event_path[160];

  room_service_app_config_init(&room_config);
  room_config.bind_port = 19408;
  room_config.node_id = "room-service-call-center-queue";

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30,
                                                100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\","
      "\"entry_id\":\"caller-regular\","
      "\"endpoint_id\":\"customer-regular\","
      "\"priority\":10"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "queue_depth", -1)), (int)(1));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\","
      "\"entry_id\":\"caller-vip\","
      "\"endpoint_id\":\"customer-vip\","
      "\"priority\":80"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "queue_depth", -1)), (int)(2));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-primary\","
      "\"endpoint_id\":\"agent-a\","
      "\"priority\":30"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "queue_depth", -1)), (int)(1));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"peek_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\""
      "}");
  check_not_null(root);
  queue_entry = json_object_field(root, "queue_entry");
  check_not_null(queue_entry);
  check_equal(json_string_value(queue_entry, "entry_id"), "caller-vip");
  check_equal(json_string_value(queue_entry, "endpoint_id"), "customer-vip");
  check_equal((int)(json_int_value(queue_entry, "priority", -1)), (int)(80));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"match_call_center_queue\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  match = json_object_field(root, "call_center_match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  caller = json_object_field(match, "caller");
  callee = json_object_field(match, "callee");
  check_not_null(caller);
  check_not_null(callee);
  check_equal(json_string_value(caller, "entry_id"), "caller-vip");
  check_equal(json_string_value(callee, "entry_id"), "agent-primary");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(1));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-secondary\","
      "\"endpoint_id\":\"agent-b\","
      "\"priority\":20"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"route_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"route_room_id\":\"room-routed-call\","
      "\"created_by\":\"router-test\","
      "\"recording_id\":\"rec-routed-call\","
      "\"recording_mode\":\"compliance\""
      "}");
  check_not_null(root);
  route = json_object_field(root, "call_center_route");
  check_not_null(route);
  check_equal(json_string_value(route, "room_id"), "room-routed-call");
  match = json_object_field(route, "match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  caller = json_object_field(match, "caller");
  callee = json_object_field(match, "callee");
  check_not_null(caller);
  check_not_null(callee);
  check_equal(json_string_value(caller, "entry_id"), "caller-regular");
  check_equal(json_string_value(callee, "entry_id"), "agent-secondary");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant_id\":\"customer-regular\""
      "}");
  check_not_null(root);
  participant = json_object_field(root, "participant");
  check_not_null(participant);
  check_equal(json_string_value(participant, "role"), "customer");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant_id\":\"agent-b\""
      "}");
  check_not_null(root);
  participant = json_object_field(root, "participant");
  check_not_null(participant);
  check_equal(json_string_value(participant, "role"), "agent");
  json_free(root);
  root = NULL;

  root = http_get_json(room_service_base_url, "/api/v1/rooms/room-routed-call");
  check_not_null(root);
  room = root;
  check_equal(json_string_value(room, "recording_state"), "active");
  check_equal(json_string_value(room, "recording_id"), "rec-routed-call");
  check_equal(json_string_value(room, "recording_mode"), "compliance");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_room\","
      "\"room_id\":\"room-routed-call\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room, "state"), "active");
  check_equal(json_string_value(call_center_room,
                                             "customer_participant_id"), "customer-regular");
  check_equal(json_string_value(call_center_room,
                                             "agent_participant_id"), "agent-b");
  check_equal(json_string_value(call_center_room,
                                             "consult_agent_participant_id"), "");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant\":{"
      "\"participant_id\":\"agent-c\","
      "\"user_id\":\"agent-c\","
      "\"display_name\":\"Agent C\","
      "\"role\":\"agent\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-routed-call\","
      "\"track\":{"
      "\"track_id\":\"track-customer-audio\","
      "\"owner_participant_id\":\"customer-regular\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9801,"
      "\"layer_ssrcs\":[9801]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-routed-call\","
      "\"track\":{"
      "\"track_id\":\"track-agent-b-audio\","
      "\"owner_participant_id\":\"agent-b\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9802,"
      "\"layer_ssrcs\":[9802]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"apply_call_center_policy\","
      "\"room_id\":\"room-routed-call\","
      "\"supervisor_mode\":\"monitor\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant\":{"
      "\"participant_id\":\"supervisor-1\","
      "\"user_id\":\"supervisor-1\","
      "\"display_name\":\"Supervisor 1\","
      "\"role\":\"supervisor\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant\":{"
      "\"participant_id\":\"qa-1\","
      "\"user_id\":\"qa-1\","
      "\"display_name\":\"QA 1\","
      "\"role\":\"qa_observer\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant\":{"
      "\"participant_id\":\"bot-1\","
      "\"user_id\":\"bot-1\","
      "\"display_name\":\"Bot 1\","
      "\"role\":\"bot\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"supervisor-1\","
      "\"track_id\":\"track-customer-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal(json_string_value(subscription, "policy_source"), "call_center_monitor");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"supervisor-1\","
      "\"track_id\":\"track-agent-b-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal(json_string_value(subscription, "policy_source"), "call_center_monitor");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"qa-1\","
      "\"track_id\":\"track-customer-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal(json_string_value(subscription, "policy_source"), "call_center_observe");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"bot-1\","
      "\"track_id\":\"track-agent-b-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_true(json_bool_value(subscription, "enabled", 0));
  check_equal(json_string_value(subscription, "policy_source"), "call_center_observe");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_call_center_consult_agent\","
      "\"room_id\":\"room-routed-call\","
      "\"consult_agent_participant_id\":\"agent-c\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room,
                                             "consult_agent_participant_id"), "agent-c");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-c\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "busy");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-routed-call\","
      "\"track\":{"
      "\"track_id\":\"track-agent-c-audio\","
      "\"owner_participant_id\":\"agent-c\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9803,"
      "\"layer_ssrcs\":[9803]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"agent-b\","
      "\"track_id\":\"track-agent-c-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_consult");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"agent-c\","
      "\"track_id\":\"track-customer-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_consult");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"qa-1\","
      "\"track_id\":\"track-agent-c-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_observe");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"bot-1\","
      "\"track_id\":\"track-agent-c-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_observe");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"remove_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant_id\":\"agent-c\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_room\","
      "\"room_id\":\"room-routed-call\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room,
                                             "consult_agent_participant_id"), "");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-c\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "available");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-routed-call\","
      "\"participant\":{"
      "\"participant_id\":\"agent-c\","
      "\"user_id\":\"agent-c\","
      "\"display_name\":\"Agent C\","
      "\"role\":\"agent\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_call_center_consult_agent\","
      "\"room_id\":\"room-routed-call\","
      "\"consult_agent_participant_id\":\"agent-c\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room,
                                             "consult_agent_participant_id"), "agent-c");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-routed-call\","
      "\"track\":{"
      "\"track_id\":\"track-agent-c-audio\","
      "\"owner_participant_id\":\"agent-c\","
      "\"kind\":\"audio\","
      "\"source\":\"mic\","
      "\"codec_name\":\"opus\","
      "\"main_ssrc\":9803,"
      "\"layer_ssrcs\":[9803]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"agent-b\","
      "\"track_id\":\"track-agent-c-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_consult");
  json_free(root);
  root = NULL;

  root = NULL;
  check_equal((int)(http_post_json_status(
               room_service_base_url, "/api/v1/commands",
               "{"
               "\"type\":\"get_subscription\","
               "\"room_id\":\"room-routed-call\","
               "\"subscriber_participant_id\":\"customer-regular\","
               "\"track_id\":\"track-agent-c-audio\""
                "}",
               &root)), (int)(404));
  check_not_null(root);
  check_equal(json_string_value(root, "code"), "SUBSCRIPTION_NOT_FOUND");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"complete_call_center_transfer\","
      "\"room_id\":\"room-routed-call\","
      "\"released_agent_state\":\"wrap_up\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room,
                                             "agent_participant_id"), "agent-c");
  check_equal(json_string_value(call_center_room,
                                             "consult_agent_participant_id"), "");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-b\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "wrap_up");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_subscription\","
      "\"room_id\":\"room-routed-call\","
      "\"subscriber_participant_id\":\"customer-regular\","
      "\"track_id\":\"track-agent-c-audio\""
      "}");
  check_not_null(root);
  subscription = json_object_field(root, "subscription");
  check_not_null(subscription);
  check_equal(json_string_value(subscription, "policy_source"), "call_center_call");
  json_free(root);
  root = NULL;

  root = NULL;
  check_equal((int)(http_post_json_status(
               room_service_base_url, "/api/v1/commands",
               "{"
               "\"type\":\"get_subscription\","
               "\"room_id\":\"room-routed-call\","
               "\"subscriber_participant_id\":\"customer-regular\","
               "\"track_id\":\"track-agent-b-audio\""
                "}",
               &root)), (int)(404));
  check_not_null(root);
  check_equal(json_string_value(root, "code"), "SUBSCRIPTION_NOT_FOUND");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"finalize_call_center_room\","
      "\"room_id\":\"room-routed-call\","
      "\"state\":\"wrap_up\","
      "\"disposition_code\":\"resolved\","
      "\"agent_state\":\"wrap_up\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room, "state"), "wrap_up");
  check_equal(json_string_value(call_center_room, "disposition_code"), "resolved");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-c\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "wrap_up");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"finalize_call_center_room\","
      "\"room_id\":\"room-routed-call\","
      "\"state\":\"completed\","
      "\"disposition_code\":\"resolved\","
      "\"agent_state\":\"available\""
      "}");
  check_not_null(root);
  call_center_room = json_object_field(root, "call_center_room");
  check_not_null(call_center_room);
  check_equal(json_string_value(call_center_room, "state"), "completed");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-c\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "available");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_events\","
      "\"room_id\":\"room-routed-call\","
      "\"after_sequence\":0,"
      "\"limit\":16"
      "}");
  check_not_null(root);
  call_center_events = json_object_field(root, "call_center_events");
  check_not_null(call_center_events);
  check_equal(json_string_value(call_center_events, "room_id"), "room-routed-call");
  check_equal((size_t)(json_array_count(call_center_events, "events")), (size_t)(10));
  latest_event_sequence = json_int_value(call_center_events, "latest_sequence", 0);
  check_true(latest_event_sequence > 0);

  event = find_call_center_event(call_center_events, "room_routed", "customer-regular",
                                 "active");
  check_not_null(event);
  check_equal(json_string_value(event, "peer_participant_id"), "agent-b");
  check_equal(json_string_value(event, "detail"), "support");

  event = find_call_center_event(call_center_events, "policy_applied", NULL, "monitor");
  check_not_null(event);

  event = find_call_center_event(call_center_events, "observer_joined", "supervisor-1",
                                 "supervisor");
  check_not_null(event);
  event = find_call_center_event(call_center_events, "observer_joined", "qa-1",
                                 "qa_observer");
  check_not_null(event);
  event = find_call_center_event(call_center_events, "observer_joined", "bot-1", "bot");
  check_not_null(event);
  event = find_call_center_event(call_center_events, "consult_started", "agent-c",
                                 "active");
  check_not_null(event);
  event = find_call_center_event(call_center_events, "transfer_completed", "agent-c",
                                 "active");
  check_not_null(event);
  check_equal(json_string_value(event, "detail"), "wrap_up");
  event = find_call_center_event(call_center_events, "room_finalized", NULL,
                                 "wrap_up");
  check_not_null(event);
  check_equal(json_string_value(event, "detail"), "resolved");
  event = find_call_center_event(call_center_events, "room_finalized", NULL,
                                 "completed");
  check_not_null(event);
  check_equal(json_string_value(event, "detail"), "resolved");
  json_free(root);
  root = NULL;

  snprintf(event_path, sizeof(event_path),
           "/api/v1/rooms/room-routed-call/call_center_events?after_sequence=%d&limit=4",
           latest_event_sequence - 1);
  root = http_get_json(room_service_base_url, event_path);
  check_not_null(root);
  check_equal(json_string_value(root, "room_id"), "room-routed-call");
  check_equal((size_t)(json_array_count(root, "events")), (size_t)(1));
  event = json_array_object_at(json_array_field(root, "events"), 0);
  check_not_null(event);
  check_equal(json_string_value(event, "event_type"), "room_finalized");
  check_equal(json_string_value(event, "state"), "completed");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(0));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\","
      "\"entry_id\":\"caller-retry\","
      "\"endpoint_id\":\"customer-retry\","
      "\"priority\":50"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-retry\","
      "\"endpoint_id\":\"agent-retry\","
      "\"priority\":50"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"route_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"route_room_id\":\"room-routed-retry\","
      "\"test_failure_stage\":\"after_callee_join\""
      "}");
  check_null(root);

  root = http_get_json(room_service_base_url, "/api/v1/rooms/room-routed-retry");
  check_null(root);

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(1));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(1));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"route_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"route_room_id\":\"room-routed-retry\""
      "}");
  check_not_null(root);
  route = json_object_field(root, "call_center_route");
  check_not_null(route);
  check_equal(json_string_value(route, "room_id"), "room-routed-retry");
  match = json_object_field(route, "match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  caller = json_object_field(match, "caller");
  callee = json_object_field(match, "callee");
  check_not_null(caller);
  check_not_null(callee);
  check_equal(json_string_value(caller, "entry_id"), "caller-retry");
  check_equal(json_string_value(callee, "entry_id"), "agent-retry");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"set_call_center_agent_state\","
      "\"endpoint_id\":\"agent-a\","
      "\"state\":\"offline\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "offline");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"availability\","
      "\"side\":\"caller\","
      "\"entry_id\":\"caller-availability\","
      "\"endpoint_id\":\"customer-availability\","
      "\"priority\":60"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"availability\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-offline\","
      "\"endpoint_id\":\"agent-a\","
      "\"priority\":80"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"availability\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-ready\","
      "\"endpoint_id\":\"agent-c\","
      "\"priority\":20"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"route_call_center_queue\","
      "\"queue_id\":\"availability\","
      "\"route_room_id\":\"room-agent-availability\""
      "}");
  check_not_null(root);
  route = json_object_field(root, "call_center_route");
  check_not_null(route);
  match = json_object_field(route, "match");
  check_not_null(match);
  callee = json_object_field(match, "callee");
  check_not_null(callee);
  check_equal(json_string_value(callee, "entry_id"), "agent-ready");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-a\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "offline");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_agent_state\","
      "\"endpoint_id\":\"agent-c\""
      "}");
  check_not_null(root);
  agent_state = json_object_field(root, "call_center_agent_state");
  check_not_null(agent_state);
  check_equal(json_string_value(agent_state, "state"), "busy");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"caller\","
      "\"entry_id\":\"caller-loop\","
      "\"endpoint_id\":\"endpoint-loop\","
      "\"priority\":40"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"enqueue_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"side\":\"callee\","
      "\"entry_id\":\"agent-loop\","
      "\"endpoint_id\":\"endpoint-loop\","
      "\"priority\":40"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"route_call_center_queue\","
      "\"queue_id\":\"support\","
      "\"route_room_id\":\"room-invalid-route\""
      "}");
  check_null(root);

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(1));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(1));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"claim_call_center_queue\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  match = json_object_field(root, "call_center_match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  caller = json_object_field(match, "caller");
  callee = json_object_field(match, "callee");
  check_not_null(caller);
  check_not_null(callee);
  check_equal(json_string_value(caller, "entry_id"), "caller-loop");
  check_equal(json_string_value(callee, "entry_id"), "agent-loop");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(0));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"recover_call_center_queue_claims\","
      "\"queue_id\":\"support\","
      "\"lease_ms\":0"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "recovered", -1)), (int)(2));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"claim_call_center_queue\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  match = json_object_field(root, "call_center_match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"rollback_call_center_queue_match\","
      "\"queue_id\":\"support\","
      "\"caller_entry_id\":\"caller-loop\","
      "\"callee_entry_id\":\"agent-loop\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"claim_call_center_queue\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  match = json_object_field(root, "call_center_match");
  check_not_null(match);
  check_true(json_bool_value(match, "matched", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"complete_call_center_queue_match\","
      "\"queue_id\":\"support\","
      "\"caller_entry_id\":\"caller-loop\","
      "\"callee_entry_id\":\"agent-loop\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_call_center_queue_depth\","
      "\"queue_id\":\"support\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal((int)(json_int_value(root, "caller_depth", -1)), (int)(0));
  check_equal((int)(json_int_value(root, "callee_depth", -1)), (int)(0));
  json_free(root);
  root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
}

void test_room_service_recording_commands_sync_to_sfu_node(void) {
  sfu_node_app_config_t sfu_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_server = NULL;
  room_service_app_server_t *room_server = NULL;
  json_value_t *root = NULL;
  json_value_t *recording_root = NULL;
  json_value_t *recording_status = NULL;
  json_value_t *stats = NULL;
  const char *output_path = NULL;
  const char *sfu_node_base_url = "http://127.0.0.1:19393";
  const char *room_service_base_url = "http://127.0.0.1:19394";

  sfu_node_app_config_init(&sfu_config);
  sfu_config.bind_host = "0.0.0.0";
  sfu_config.bind_port = 19393;
  sfu_config.node_id = "node-eu-1";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19394;
  room_config.node_id = "room-service-test";
  room_config.sfu_control_url = "http://127.0.0.1:19393";

  sfu_server = sfu_node_app_server_create(&sfu_config);
  check_not_null(sfu_server);
  check_equal((int)(sfu_node_app_server_start(sfu_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(sfu_node_base_url, "/health", 30, 100)), (int)(0));

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal((int)(room_service_app_server_start(room_server)), (int)(0));
  check_equal((int)(wait_for_http_status_ok(room_service_base_url, "/health", 30, 100)), (int)(0));

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-recording\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-recording\","
      "\"participant\":{"
      "\"participant_id\":\"alice\","
      "\"user_id\":\"u-alice\","
      "\"display_name\":\"Alice\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-recording\","
      "\"track\":{"
      "\"track_id\":\"track-cam\","
      "\"owner_participant_id\":\"alice\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp8\","
      "\"simulcast_enabled\":false,"
      "\"main_ssrc\":8195,"
      "\"layer_ssrcs\":[8195]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-recording\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"start_recording\","
      "\"room_id\":\"room-recording\","
      "\"recording_id\":\"rec-001\","
      "\"mode\":\"archive\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  check_true(json_bool_value(recording_status, "active", 0));
  check_equal(json_string_value(recording_status, "recording_id"), "rec-001");
  check_equal((int)(json_int_value(recording_status, "track_count", -1)), (int)(1));
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"stop_recording\","
      "\"room_id\":\"room-recording\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  check_false(json_bool_value(recording_status, "active", 1));
  output_path = json_string_value(recording_status, "output_path");
  check_not_null(output_path);
  remove(output_path);
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-recording-replay\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-recording-replay\","
      "\"participant\":{"
      "\"participant_id\":\"carol\","
      "\"user_id\":\"u-carol\","
      "\"display_name\":\"Carol\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-recording-replay\","
      "\"track\":{"
      "\"track_id\":\"track-replay-cam\","
      "\"owner_participant_id\":\"carol\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp8\","
      "\"simulcast_enabled\":false,"
      "\"main_ssrc\":8295,"
      "\"layer_ssrcs\":[8295]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"start_recording\","
      "\"room_id\":\"room-recording-replay\","
      "\"recording_id\":\"rec-replay\","
      "\"mode\":\"archive\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-recording-replay\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  stats = json_object_field(root, "sfu_replay_stats");
  check_not_null(stats);
  check_equal((int)(json_int_value(stats, "tracks_replayed", -1)), (int)(1));
  check_equal((int)(json_int_value(stats, "recordings_replayed", -1)), (int)(1));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording-replay\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  check_true(json_bool_value(recording_status, "active", 0));
  check_equal(json_string_value(recording_status, "recording_id"), "rec-replay");
  check_equal((int)(json_int_value(recording_status, "track_count", -1)), (int)(1));
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"stop_recording\","
      "\"room_id\":\"room-recording-replay\""
      "}");
  check_not_null(root);
  recording_status = json_object_field(root, "recording_status");
  check_not_null(recording_status);
  output_path = json_string_value(recording_status, "output_path");
  check_not_null(output_path);
  remove(output_path);
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"start_recording\","
      "\"room_id\":\"room-recording-replay\","
      "\"recording_id\":\"rec-stale\","
      "\"mode\":\"webm\""
      "}");
  check_not_null(root);
  recording_status = json_object_field(root, "recording_status");
  check_not_null(recording_status);
  check_true(json_bool_value(recording_status, "active", 0));
  check_equal(json_string_value(recording_status, "recording_id"), "rec-stale");
  check_equal(json_string_value(recording_status, "mode"), "webm");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-recording-replay\","
      "\"track\":{"
      "\"track_id\":\"track-replay-screen\","
      "\"owner_participant_id\":\"carol\","
      "\"kind\":\"video\","
      "\"source\":\"screen\","
      "\"codec_name\":\"vp8\","
      "\"simulcast_enabled\":false,"
      "\"main_ssrc\":8296,"
      "\"layer_ssrcs\":[8296]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;
  remove("recording_room-recording-replay_rec-stale.webm");

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording-replay\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  check_true(json_bool_value(recording_status, "active", 0));
  check_equal(json_string_value(recording_status, "recording_id"), "rec-replay");
  check_equal(json_string_value(recording_status, "mode"), "archive");
  check_equal((int)(json_int_value(recording_status, "track_count", -1)), (int)(2));
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"stop_recording\","
      "\"room_id\":\"room-recording-replay\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording-replay\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  output_path = json_string_value(recording_status, "output_path");
  check_not_null(output_path);
  remove(output_path);
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"create_room\","
      "\"room_id\":\"room-recording-late-track\","
      "\"room_type\":\"conference\","
      "\"created_by\":\"host-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"add_participant\","
      "\"room_id\":\"room-recording-late-track\","
      "\"participant\":{"
      "\"participant_id\":\"dave\","
      "\"user_id\":\"u-dave\","
      "\"display_name\":\"Dave\","
      "\"role\":\"host\""
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"assign_sfu_node\","
      "\"room_id\":\"room-recording-late-track\","
      "\"node_id\":\"node-eu-1\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"start_recording\","
      "\"room_id\":\"room-recording-late-track\","
      "\"recording_id\":\"rec-late-track\","
      "\"mode\":\"archive\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_equal(json_string_value(root, "warning_code"), "SFU_SYNC_FAILED");
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"publish_track\","
      "\"room_id\":\"room-recording-late-track\","
      "\"track\":{"
      "\"track_id\":\"track-late-cam\","
      "\"owner_participant_id\":\"dave\","
      "\"kind\":\"video\","
      "\"source\":\"camera\","
      "\"codec_name\":\"vp8\","
      "\"simulcast_enabled\":false,"
      "\"main_ssrc\":8395,"
      "\"layer_ssrcs\":[8395]"
      "}"
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  check_null(json_string_value(root, "warning_code"));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording-late-track\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  check_true(json_bool_value(recording_status, "active", 0));
  check_equal(json_string_value(recording_status, "recording_id"), "rec-late-track");
  check_equal((int)(json_int_value(recording_status, "track_count", -1)), (int)(1));
  json_free(recording_root);
  recording_root = NULL;

  root = http_post_json_result(
      room_service_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"stop_recording\","
      "\"room_id\":\"room-recording-late-track\""
      "}");
  check_not_null(root);
  check_true(json_bool_value(root, "ok", 0));
  json_free(root);
  root = NULL;

  recording_root = http_post_json_result(
      sfu_node_base_url, "/api/v1/commands",
      "{"
      "\"type\":\"get_recording_status\","
      "\"room_id\":\"room-recording-late-track\""
      "}");
  check_not_null(recording_root);
  recording_status = json_object_field(recording_root, "recording_status");
  check_not_null(recording_status);
  output_path = json_string_value(recording_status, "output_path");
  check_not_null(output_path);
  remove(output_path);
  json_free(recording_root);
  recording_root = NULL;

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_server);
  sfu_node_app_server_destroy(sfu_server);
}

void test_room_service_http_lifecycle_repeated_start_stop(void) {
  room_service_app_config_t config;
  room_service_app_server_t *server = NULL;
  room_service_http_api_t *http_api = NULL;
  const char *base_url = "http://127.0.0.1:19434";
  int iteration;

  room_service_app_config_init(&config);
  config.bind_host = "127.0.0.1";
  config.bind_port = 19434;
  config.node_id = "room-service-http-lifecycle";

  server = room_service_app_server_create(&config);
  check_not_null(server);
  http_api = room_service_http_api_create(server);
  check_not_null(http_api);

  for (iteration = 0;
       iteration < ROOM_SERVICE_HTTP_LIFECYCLE_STRESS_ITERATIONS;
       ++iteration) {
    check_equal((int)(room_service_http_api_start(http_api, config.bind_host,
                                       config.bind_port)), (int)(0));
    check_equal((int)(wait_for_http_status_ok(base_url, "/health", 3, 10)), (int)(0));
    if (iteration == 0) {
      char *metrics = http_get_text(base_url, "/metrics");
      check_not_null(metrics);
      check_not_null(strstr(metrics, "turbo_room_service_ivr_enabled 0\n"));
      check_not_null(strstr(metrics, "turbo_room_service_ivr_workers 0\n"));
      check_not_null(strstr(
          metrics, "turbo_room_service_ivr_request_queue_high_water 0\n"));
      free(metrics);
    }
    if (iteration + 1 < ROOM_SERVICE_HTTP_LIFECYCLE_STRESS_ITERATIONS) {
      room_service_http_api_stop(http_api);
    }
  }

  room_service_http_api_destroy(http_api);
  check_equal(room_service_app_server_destroy(server), 0);
}

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
#define CCXML_JOIN_POLICY(action)                                         \
  "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>\n"         \
  "<eventprocessor><transition event='connection.alerting'>" action     \
  "</transition></eventprocessor></ccxml>\n"

typedef struct {
  int generation;
  char interaction[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
} test_call_identity;

static test_call_identity joined_call(const json_value_t *reply) {
  const json_value_t *participant = json_object_field(reply, "participant");
  const char *id = json_string_value(participant, "interaction_id");
  check_not_null(id);
  check_true(turbo_media_interaction_id_valid(id, strlen(id)));
  test_call_identity call = {.generation = json_int_value(participant, "call_generation", 0)};
  check_greater(call.generation, 0);
  memcpy(call.interaction, id, sizeof(call.interaction));
  return call;
}

static int ccxml_media_room_command(const char *url, const char *token,
                                   const char *type, test_call_identity call,
                                   json_value_t **out) {
  const char *fields = "";
  if (!strcmp(type, "set_participant_session_state"))
    fields = ",\"session_state\":\"connected\"";
  else if (!strcmp(type, "get_call_input"))
    fields = ",\"include_speech\":true";
  else if (!strcmp(type, "submit_call_dtmf"))
    fields = ",\"input_generation\":1,\"digit\":\"1\"";
  else if (!strcmp(type, "call_media_published") || !strcmp(type, "call_media_ready"))
    fields = ",\"offer_id\":\"0123456789abcdef0123456789abcdef\"";
  char body[256];
  const int size = fmt(body, sizeof(body),
      "{{\"type\":\"{}\",\"room_id\":\"ivr-media\",\"participant_id\":\"caller\","
      "\"call_generation\":{},\"interaction_id\":\"{}\"{}}}", type, call.generation, call.interaction, fields);
  if (size <= 0 || (size_t)size >= sizeof(body)) return -1;
  return http_post_json_status_with_token(url, "/api/v1/commands", body, token, out);
}

static room_service_app_server_t *ccxml_media_room_server;
static sfu_node_app_server_t *ccxml_media_sfu_server;
static turbo_peer_connection_t *ccxml_media_peer;
static atomic_int ccxml_media_connected;

static void ccxml_media_peer_state(turbo_peer_connection_t *peer,
                                    turbo_peer_state_t state, void *user_data) {
  (void)peer;
  (void)user_data;
  if (state == TURBO_PEER_STATE_CONNECTED) atomic_store(&ccxml_media_connected, 1);
}

static const char ccxml_room_url[] = "http://127.0.0.1:19486";
static const char ccxml_join_body[] = "{\"room_id\":\"ivr-media\",\"room_type\":\"call\","
    "\"participant\":{\"participant_id\":\"caller\",\"role\":\"guest\"}}";
static const char ccxml_assign_body[] = "{\"type\":\"assign_sfu_node\",\"room_id\":\"ivr-media\","
    "\"node_id\":\"test-sfu\"}";

static void start_ccxml_media_sfu(room_service_app_config_t *config) {
  room_service_app_config_init(config);
  config->bind_host = "127.0.0.1";
  config->bind_port = 19486;
  config->control_token = "ccxml-media-test-control";
  config->ccxml_room_id = "ivr-media";
  config->sfu_control_url = "http://127.0.0.1:19487";
  config->sfu_auth_key_id = "ccxml-media-test-key";
  config->sfu_auth_secret = "ccxml-media-test-secret-at-least-32-bytes";

  sfu_node_app_config_t sfu;
  sfu_node_app_config_init(&sfu);
  sfu.bind_host = config->bind_host;
  sfu.bind_port = 19487;
  sfu.node_id = "test-sfu";
  sfu.call_bound_room_id = config->ccxml_room_id;
  sfu.control_token = sfu.media_access_token = "ccxml-media-test-sfu-static";
  sfu.auth_active_key_id = config->sfu_auth_key_id;
  sfu.auth_active_secret = config->sfu_auth_secret;
  sfu.ice_allow_loopback = 1;
  ccxml_media_sfu_server = sfu_node_app_server_create(&sfu);
  check_not_null(ccxml_media_sfu_server);
  check_equal(sfu_node_app_server_start(ccxml_media_sfu_server), 0);
  check_equal(wait_for_http_status_ok(config->sfu_control_url, "/health", 30, 100), 0);
}

static void test_room_service_ccxml_media_grant(void) {
  room_service_app_config_t config;
  start_ccxml_media_sfu(&config);
  const char *room_url = ccxml_room_url;
  const char *sfu_url = config.sfu_control_url;
  const char *control = config.control_token;
  const sfu_node_app_config_t *sfu_config = sfu_node_app_server_get_config(ccxml_media_sfu_server);
  const char *sfu_static = sfu_config->control_token;
  const char *command_path = "/api/v1/commands";
  const char *whip = "/whip/ivr-media/caller";
  const char *whep = "/whep/ivr-media/caller";
  char offer[16384];
  const turbo_peer_config_t peer_config = {.allow_loopback = 1, .disable_datachannel = 1};
  const turbo_peer_callbacks_t callbacks = {.on_state_change = ccxml_media_peer_state};
  atomic_store(&ccxml_media_connected, 0);
  turbo_peer_connection_t *peer = turbo_peer_connection_create(&peer_config, &callbacks);
  ccxml_media_peer = peer;
  check_not_null(peer);
  check_not_null(turbo_peer_connection_add_track(peer, TURBO_RTC_MEDIA_TRACK_VIDEO,
                                                  TURBO_MEDIA_DIRECTION_SENDONLY));
  check_greater(turbo_peer_connection_create_offer(peer, offer, sizeof(offer)), 0);
  const char *join = ccxml_join_body;
  const char *assign = ccxml_assign_body;
  const char *script = CCXML_JOIN_POLICY("<accept/>");
  char *script_path = tt_make_temp_file("ccxml-media-grant", ".ccxml");
  check_not_null(script_path);
  check_equal(tt_write_file(script_path, script, strlen(script)), 0);

  config.ccxml_admission_file = script_path;
  room_service_app_server_t *server = room_service_app_server_create(&config);
  ccxml_media_room_server = server;
  check_equal(tt_remove_file(script_path), 0);
  free(script_path);
  check_not_null(server);
  check_equal(room_service_app_server_start(server), 0);
  check_equal(wait_for_http_status_ok(room_url, "/health", 30, 100), 0);

  json_value_t *root = NULL;
  const test_call_identity absent = {1, "00000000000000000000000000000000"};
  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", absent, NULL), 409);
  check_equal(http_post_json_status_with_token(room_url, "/api/v1/join", join, control, &root), 200);
  const test_call_identity first = joined_call(root);
  json_free(root);
  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", first, NULL), 409);
  check_equal(http_post_json_status_with_token(room_url, command_path, assign, control, NULL), 200);
  check_equal(ccxml_media_room_command(room_url, NULL, "issue_call_media_grant", first, NULL), 401);

  const char *replay_bind =
      "{\"type\":\"bind_call_media\",\"room_id\":\"ivr-media\",\"participant_id\":\"replay-caller\","
      "\"grant_id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}";
  const char *replay_revoke =
      "{\"type\":\"revoke_call_media\",\"room_id\":\"ivr-media\",\"participant_id\":\"replay-caller\","
      "\"grant_id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}";
  const int64_t now = (int64_t)time(NULL);
  const turbo_media_auth_config_t auth = {
      .issuer = sfu_config->auth_issuer, .active_key_id = config.sfu_auth_key_id,
      .active_secret = config.sfu_auth_secret,
      .max_ttl_seconds = TURBO_MEDIA_CALL_CONTROL_TTL_SECONDS
  };
  turbo_media_auth_claims_t claims = {
      .subject = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", .audience = "turbomedia-sfu-control",
      .scope = TURBO_MEDIA_CALL_BIND_SCOPE, .room_id = "ivr-media", .participant_id = "replay-caller",
      .issued_at = now, .expires_at = now + TURBO_MEDIA_CALL_CONTROL_TTL_SECONDS
  };
  char *bind_token = turbo_media_auth_issue(&auth, &claims);
  check_not_null(bind_token);
  claims.scope = TURBO_MEDIA_CALL_REVOKE_SCOPE;
  char *revoke_token = turbo_media_auth_issue(&auth, &claims);
  check_not_null(revoke_token);
  check_equal(http_post_json_status_with_token(sfu_url, command_path, replay_bind, sfu_static, NULL), 401);
  check_equal(http_post_json_status_with_token(sfu_url, command_path, replay_bind, bind_token, NULL), 200);
  check_equal(http_post_json_status_with_token(sfu_url, command_path, replay_revoke, revoke_token, NULL), 200);
  check_equal(http_post_json_status_with_token(sfu_url, command_path, replay_bind, bind_token, NULL), 409);
  free(bind_token);
  free(revoke_token);

  chttp_response *response = test_http_request_with_content_type(
      sfu_url, whip, TURBO_HTTP_POST, offer, "application/sdp", NULL, sfu_static, 5000);
  check_not_null(response);
  check_equal(response->status_code, 401u);
  test_http_response_free(response);

  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", first, &root), 200);
  const char *grant = json_string_value(root, "media_token");
  check_not_null(grant);
  check_true(json_int_value(root, "expires_in", 0) > 0);
  char *old_token = app_strdup(grant);
  check_not_null(old_token);
  json_free(root);

  response = test_http_request_with_content_type(
      sfu_url, whip, TURBO_HTTP_POST, offer, "application/sdp", NULL, old_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 201u);
  const char *location = chttp_response_header(response, "Location");
  check_not_null(location);
  char *old_location = app_strdup(location);
  check_not_null(old_location);
  char answer[16384];
  check_true(response->body && response->body_size > 0 && response->body_size < sizeof(answer));
  memcpy(answer, response->body, response->body_size);
  answer[response->body_size] = '\0';
  test_http_response_free(response);
  check_equal(turbo_peer_connection_set_remote_description(peer, "answer", answer), 0);
  const uint64_t connected_deadline = monotonic_ms() + 15000u;
  while (!atomic_load(&ccxml_media_connected) && monotonic_ms() < connected_deadline) {
    turbo_peer_connection_poll(peer);
    app_test_sleep_ms(1);
  }
  check_true(atomic_load(&ccxml_media_connected));

  turbo_sfu_node_t *node = sfu_node_app_server_get_node(ccxml_media_sfu_server);
  turbo_sfu_node_room_stats_t stats;
  check_equal(turbo_sfu_node_get_room_stats(node, "ivr-media", &stats), 0);
  check_equal(stats.session_count, 1);
  check_equal(ccxml_media_room_command(room_url, control, "remove_participant", first, NULL), 200);
  check_equal(turbo_sfu_node_get_room_stats(node, "ivr-media", &stats), 0);
  check_equal(stats.session_count, 0);
  check_equal(turbo_peer_connection_destroy(peer), 0);
  ccxml_media_peer = NULL;

  check_equal(http_post_json_status_with_token(room_url, "/api/v1/join", join, control, &root), 200);
  const test_call_identity second = joined_call(root);
  check_true(second.generation > first.generation);
  json_free(root);
  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", first, NULL), 409);
  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", second, &root), 200);
  const char *new_token = json_string_value(root, "media_token");
  check_not_null(new_token);
  response = test_http_request_with_content_type(
      sfu_url, whep, TURBO_HTTP_POST, offer, "text/plain", NULL, new_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 415u);
  test_http_response_free(response);

  response = test_http_request_with_content_type(
      sfu_url, whip, TURBO_HTTP_POST, offer, "application/sdp", NULL, old_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 401u);
  test_http_response_free(response);
  response = test_http_request_with_content_type(
      sfu_url, whep, TURBO_HTTP_POST, offer, "application/sdp", NULL, old_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 401u);
  test_http_response_free(response);
  response = test_http_request(sfu_url, old_location, TURBO_HTTP_DELETE, NULL, NULL, old_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 401u);
  test_http_response_free(response);
  response = test_http_request_with_content_type(
      sfu_url, whip, TURBO_HTTP_POST, offer, "application/sdp", NULL, new_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 201u);
  test_http_response_free(response);
  /* The second offer has no answering peer. Some ICE SDKs drain outstanding
     checks after the control request's deadline. Retry the same generation. */
  json_value_t *removed = NULL;
  int remove_status = ccxml_media_room_command(room_url, control, "remove_participant", second, &removed);
  int lost_reply = 0;
  const uint64_t remove_deadline = monotonic_ms() + 15000u;
  while ((remove_status == -1 || remove_status == 503) && monotonic_ms() < remove_deadline) {
    if (remove_status == -1) lost_reply = 1;
    json_free(removed);
    remove_status = ccxml_media_room_command(room_url, control, "remove_participant", second, &removed);
  }
  /* A timed-out request can commit before its duplicate reaches the owner.
     Only this generation's explicit stale result can confirm that case. */
  if (lost_reply && remove_status == 409) {
    check_not_null(removed);
    check_equal(json_string_value(removed, "code"), "CCXML_CALL_STALE");
  } else {
    check_equal(remove_status, 200);
  }
  json_free(removed);
  turbo_room_participant_summary_t retired_participant;
  check_equal(turbo_room_service_get_participant_summary(
      room_service_app_server_get_service(ccxml_media_room_server),
      "ivr-media", "caller", &retired_participant), -1);
  check_equal(turbo_sfu_node_get_room_stats(node, "ivr-media", &stats), 0);
  check_equal(stats.session_count, 0);
  json_free(root);

  check_equal(http_post_json_status_with_token(room_url, "/api/v1/join", join, control, &root), 200);
  const test_call_identity third = joined_call(root);
  check_true(third.generation > second.generation);
  json_free(root);
  check_equal(ccxml_media_room_command(room_url, control, "issue_call_media_grant", third, &root), 200);
  const char *shutdown_token = json_string_value(root, "media_token");
  check_not_null(shutdown_token);
  check_equal(room_service_app_server_stop(server), 0);
  check_equal(turbo_room_service_get_participant_summary(
      room_service_app_server_get_service(server), "ivr-media", "caller", &retired_participant), -1);
  check_equal(room_service_app_server_stop(server), 0);
  response = test_http_request_with_content_type(
      sfu_url, whip, TURBO_HTTP_POST, offer, "application/sdp", NULL, shutdown_token, 5000);
  check_not_null(response);
  check_equal(response->status_code, 401u);
  test_http_response_free(response);
  json_free(root);
  free(old_token);
  free(old_location);
  check_equal(room_service_app_server_start(server), 0);
  check_equal(wait_for_http_status_ok(room_url, "/health", 30, 100), 0);
  check_equal(http_post_json_status_with_token(room_url, "/api/v1/join", join, control, &root), 200);
  check_greater(json_int_value(json_object_field(root, "participant"), "call_generation", 0), third.generation);
  json_free(root);
  check_equal(ccxml_media_room_command(room_url, control, "remove_participant", third, NULL), 409);
  check_equal(room_service_app_server_destroy(server), 0);
  ccxml_media_room_server = NULL;
}

static char *shutdown_files[4];

static void start_prompt_service(const room_service_app_config_t *config) {
  room_service_app_server_t *server = room_service_app_server_create(config);
  ccxml_media_room_server = server;
  check_not_null(server);
  check_equal(room_service_app_server_start(server), 0);
  check_equal(wait_for_http_status_ok(ccxml_room_url, "/health", 30, 100), 0);
}

static const char voice_menu_ccxml[] =
      "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
      "<eventprocessor><transition event='connection.alerting'><accept/></transition>"
      "<transition event='connection.connected'>"
      "<dialogstart src=\"'dialog.vxml#first'\" dialogid='dialog' connectionid='event$.connectionid'/>"
      "</transition><transition event='dialog.exit' cond='event$.values == 2'><disconnect/>"
      "</transition></eventprocessor></ccxml>";
static const char voice_menu_vxml[] =
      "<vxml xmlns='http://www.w3.org/2001/vxml' version='2.1' datamodel='cmeta'>"
      "<catch event='nomatch'><goto next='#first'/></catch>"
      "<menu id='first'><choice dtmf='1' next='#second'>Technical support</choice>"
      "<choice dtmf='2' next='#second'>Order status</choice><choice dtmf='3' next='#second'/></menu>"
      "<menu id='second'><choice dtmf='3' next='#done'/></menu>"
      "<form id='done'><block><exit expr='2'/></block></form></vxml>";

static void start_prompt_room(bool records, bool invalid_disconnect,
                              room_service_app_config_t *settings) {
  static const char *const extensions[] = {".ccxml", ".vxml", ".json", ".jsonl"};
  const char *const contents[] = {
    invalid_disconnect ? CCXML_JOIN_POLICY("<accept/></transition>"
                                           "<transition event='connection.disconnected'><accept/>")
                       : voice_menu_ccxml,
    voice_menu_vxml,
    "{\"tenant\":\"team\",\"room\":\"ivr-media\",\"customers\":[]}", ""
  };
  const size_t file_count = records ? 4u : 2u;
  for (size_t i = 0; i < file_count; ++i) {
    shutdown_files[i] = tt_make_temp_file("room-shutdown", extensions[i]);
    check_not_null(shutdown_files[i]);
    check_equal(tt_write_file(shutdown_files[i], contents[i], strlen(contents[i])), 0);
  }
  room_service_app_config_t config;
  start_ccxml_media_sfu(&config);
  config.ccxml_admission_file = shutdown_files[0];
  config.ccxml_voice_dialog_file = shutdown_files[1];
  config.ccxml_customer_file = shutdown_files[2];
  config.ccxml_cdr_file = shutdown_files[3];
  config.ccxml_prompt_worker_tenant = "team";
  config.ccxml_route_count = 2;
  config.ccxml_routes[0] = (room_service_ccxml_route_t){7, "support", "help", 5};
  config.ccxml_routes[1] = (room_service_ccxml_route_t){9, "orders", "sales", 10};
  config.auth_active_key_id = "room-test";
  config.auth_active_secret = "ccxml-test-room-secret-at-least-32-bytes";
  config.control_ws_bind_port = 19489;
  config.control_ws_use_tls = 1;
  config.control_ws_ca_file = IVR_TEST_CERT_DIR "/ivr-test-ca.pem";
  config.control_ws_cert_file = IVR_TEST_CERT_DIR "/ivr-test-server.pem";
  config.control_ws_key_file = IVR_TEST_CERT_DIR "/ivr-test-server-key.pem";
  config.control_ws_worker_identity_count = 1;
  config.control_ws_worker_identities[0] = (room_service_control_worker_identity_t){
    .worker_id = "ivr-test-worker", .generation = 1,
    .active_certificate_sha256 = "sha256:0138f2ccfd470717d1eec4c48e93f84429523decfd15bc55ae6195333fd38a7c",
    .tenant_id = "team", .room_scope = "ivr-media", .call_scope = "caller"
  };
  check_equal(room_service_app_config_validate(&config), 0);
  start_prompt_service(&config);
  *settings = config;
}

static void assign_prompt_room(const room_service_app_config_t *config) {
  turbo_room_service_t *service = room_service_app_server_get_service(ccxml_media_room_server);
  const turbo_room_config_t room = {
    .room_id = config->ccxml_room_id, .room_type = TURBO_ROOM_TYPE_CALL, .created_by = "desk"
  };
  check_equal(turbo_room_service_create_room(service, &room), 0);
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/commands", ccxml_assign_body, config->control_token, NULL), 200);
}

enum { CDR_NORMAL, CDR_HOLD, CDR_FAIL };
static atomic_int cdr_gate, cdr_syncs;

int room_customer_test_fsync(file_t journal) {
  atomic_fetch_add(&cdr_syncs, 1);
  const uint64_t started = monotonic_ms();
  while (atomic_load(&cdr_gate) == CDR_HOLD) {
    if (monotonic_ms() - started > 15000u) return -1;
    sleep_ms(2);
  }
  return atomic_load(&cdr_gate) == CDR_FAIL ? -1 : fs_fsync(journal);
}

static void wait_for_cdr_sync(void) {
  const uint64_t started = monotonic_ms();
  while (!atomic_load(&cdr_syncs) && monotonic_ms() - started < 3000u) sleep_ms(2);
  check_equal(atomic_load(&cdr_syncs), 1);
}

static test_call_identity close_other_caller(const char *token, char *body, size_t capacity) {
  json_value_t *reply = NULL;
  static const char other_join[] = "{\"room_id\":\"ivr-media\",\"room_type\":\"call\","
      "\"participant\":{\"participant_id\":\"other\",\"role\":\"guest\"}}";
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", other_join, token, &reply), 200);
  const test_call_identity other = joined_call(reply);
  json_free(reply);

  const int n = fmt(body, capacity,
      "{{\"type\":\"remove_participant\",\"room_id\":\"ivr-media\",\"participant_id\":\"other\","
      "\"call_generation\":{},\"interaction_id\":\"{}\"}}", other.generation, other.interaction);
  check_true(n > 0 && (size_t)n < capacity);
  check_equal(http_post_json_status_with_token(ccxml_room_url, "/api/v1/commands", body, token, &reply), 503);
  check_equal(json_string_value(reply, "code"), "CALL_MEDIA_CLOSE_PENDING");
  json_free(reply);
  return other;
}

static atomic_bool menu_worker;

bool room_test_prompt_response(const ivr_media_command_t *command,
                               ivr_control_media_observer_ops_t observer, ivr_status_t *status) {
  if (!atomic_load(&menu_worker)) return false;
  if (command->kind != IVR_MEDIA_COMMAND_SESSION_OPEN &&
      command->kind != IVR_MEDIA_COMMAND_SESSION_CLOSE) {
    *status = IVR_EINVAL;
    return true;
  }
  ivr_media_command_result_t result = {
    .call_generation = command->call_generation,
    .operation_generation = command->operation_generation, .status_code = IVR_OK
  };
  memcpy(result.provider_session_id, command->provider_session_id, sizeof(result.provider_session_id));
  *status = observer.on_media_result(observer.context, &result);
  if (*status == IVR_OK && command->kind == IVR_MEDIA_COMMAND_SESSION_OPEN) {
    ivr_media_event_t ready = {.call_generation = command->call_generation, .event_type = "rtc.ready"};
    memcpy(ready.provider_session_id, command->provider_session_id, sizeof(ready.provider_session_id));
    *status = observer.on_media_event(observer.context, &ready);
  }
  return true;
}

static void test_menu_during_journal_sync(void) {
  room_service_app_config_t config;
  start_prompt_room(true, false, &config);
  assign_prompt_room(&config);
  const char *token = config.control_token;
  atomic_store(&cdr_syncs, 0);
  atomic_store(&cdr_gate, CDR_HOLD);
  char body[256];
  close_other_caller(token, body, sizeof(body));
  wait_for_cdr_sync();

  /* Use the actual SFU grants and VoiceXML transitions. Only the external
     worker's open, ready and close observations are supplied by the test. */
  atomic_store(&menu_worker, true);
  json_value_t *reply = NULL;
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", ccxml_join_body, token, &reply), 200);
  const test_call_identity call = joined_call(reply);
  json_free(reply);
  const uint64_t start = monotonic_ms();
  for (;;) {
    const int status = ccxml_media_room_command(ccxml_room_url, token, "issue_call_media_grant", call, &reply);
    if (status == 200) break;
    check_equal(status, 503);
    check_equal(json_string_value(reply, "code"), "CALL_PROMPT_PENDING");
    json_free(reply);
    check_true(monotonic_ms() - start < 3000u);
    sleep_ms(20);
  }
  json_free(reply);
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "set_participant_session_state", call, NULL), 200);
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "get_call_input", call, &reply), 200);
  check_null(json_object_get(reply, "speech_choices"));
  const int first = json_int_value(reply, "input_generation", 0);
  json_free(reply);
  check_equal(first, 1);
  const int64_t now = (int64_t)time(NULL);
  char *customer = issue_room_control_token(config.auth_active_key_id, config.auth_active_secret,
      "room.call.control room.call.speech", config.ccxml_room_id, "caller", now, now + 120);
  check_not_null(customer);
  check_equal(ccxml_media_room_command(ccxml_room_url, customer, "get_call_input", call, &reply), 200);
  const json_value_t *choices = json_object_get(reply, "speech_choices");
  check_not_null(choices);
  check_equal(json_object_size(choices), (size_t)2);
  check_equal(json_get_string(choices, "1"), "technical support");
  check_equal(json_get_string(choices, "2"), "order status");
  check_equal(json_int_value(reply, "input_generation", 0), first);
  json_free(reply);
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "submit_call_dtmf", call, &reply), 200);
  check_greater(json_int_value(reply, "input_generation", 0), first);
  json_free(reply);
  check_equal(ccxml_media_room_command(ccxml_room_url, customer, "get_call_input", call, &reply), 200);
  check_null(json_object_get(reply, "speech_choices"));
  json_free(reply);
  free(customer);
  check_equal(atomic_load(&cdr_syncs), 1);
  atomic_store(&cdr_gate, CDR_NORMAL);
  check_equal(room_service_app_server_stop(ccxml_media_room_server), 0);
  check_equal(atomic_load(&cdr_syncs), 2);
}

static void test_pending_journal(bool fail) {
  room_service_app_config_t config;
  start_prompt_room(true, false, &config);
  const char *token = config.control_token;
  json_value_t *reply = NULL;
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", ccxml_join_body, token, &reply), 200);
  const test_call_identity first = joined_call(reply);
  json_free(reply);
  atomic_store(&cdr_syncs, 0);
  atomic_store(&cdr_gate, CDR_HOLD);
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "remove_participant", first, &reply), 503);
  check_equal(json_string_value(reply, "code"), "CALL_MEDIA_CLOSE_PENDING");
  json_free(reply);
  wait_for_cdr_sync();
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "get_call_input", first, &reply), 409);
  check_equal(json_string_value(reply, "code"), "CCXML_CALL_ENDING");
  json_free(reply);
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", ccxml_join_body, token, &reply), 409);
  check_equal(json_string_value(reply, "code"), "CCXML_CALL_ENDING");
  json_free(reply);
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "remove_participant", first, &reply), 503);
  check_equal(json_string_value(reply, "code"), "CALL_MEDIA_CLOSE_PENDING");
  json_free(reply);

  /* A different customer can join and release its participant while the
     first fsync is held. It must not start a concurrent append. */
  char body[256];
  const test_call_identity other = close_other_caller(token, body, sizeof(body));
  turbo_room_participant_summary_t participant;
  turbo_room_service_t *service = room_service_app_server_get_service(ccxml_media_room_server);
  check_equal(turbo_room_service_get_participant_summary(service, "ivr-media", "other", &participant), -1);
  check_equal(atomic_load(&cdr_syncs), 1);
  if (fail) {
    atomic_store(&cdr_gate, CDR_FAIL);
    const uint64_t started = monotonic_ms();
    for (;;) {
      check_equal(ccxml_media_room_command(ccxml_room_url, token, "remove_participant", first, &reply), 503);
      const bool pending = !strcmp(json_string_value(reply, "code"), "CALL_MEDIA_CLOSE_PENDING");
      if (!pending) break;
      json_free(reply);
      check_true(monotonic_ms() - started < 3000u);
      sleep_ms(5);
    }
    check_equal(json_string_value(reply, "code"), "CCXML_CALL_FAILED");
    json_free(reply);
    check_equal(http_post_json_status_with_token(
        ccxml_room_url, "/api/v1/join", ccxml_join_body, token, &reply), 503);
    check_equal(json_string_value(reply, "code"), "CALL_RECORD_UNAVAILABLE");
    json_free(reply);
    check_equal(http_post_json_status_with_token(ccxml_room_url, "/api/v1/commands", body, token, &reply), 503);
    check_equal(json_string_value(reply, "code"), "CCXML_CALL_FAILED");
    json_free(reply);
    check_equal(room_service_app_server_stop(ccxml_media_room_server), -1);
    check_equal(room_service_app_server_stop(ccxml_media_room_server), 0);
    check_equal(room_service_app_server_destroy(ccxml_media_room_server), -1);
    check_equal(room_service_app_server_destroy(ccxml_media_room_server), 0);
    ccxml_media_room_server = NULL;
    check_equal(atomic_load(&cdr_syncs), 1);
  } else {
    check_equal(room_service_app_server_stop(ccxml_media_room_server), -1);
    atomic_store(&cdr_gate, CDR_NORMAL);
    check_equal(room_service_app_server_stop(ccxml_media_room_server), 0);
    check_equal(atomic_load(&cdr_syncs), 2);
    size_t size;
    char *text = tt_read_file(config.ccxml_cdr_file, &size);
    check_not_null(text);
    char *split = strchr(text, '\n');
    check_not_null(split);
    *split++ = 0;
    check_contains(text, first.interaction);
    check_contains(split, other.interaction);
    check_true(strchr(split, '\n') == text + size - 1);
    free(text);
  }
}

static void test_recreated_call_identity(bool sip) {
  static const char sip_join[] = "{\"room_id\":\"ivr-media\",\"room_type\":\"call\","
      "\"sip_caller\":\"\",\"participant\":{\"participant_id\":\"caller\",\"role\":\"guest\"}}";
  const char *join = sip ? sip_join : ccxml_join_body;
  room_service_app_config_t config;
  start_prompt_room(sip, false, &config);
  const int64_t now = (int64_t)time(NULL);
  char *token = issue_room_control_token(config.auth_active_key_id, config.auth_active_secret,
      sip ? "room.call.control room.call.sip" : "room.call.control", config.ccxml_room_id,
      "caller", now, now + 120);
  check_not_null(token);
  assign_prompt_room(&config);
  json_value_t *reply = NULL;
  check_equal(http_post_json_status_with_token(ccxml_room_url, "/api/v1/join", join, token, &reply), 200);
  const test_call_identity old = joined_call(reply);
  json_free(reply);

  /* Keep the same SFU, signed credentials and (for SIP) CDR file. Only the
     RoomService instance and its in-memory generation counter are replaced. */
  room_service_app_server_destroy(ccxml_media_room_server);
  ccxml_media_room_server = NULL;
  start_prompt_service(&config);
  assign_prompt_room(&config);
  check_equal(http_post_json_status_with_token(ccxml_room_url, "/api/v1/join", join, token, &reply), 200);
  const test_call_identity current = joined_call(reply);
  json_free(reply);
  check_equal(current.generation, old.generation);
  check_true(strcmp(current.interaction, old.interaction) != 0);

  static const char *const commands[] = {
    "issue_call_media_grant", "get_call_input", "submit_call_dtmf", "call_media_published",
    "call_media_ready", "set_participant_session_state", "remove_participant"
  };
  for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
    check_equal(ccxml_media_room_command(ccxml_room_url, token, commands[i], old, &reply), 409);
    check_equal(json_string_value(reply, "code"), "CCXML_CALL_STALE");
    json_free(reply);
  }
  test_call_identity wrong = current;
  ++wrong.generation;
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "remove_participant", wrong, &reply), 409);
  check_equal(json_string_value(reply, "code"), "CCXML_CALL_STALE");
  json_free(reply);

  static const char *const invalid[] = {
    "", ",\"interaction_id\":42", ",\"interaction_id\":\"abc\"",
    ",\"interaction_id\":\"0123456789abcdef0123456789abcdeF\"",
    ",\"interaction_id\":\"0123456789abcdef0123456789abcdef0\""
  };
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    char body[256];
    const int size = fmt(body, sizeof(body),
        "{{\"type\":\"remove_participant\",\"room_id\":\"ivr-media\",\"participant_id\":\"caller\","
        "\"call_generation\":{}{}}}", current.generation, invalid[i]);
    check_true(size > 0 && (size_t)size < sizeof(body));
    check_equal(http_post_json_status_with_token(
        ccxml_room_url, "/api/v1/commands", body, token, &reply), 400);
    check_equal(json_string_value(reply, "code"), "INVALID_REQUEST");
    json_free(reply);
  }
  check_equal(ccxml_media_room_command(ccxml_room_url, token, "remove_participant", current, &reply),
              sip ? 503 : 200);
  if (sip) check_equal(json_string_value(reply, "code"), "CALL_MEDIA_CLOSE_PENDING");
  json_free(reply);
  free(token);
}

static void test_handoff_claim_isolation(void) {
  room_service_app_config_t config;
  start_prompt_room(false, false, &config);
  room_service_app_server_t *server = ccxml_media_room_server;
  turbo_room_service_t *service = room_service_app_server_get_service(server);
  const char *queue = config.ccxml_routes[0].queue;
  const char *route = config.sfu_control_url;
  assign_prompt_room(&config);
  room_handoff_t cancelled = {0}, first = {0}, second = {0};
  turbo_call_center_agent_state_summary_t seat;
  turbo_call_center_queue_entry_summary_t head;
  const uint64_t now = monotonic_ms();
  check_equal(room_handoff_enqueue(&cancelled, server, queue, 0, "earlier", now), 0);
  check_equal(room_handoff_enqueue(&first, server, queue, 0, "alice", now), 0);
  check_equal(room_handoff_offer(&cancelled, server, "earlier-seat", now), 0);
  check_equal(room_handoff_offer(&first, server, "seat-a", now), 0);
  /* The next enqueue compacts the queue, moving both entries of the live pair. */
  check_equal(room_handoff_release(&cancelled, server), 0);
  first.state = HANDOFF_CONNECTING;
  first.accepted_at = now;
  check_equal(room_handoff_media(&first, server, route, true), 0);
  sfu_node_app_server_stop(ccxml_media_sfu_server);
  check_equal(room_handoff_media(&first, server, route, false), -1);
  check_true(first.grants[AGENT_RX].bound);

  /* Hold the failed revoke past the ordinary lease. Observe automatic
     recovery on a separate queue in the same service as a positive control. */
  const turbo_call_center_queue_entry_config_t ordinary[] = {
    {"sales", TURBO_CALL_CENTER_QUEUE_CALLER, "sales-caller", "customer", 0},
    {"sales", TURBO_CALL_CENTER_QUEUE_CALLEE, "sales-seat", "operator", 0}
  };
  for (size_t i = 0; i < sizeof(ordinary) / sizeof(ordinary[0]); ++i)
    check_equal(turbo_room_service_enqueue_call_center_queue_entry(service, &ordinary[i]), 0);
  turbo_call_center_queue_match_summary_t match;
  check_equal(turbo_room_service_claim_call_center_queue_match(service, "sales", &match), 0);
  check_true(match.matched);
  const uint64_t claimed = monotonic_ms();
  sleep_ms(30100);
  check_true(monotonic_ms() - claimed > 30000u);
  check_equal(turbo_room_service_peek_call_center_queue_entry(
      service, "sales", TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
  check_equal(head.entry_id, ordinary[0].entry_id);
  check_equal(turbo_room_service_get_call_center_agent_state(service, "operator", &seat), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_AVAILABLE);
  check_equal(sfu_node_app_server_start(ccxml_media_sfu_server), 0);
  check_equal(wait_for_http_status_ok(route, "/health", 30, 100), 0);
  check_equal(room_handoff_enqueue(&second, server, queue, 0, "bob", monotonic_ms()), 0);
  check_equal(turbo_room_service_peek_call_center_queue_entry(
      service, queue, TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
  check_equal(head.entry_id, second.customer_entry);
  check_equal(turbo_room_service_get_call_center_agent_state(service, "seat-a", &seat), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_RESERVED);
  check_equal(turbo_room_service_set_call_center_agent_state(
      service, "seat-a", TURBO_CALL_CENTER_AGENT_AVAILABLE), TURBO_CALL_CENTER_AGENT_MANAGED);
  check_equal(room_handoff_offer(&second, server, "seat-b", monotonic_ms()), 0);
  second.state = HANDOFF_CONNECTING;
  second.accepted_at = monotonic_ms();
  check_equal(room_handoff_media(&second, server, route, true), 0);
  check_equal(room_handoff_confirm(&second, server, false), 0);
  check_equal(room_handoff_confirm(&second, server, true), 0);
  check_equal(second.state, HANDOFF_ACTIVE);
  int recovered = -1;
  check_equal(turbo_room_service_recover_stale_call_center_queue_claims(
      service, queue, 0, &recovered), 0);
  check_equal(recovered, 0);

  check_equal(room_handoff_media(&first, server, route, false), 0);
  const room_handoff_t stale = first;
  check_equal(room_handoff_release(&first, server), 0);
  check_equal(turbo_room_service_rollback_call_center_queue_match(
      service, queue, stale.customer_entry, stale.offer), -1);
  check_equal(turbo_room_service_get_call_center_agent_state(service, "seat-a", &seat), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_AVAILABLE);
  check_equal(turbo_room_service_get_call_center_agent_state(service, "seat-b", &seat), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_BUSY);
  check_equal(turbo_room_service_set_call_center_agent_state(
      service, "seat-b", TURBO_CALL_CENTER_AGENT_AVAILABLE), TURBO_CALL_CENTER_AGENT_MANAGED);
  check_equal(room_handoff_media(&second, server, route, false), 0);
  check_equal(room_handoff_release(&second, server), 0);
  check_equal(turbo_room_service_get_call_center_agent_state(service, "seat-b", &seat), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_WRAP_UP);
  check_equal(turbo_room_service_set_call_center_agent_state(
      service, "seat-b", TURBO_CALL_CENTER_AGENT_AVAILABLE), TURBO_CALL_CENTER_AGENT_MANAGED);
  check_equal(room_service_shift_transition(service, "seat-b", ROOM_SHIFT_RESUME, NULL), 1);
  check_equal(room_service_shift_transition(service, "seat-b", ROOM_SHIFT_SIGN_OUT, NULL), 0);
  check_equal(room_service_shift_transition(service, "seat-b", ROOM_SHIFT_SIGN_IN, &seat.state), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_WRAP_UP);
  check_equal(room_service_shift_transition(service, "seat-b", ROOM_SHIFT_FINISH, &seat.state), 0);
  check_equal(seat.state, TURBO_CALL_CENTER_AGENT_AVAILABLE);
  check_equal(room_service_shift_transition(service, "seat-b", ROOM_SHIFT_FINISH, NULL), 1);
  int depth = -1;
  check_equal(turbo_room_service_get_call_center_queue_depth(
      service, queue, TURBO_CALL_CENTER_QUEUE_CALLER, &depth), 0);
  check_equal(depth, 0);
  check_equal(turbo_room_service_get_call_center_queue_depth(
      service, queue, TURBO_CALL_CENTER_QUEUE_CALLEE, &depth), 0);
  check_equal(depth, 0);
}

static void test_prompt_admission_timeout(bool records) {
  room_service_app_config_t config;
  start_prompt_room(records, false, &config);
  turbo_room_service_t *service = room_service_app_server_get_service(ccxml_media_room_server);
  turbo_room_participant_summary_t participant;
  const uint64_t started = monotonic_ms();
  json_value_t *joined = NULL;
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", ccxml_join_body, config.control_token, &joined), 200);
  const test_call_identity original = joined_call(joined);
  json_free(joined);
  check_equal(turbo_room_service_get_participant_summary(service, "ivr-media", "caller", &participant), 0);
  check_equal(participant.call_generation, (uint64_t)original.generation);
  test_call_identity preceding = {0};
  if (records) {
    /* Hold a different call in fsync across the admission deadline. */
    sleep_ms(25000);
    atomic_store(&cdr_syncs, 0);
    atomic_store(&cdr_gate, CDR_HOLD);
    char body[256];
    preceding = close_other_caller(config.control_token, body, sizeof(body));
    wait_for_cdr_sync();
  }
  /* A lost join response leaves the client with no generation to close.
     Observe cleanup without sending a command that might cause it. */
  while (turbo_room_service_get_participant_summary(service, "ivr-media", "caller", &participant) == 0 &&
         monotonic_ms() - started < 35000u)
    sleep_ms(50);
  check_equal(turbo_room_service_get_participant_summary(service, "ivr-media", "caller", &participant), -1);
  check_true(monotonic_ms() - started >= 30000u);
  if (records) {
    check_equal(atomic_load(&cdr_syncs), 1);
    atomic_store(&cdr_gate, CDR_NORMAL);
    check_equal(room_service_app_server_stop(ccxml_media_room_server), 0);
    check_equal(atomic_load(&cdr_syncs), 2);
    size_t size;
    char *line = tt_read_file(config.ccxml_cdr_file, &size);
    check_not_null(line);
    char *second = strchr(line, '\n');
    check_not_null(second);
    *second++ = 0;
    check_contains(line, preceding.interaction);
    check_true(strchr(second, '\n') == line + size - 1);
    json_value_t *record = json_parse(second, strlen(second) - 1);
    free(line);
    check_not_null(record);
    check_equal(json_string_value(record, "outcome"), "timeout");
    check_equal(json_string_value(record, "interaction_id"), original.interaction);
    json_free(record);
  } else {
    check_equal(http_post_json_status_with_token(
        ccxml_room_url, "/api/v1/join", ccxml_join_body, config.control_token, NULL), 200);
    check_equal(ccxml_media_room_command(ccxml_room_url, config.control_token,
                                         "remove_participant", original, NULL), 409);
    check_equal(turbo_room_service_get_participant_summary(service, "ivr-media", "caller", &participant), 0);
    check_greater(participant.call_generation, (uint32_t)original.generation);
  }
}

static void test_ccxml_shutdown(bool sfu_outage) {
  room_service_app_config_t config;
  start_prompt_room(true, !sfu_outage, &config);
  room_service_app_server_t *server = ccxml_media_room_server;
  const char *control = config.control_token;
  json_value_t *result = NULL;
  check_equal(http_post_json_status_with_token(
      ccxml_room_url, "/api/v1/join", ccxml_join_body, control, &result), 200);
  const test_call_identity admitted = joined_call(result);
  json_free(result);
  turbo_room_participant_summary_t participant;
  if (sfu_outage) {
    check_equal(http_post_json_status_with_token(
        ccxml_room_url, "/api/v1/commands", ccxml_assign_body, control, NULL), 200);
    /* Bind the prompt grant without registering a Worker. The server must
       retain the participant and its journal reservation until SFU revocation. */
    check_equal(ccxml_media_room_command(
        ccxml_room_url, control, "issue_call_media_grant", admitted, &result), 503);
    check_equal(json_string_value(result, "code"), "CALL_PROMPT_PENDING");
    json_free(result);
    sfu_node_app_server_stop(ccxml_media_sfu_server);
    int stopped = room_service_app_server_stop(server);
    int retained = turbo_room_service_get_participant_summary(
        room_service_app_server_get_service(server), "ivr-media", "caller", &participant);
    check_equal(sfu_node_app_server_start(ccxml_media_sfu_server), 0);
    check_equal(stopped, -1);
    check_equal(retained, 0);
    check_equal(participant.call_generation, (uint32_t)admitted.generation);
    check_equal(wait_for_http_status_ok(config.sfu_control_url, "/health", 30, 100), 0);
  } else {
    /* A disconnected call cannot be accepted again. Propagate the prompt
       owner's terminal error even though it has already released the slot. */
    check_equal(room_service_app_server_stop(server), -1);
  }
  check_equal(room_service_app_server_stop(server), 0);
  check_equal(room_service_app_server_stop(server), 0);
  check_equal(turbo_room_service_get_participant_summary(
      room_service_app_server_get_service(server), "ivr-media", "caller", &participant), -1);
  check_equal(room_service_app_server_destroy(server), 0);
  ccxml_media_room_server = NULL;
  size_t size;
  char *line = tt_read_file(config.ccxml_cdr_file, &size);
  check_not_null(line);
  check_greater(size, (size_t)0);
  check_true(memchr(line, '\n', size) == line + size - 1);
  result = json_parse(line, size - 1);
  free(line);
  check_not_null(result);
  check_equal(json_string_value(result, "outcome"), sfu_outage ? "shutdown" : "failed");
  check_equal(json_int_value(result, "talk_ms", -1), 0);
  check_equal(json_int_value(result, "queue_ms", -1), 0);
  json_free(result);
  room_customer_store *reopened = room_customers_open(&config);
  check_not_null(reopened);
  check_equal(room_customers_close(&reopened), 0);
}

static void test_room_service_ccxml_join(const char *script, int expected_status,
                                         int disconnect_on_connect) {
  const char *base_url = "http://127.0.0.1:19485";
  static const char token[] = "ccxml-room-control-token";
  static const char join[] =
      "{\"room_id\":\"ivr-room\",\"room_type\":\"call\","
      "\"participant\":{\"participant_id\":\"caller\",\"role\":\"guest\"}}";
  static const char add_participant[] =
      "{\"type\":\"add_participant\",\"room_id\":\"ivr-room\","
      "\"participant\":{\"participant_id\":\"caller\",\"role\":\"guest\"}}";
  room_service_app_config_t config;
  room_service_app_config_init(&config);
  char *script_path = tt_make_temp_file("ccxml-policy", ".ccxml");
  check_not_null(script_path);
  check_equal(tt_write_file(script_path, script, strlen(script)), 0);
  char toml[4096];
  const int toml_size = fmt(toml, sizeof(toml),
      "[server]\nhost = \"127.0.0.1\"\nport = 19485\n"
      "[control]\ntoken = \"ccxml-room-control-token\"\n"
      "[ccxml]\nroom_id = \"ivr-room\"\nadmission_file = '{}'\n",
      script_path);
  check_true(toml_size > 0 && (size_t)toml_size < sizeof(toml));
  char *path = tt_make_temp_file("ccxml-room", ".toml");
  check_not_null(path);
  check_equal(tt_write_file(path, toml, (size_t)toml_size), 0);
  const int load_status = room_service_app_config_load(&config, path);
  check_equal(tt_remove_file(path), 0);
  free(path);
  check_equal(load_status, 0);

  room_service_app_server_t *server = room_service_app_server_create(&config);
  check_equal(tt_remove_file(script_path), 0);
  free(script_path);
  if (expected_status == 0) {
    check_null(server);
    room_service_app_config_cleanup(&config);
    return;
  }
  check_not_null(server);
  check_equal(room_service_app_server_start(server), 0);
  check_equal(wait_for_http_status_ok(base_url, "/health", 30, 100), 0);
  check_equal(http_post_json_status_with_token(
                  base_url, "/api/v1/join", join, NULL, NULL), 401);
  check_equal(http_post_json_status_with_token(
                  base_url, "/api/v1/commands", add_participant, token, NULL), 403);
  json_value_t *join_result = NULL;
  check_equal(http_post_json_status_with_token(
                  base_url, "/api/v1/join", join, token, &join_result), expected_status);

  turbo_room_service_t *rooms = room_service_app_server_get_service(server);
  turbo_room_summary_t room;
  if (expected_status == 200) {
    const test_call_identity original = joined_call(join_result);
    const int generation = original.generation;
    json_free(join_result);
    join_result = NULL;
    check_equal(http_post_json_status_with_token(
                    base_url, "/api/v1/join", join, token, &join_result), 200);
    const test_call_identity repeated = joined_call(join_result);
    check_equal(repeated.generation, generation);
    check_equal(repeated.interaction, original.interaction);
    check_equal(turbo_room_service_get_room_summary(rooms, "ivr-room", &room), 0);
    check_equal(room.participant_count, 1);

    if (disconnect_on_connect) {
      static const char close_room[] =
          "{\"type\":\"close_room\",\"room_id\":\"ivr-room\"}";
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", close_room, token, NULL), 409);
      char connected[256];
      const int connected_size = fmt(connected, sizeof(connected),
          "{{\"type\":\"set_participant_session_state\",\"room_id\":\"ivr-room\","
          "\"participant_id\":\"caller\",\"session_state\":\"connected\","
          "\"call_generation\":{},\"interaction_id\":\"{}\"}}", generation, original.interaction);
      check_true(connected_size > 0 && (size_t)connected_size < sizeof(connected));
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", connected, token, NULL), 200);
      check_equal(turbo_room_service_get_room_summary(rooms, "ivr-room", &room), 0);
      check_equal(room.participant_count, 0);

      json_free(join_result);
      join_result = NULL;
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/join", join, token, &join_result), 200);
      const test_call_identity next = joined_call(join_result);
      const int next_generation = next.generation;
      check_true(strcmp(next.interaction, original.interaction) != 0);
      check_true(next_generation > generation);
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", connected, token, NULL), 409);

      char remove[256];
      const char *remove_format =
          "{{\"type\":\"remove_participant\",\"room_id\":\"ivr-room\","
          "\"participant_id\":\"caller\",\"call_generation\":{},\"interaction_id\":\"{}\"}}";
      int remove_size = fmt(remove, sizeof(remove), remove_format, generation, original.interaction);
      check_true(remove_size > 0 && (size_t)remove_size < sizeof(remove));
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", remove, token, NULL), 409);
      turbo_room_participant_summary_t current;
      check_equal(turbo_room_service_get_participant_summary(
                      rooms, "ivr-room", "caller", &current), 0);
      check_equal(current.call_generation, (uint64_t)next_generation);
      check_equal(current.session_state, TURBO_PARTICIPANT_SESSION_NONE);

      remove_size = fmt(remove, sizeof(remove), remove_format, next_generation, next.interaction);
      check_true(remove_size > 0 && (size_t)remove_size < sizeof(remove));
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", remove, token, NULL), 200);
      check_equal(http_post_json_status_with_token(
                      base_url, "/api/v1/commands", close_room, token, NULL), 200);
    }
  } else {
    check_not_equal(turbo_room_service_get_room_summary(rooms, "ivr-room", &room), 0);
  }
  json_free(join_result);
  check_equal(room_service_app_server_destroy(server), 0);
  room_service_app_config_cleanup(&config);
}

static room_service_app_server_t *voice_menu_server;
static room_service_app_config_t voice_menu_config;

static int post_voice_menu_command(const char *token, const char *type, const char *participant,
                                  test_call_identity call, int input_generation, const char *digit,
                                  json_value_t **result) {
  char body[320];
  const int size = fmt(body, sizeof(body),
      "{{\"type\":\"{}\",\"room_id\":\"ivr-menu\",\"participant_id\":\"{}\","
      "\"call_generation\":{},\"interaction_id\":\"{}\",\"input_generation\":{},"
      "\"digit\":\"{}\",\"session_state\":\"connected\"}}",
      type, participant, call.generation, call.interaction, input_generation, digit);
  if (size <= 0 || (size_t)size >= sizeof(body)) return -1;
  return http_post_json_status_with_token("http://127.0.0.1:19488", "/api/v1/commands",
                                         body, token, result);
}

static void test_room_service_voice_menu(void) {
  static const char join[] = "{\"room_id\":\"ivr-menu\",\"room_type\":\"call\","
      "\"participant\":{\"participant_id\":\"caller\",\"role\":\"guest\"}}";
  static const char join_other[] = "{\"room_id\":\"ivr-menu\",\"room_type\":\"call\","
      "\"participant\":{\"participant_id\":\"other\",\"role\":\"guest\"}}";
  const char *base_url = "http://127.0.0.1:19488";
  const char *token = "voice-menu-test-token";
  char *ccxml_path = tt_make_temp_file("ivr-menu", ".ccxml");
  char *vxml_path = tt_make_temp_file("ivr-menu", ".vxml");
  char *toml_path = tt_make_temp_file("ivr-menu", ".toml");
  check_not_null(ccxml_path);
  check_not_null(vxml_path);
  check_not_null(toml_path);
  check_equal(tt_write_file(ccxml_path, voice_menu_ccxml, sizeof(voice_menu_ccxml) - 1u), 0);
  check_equal(tt_write_file(vxml_path, voice_menu_vxml, sizeof(voice_menu_vxml) - 1u), 0);
  char toml[4096];
  const int size = fmt(toml, sizeof(toml),
      "[server]\nhost = '127.0.0.1'\nport = 19488\n"
      "[control]\ntoken = '{}'\n[ccxml]\nroom_id = 'ivr-menu'\n"
      "admission_file = '{}'\nvoice_dialog_file = '{}'\n", token, ccxml_path, vxml_path);
  check_true(size > 0 && (size_t)size < sizeof(toml));
  check_equal(tt_write_file(toml_path, toml, (size_t)size), 0);
  room_service_app_config_init(&voice_menu_config);
  check_equal(room_service_app_config_load(&voice_menu_config, toml_path), 0);
  voice_menu_config.ccxml_route_count = 1;
  voice_menu_config.ccxml_routes[0] = (room_service_ccxml_route_t){7, "support", "help", 5};
  check_equal(room_service_app_config_validate(&voice_menu_config), -1);
  voice_menu_config.ccxml_route_count = 0;
  voice_menu_config.ccxml_customer_file = "customers.json";
  check_equal(room_service_app_config_validate(&voice_menu_config), -1);
  voice_menu_config.ccxml_cdr_file = "calls.jsonl";
  check_equal(room_service_app_config_validate(&voice_menu_config), -1);
  voice_menu_config.ccxml_customer_file = voice_menu_config.ccxml_cdr_file = NULL;
  check_equal(room_service_app_config_validate(&voice_menu_config), 0);
  voice_menu_server = room_service_app_server_create(&voice_menu_config);
  check_equal(tt_remove_file(ccxml_path), 0);
  check_equal(tt_remove_file(vxml_path), 0);
  check_equal(tt_remove_file(toml_path), 0);
  free(ccxml_path);
  free(vxml_path);
  free(toml_path);
  check_not_null(voice_menu_server);
  check_equal(room_service_app_server_start(voice_menu_server), 0);
  check_equal(wait_for_http_status_ok(base_url, "/health", 30, 100), 0);

  json_value_t *root = NULL;
  check_equal(http_post_json_status_with_token(base_url, "/api/v1/join", join, token, &root), 200);
  const test_call_identity caller = joined_call(root);
  json_free(root);
  check_equal(post_voice_menu_command(token, "get_call_input", "caller", caller, 0, "", NULL), 409);
  check_equal(post_voice_menu_command(token, "set_participant_session_state", "caller", caller, 0, "", NULL), 200);
  check_equal(post_voice_menu_command(NULL, "get_call_input", "caller", caller, 0, "", NULL), 401);
  const int input_status = post_voice_menu_command(token, "get_call_input", "caller", caller, 0, "", &root);
  check(input_status == 200, "get_call_input returned %d (%s)", input_status,
        root ? json_string_value(root, "code") : "no response");
  const int first = json_int_value(root, "input_generation", 0);
  json_free(root);
  check_true(first > 0);
  check_equal(post_voice_menu_command(NULL, "submit_call_dtmf", "caller", caller, first, "1", NULL), 401);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, first, "11", NULL), 400);

  check_equal(http_post_json_status_with_token(base_url, "/api/v1/join", join_other, token, &root), 200);
  const test_call_identity other = joined_call(root);
  json_free(root);
  check_true(other.generation > caller.generation);
  check_equal(post_voice_menu_command(token, "set_participant_session_state", "other", other, 0, "", NULL), 200);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "other", caller, first, "1", NULL), 409);

  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, first, "9", &root), 200);
  const int retry = json_int_value(root, "input_generation", 0);
  json_free(root);
  check_true(retry > first);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, first, "1", NULL), 409);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, retry, "1", &root), 200);
  const int second = json_int_value(root, "input_generation", 0);
  json_free(root);
  check_true(second > retry);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, retry, "3", NULL), 409);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, second, "3", NULL), 200);
  turbo_room_participant_summary_t participant;
  check_not_equal(turbo_room_service_get_participant_summary(
      room_service_app_server_get_service(voice_menu_server), "ivr-menu", "caller", &participant), 0);
  check_equal(post_voice_menu_command(token, "submit_call_dtmf", "caller", caller, second, "3", NULL), 409);
  check_equal(post_voice_menu_command(token, "get_call_input", "other", other, 0, "", &root), 200);
  check_equal(json_int_value(root, "input_generation", 0), first);
  json_free(root);
  check_equal(post_voice_menu_command(token, "remove_participant", "other", other, 0, "", NULL), 200);
  check_equal(post_voice_menu_command(token, "get_call_input", "other", other, 0, "", NULL), 409);
}
#endif

static void test_room_service_assign_sfu_rejects_closed_room_and_skips_draining_node(void) {
  sfu_node_app_config_t sfu_a_config;
  sfu_node_app_config_t sfu_b_config;
  room_service_app_config_t room_config;
  sfu_node_app_server_t *sfu_a = NULL;
  sfu_node_app_server_t *sfu_b = NULL;
  room_service_app_server_t *room_server = NULL;
  turbo_room_service_t *service = NULL;
  json_value_t *root = NULL;
  json_value_t *room = NULL;
  room_service_sfu_track_subscription_t sfu_sub;
  const char *sfu_a_base_url = "http://127.0.0.1:19492";
  const char *sfu_b_base_url = "http://127.0.0.1:19493";
  const char *room_base_url = "http://127.0.0.1:19494";
  int status = 0;

  sfu_node_app_config_init(&sfu_a_config);
  sfu_a_config.bind_host = "0.0.0.0";
  sfu_a_config.bind_port = 19492;
  sfu_a_config.node_id = "sfu-drain-a";

  sfu_node_app_config_init(&sfu_b_config);
  sfu_b_config.bind_host = "0.0.0.0";
  sfu_b_config.bind_port = 19493;
  sfu_b_config.node_id = "sfu-drain-b";

  room_service_app_config_init(&room_config);
  room_config.bind_host = "0.0.0.0";
  room_config.bind_port = 19494;
  room_config.node_id = "room-service-drain-test";
  room_config.sfu_nodes =
      "sfu-drain-a=http://127.0.0.1:19492,sfu-drain-b=http://127.0.0.1:19493";

  sfu_a = sfu_node_app_server_create(&sfu_a_config);
  check_not_null(sfu_a);
  check_equal(sfu_node_app_server_start(sfu_a), 0);
  check_equal(wait_for_http_status_ok(sfu_a_base_url, "/health", 30, 100), 0);
  check_equal(sfu_node_app_server_set_draining(sfu_a, 1), 0);

  sfu_b = sfu_node_app_server_create(&sfu_b_config);
  check_not_null(sfu_b);
  check_equal(sfu_node_app_server_start(sfu_b), 0);
  check_equal(wait_for_http_status_ok(sfu_b_base_url, "/health", 30, 100), 0);

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  service = room_service_app_server_get_service(room_server);
  check_not_null(service);
  check_equal(room_service_app_server_start(room_server), 0);
  check_equal(wait_for_http_status_ok(room_base_url, "/health", 30, 100), 0);

  /* Closed rooms must reject SFU node assignment directly. */
  {
    turbo_room_config_t closed_room = {
        .room_id = "room-closed-assign",
        .room_type = TURBO_ROOM_TYPE_CONFERENCE,
        .created_by = "host",
    };
    check_equal(turbo_room_service_create_room(service, &closed_room), 0);
    check_equal(turbo_room_service_close_room(service, "room-closed-assign"), 0);
    check_not_equal(turbo_room_service_assign_sfu_node(
                        service, "room-closed-assign", "sfu-drain-b"), 0);
  }

  /* Automatic SFU selection skips draining sfu-drain-a and commits sfu-drain-b. */
  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"create_room\",\"room_id\":\"room-drain-failover\","
      "\"room_type\":\"conference\",\"created_by\":\"host\"}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  status = http_post_json_status(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"assign_sfu_node\",\"room_id\":\"room-drain-failover\"}",
      &root);
  check_equal(status, 200);
  check_not_null(root);
  room = json_object_field(root, "room");
  check_not_null(room);
  check_equal(json_string_value(room, "assigned_sfu_node"), "sfu-drain-b");
  json_free(root);
  root = NULL;

  /* set_track_muted must sync to the assigned SFU node. */
  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"add_participant\",\"room_id\":\"room-drain-failover\","
      "\"participant\":{\"participant_id\":\"alice\",\"user_id\":\"u-a\","
      "\"display_name\":\"Alice\",\"role\":\"host\"}}");
  check_not_null(root);
  check(json_string_value(root, "warning_code") == NULL,
        "unexpected warning_code=%s warning_message=%s",
        json_string_value(root, "warning_code"),
        json_string_value(root, "warning"));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"add_participant\",\"room_id\":\"room-drain-failover\","
      "\"participant\":{\"participant_id\":\"bob\",\"user_id\":\"u-b\","
      "\"display_name\":\"Bob\",\"role\":\"guest\"}}");
  check_not_null(root);
  check(json_string_value(root, "warning_code") == NULL,
        "unexpected warning_code=%s warning_message=%s",
        json_string_value(root, "warning_code"),
        json_string_value(root, "warning"));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"publish_track\",\"room_id\":\"room-drain-failover\","
      "\"track\":{\"track_id\":\"alice-mic\",\"owner_participant_id\":\"alice\","
      "\"kind\":\"audio\",\"source\":\"mic\",\"codec_name\":\"opus\","
      "\"main_ssrc\":4201,\"layer_ssrcs\":[4201]}}");
  check_not_null(root);
  check(json_string_value(root, "warning_code") == NULL,
        "unexpected warning_code=%s warning_message=%s",
        json_string_value(root, "warning_code"),
        json_string_value(root, "warning"));
  json_free(root);
  root = NULL;

  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"set_subscription\",\"room_id\":\"room-drain-failover\","
      "\"subscription\":{\"subscriber_participant_id\":\"bob\","
      "\"track_id\":\"alice-mic\",\"enabled\":true,\"target_layer\":\"high\"}}");
  check_not_null(root);
  check(json_string_value(root, "warning_code") == NULL,
        "unexpected warning_code=%s warning_message=%s",
        json_string_value(root, "warning_code"),
        json_string_value(root, "warning"));
  json_free(root);
  root = NULL;

  memset(&sfu_sub, 0, sizeof(sfu_sub));
  check_equal(room_service_app_server_fetch_track_subscription(
                  room_server, "room-drain-failover", "bob", "alice-mic", &sfu_sub),
              0);
  check_true(sfu_sub.found);
  check_true(sfu_sub.enabled);

  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"set_track_muted\",\"room_id\":\"room-drain-failover\","
      "\"track_id\":\"alice-mic\",\"muted\":true}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  memset(&sfu_sub, 0, sizeof(sfu_sub));
  check_equal(room_service_app_server_fetch_track_subscription(
                  room_server, "room-drain-failover", "bob", "alice-mic", &sfu_sub),
              0);
  check_true(sfu_sub.muted);

  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"set_track_muted\",\"room_id\":\"room-drain-failover\","
      "\"track_id\":\"alice-mic\",\"muted\":false}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  memset(&sfu_sub, 0, sizeof(sfu_sub));
  check_equal(room_service_app_server_fetch_track_subscription(
                  room_server, "room-drain-failover", "bob", "alice-mic", &sfu_sub),
              0);
  check_true(sfu_sub.enabled);
  check_false(sfu_sub.muted);

  /* When every SFU node is draining, auto-assign must fail with 409 and leave room unassigned. */
  check_equal(sfu_node_app_server_set_draining(sfu_b, 1), 0);
  root = http_post_json_result(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"create_room\",\"room_id\":\"room-all-draining\","
      "\"room_type\":\"conference\",\"created_by\":\"host\"}");
  check_not_null(root);
  json_free(root);
  root = NULL;

  status = http_post_json_status(
      room_base_url, "/api/v1/commands",
      "{\"type\":\"assign_sfu_node\",\"room_id\":\"room-all-draining\"}",
      &root);
  check_equal(status, 409);
  check_not_null(root);
  check_equal(json_string_value(root, "code"), "NO_SFU_NODE_AVAILABLE");
  json_free(root);
  root = NULL;

  {
    turbo_room_summary_t summary;
    memset(&summary, 0, sizeof(summary));
    check_equal(turbo_room_service_get_room_summary(service, "room-all-draining",
                                                    &summary),
                0);
    check_equal(summary.assigned_sfu_node, "");
  }

  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  sfu_node_app_server_stop(sfu_a);
  sfu_node_app_server_destroy(sfu_a);
  sfu_node_app_server_stop(sfu_b);
  sfu_node_app_server_destroy(sfu_b);
}

#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
typedef struct {
  ivr_mutex_t lock;
  atomic_int connected;
  int has_inventory_query;
  ivr_worker_inventory_request_t inventory_query;
  int has_close_command;
  ivr_media_command_t close_command;
  DataBind *codec;
} room_service_reconcile_test_ctx_t;

static void reconcile_test_on_connection(void *ctx, int connected) {
  room_service_reconcile_test_ctx_t *state =
      (room_service_reconcile_test_ctx_t *)ctx;
  if (state) {
    atomic_store(&state->connected, connected ? 1 : 0);
  }
}

static void reconcile_test_on_reply(void *ctx, const uint8_t *frame, size_t len) {
  room_service_reconcile_test_ctx_t *state =
      (room_service_reconcile_test_ctx_t *)ctx;
  ivr_worker_inventory_request_t inv_req;
  ivr_media_command_t media_cmd;

  if (!state || !state->codec || !frame || len == 0u) {
    return;
  }
  ivr_mutex_lock(&state->lock);
  memset(&inv_req, 0, sizeof(inv_req));
  if (ivr_control_gateway_decode_inventory_query(
          state->codec, frame, len, &inv_req) == IVR_OK) {
    state->inventory_query = inv_req;
    state->has_inventory_query = 1;
    ivr_mutex_unlock(&state->lock);
    return;
  }
  memset(&media_cmd, 0, sizeof(media_cmd));
  if (ivr_control_gateway_decode_media_command(
          state->codec, frame, len, &media_cmd) == IVR_OK &&
      media_cmd.kind == IVR_MEDIA_COMMAND_SESSION_CLOSE) {
    state->close_command = media_cmd;
    state->has_close_command = 1;
  }
  ivr_mutex_unlock(&state->lock);
}

static void test_room_service_ivr_worker_reconnect_reconcile_returns_to_ready(void) {
  room_service_app_config_t room_config;
  room_service_app_server_t *room_server = NULL;
  ivr_control_gateway_config_t gcfg;
  ivr_command_gateway_ops_t gops;
  ivr_control_gateway_t *gateway = NULL;
  room_service_reconcile_test_ctx_t state;
  DataBindError err;
  ivr_worker_status_view_t worker_status;
  ivr_control_worker_snapshot_t snapshot;
  ivr_worker_inventory_request_t inv_req;
  ivr_worker_inventory_envelope_t inv_page;
  ivr_media_command_t close_cmd;
  ivr_media_command_result_t close_res;
  int ready = 0;
  int reconciling = 0;
  int got_inv = 0;
  int got_close = 0;
  int recovered = 0;
  int i;

  memset(&state, 0, sizeof(state));
  memset(&err, 0, sizeof(err));
  ivr_mutex_init(&state.lock);
  atomic_init(&state.connected, 0);
  check_equal(TurboMediaIvrV2_codec_create(&state.codec, &err), DATA_BIND_OK);
  check_not_null(state.codec);

  room_service_app_config_init(&room_config);
  room_config.bind_host = "127.0.0.1";
  room_config.bind_port = 19490;
  room_config.node_id = "room-service-ivr-reconcile";
  room_config.control_ws_bind_host = "127.0.0.1";
  room_config.control_ws_bind_port = 19491;
  room_config.control_ws_allow_insecure_loopback = 1;

  room_server = room_service_app_server_create(&room_config);
  check_not_null(room_server);
  check_equal(room_service_app_server_start(room_server), 0);
  check_equal(wait_for_http_status_ok("http://127.0.0.1:19490", "/health", 30, 100), 0);

  memset(&gcfg, 0, sizeof(gcfg));
  memset(&gops, 0, sizeof(gops));
  gcfg.worker_id = "ivr-reconcile-worker";
  gcfg.host = "127.0.0.1";
  gcfg.port = 19491;
  gcfg.timeout_ms = 5000;
  gcfg.on_reply = reconcile_test_on_reply;
  gcfg.reply_ctx = &state;
  gcfg.on_connection = reconcile_test_on_connection;
  gcfg.connection_ctx = &state;
  check_equal(ivr_control_gateway_create(&gcfg, &gops, &gateway), IVR_OK);
  check_equal(ivr_control_gateway_start(gateway), IVR_OK);

  for (i = 0; i < 200 && !atomic_load(&state.connected); ++i) {
    ivr_thread_sleep_ms(20);
  }
  check_true(atomic_load(&state.connected) != 0);

  /* Epoch 1: clean initial sync brings worker to READY. */
  memset(&worker_status, 0, sizeof(worker_status));
  worker_status.instance_id = "reconcile-inst";
  worker_status.connection_generation = 1u;
  worker_status.max_sessions = 8u;
  worker_status.active_sessions = 0u;
  worker_status.lease_duration_ms = 15000u;
  worker_status.health_generation = 1u;
  worker_status.health_ready = 1;
  worker_status.capabilities = "control_ws,ivr,dispatch-v2,health.ready";
  check_equal(ivr_control_gateway_send_worker_sync_v2(
                  gateway, "reconcile-sync-1", &worker_status), IVR_OK);

  for (i = 0; i < 200; ++i) {
    memset(&snapshot, 0, sizeof(snapshot));
    if (room_service_app_server_get_ivr_worker_snapshot(
            room_server, "ivr-reconcile-worker", &snapshot) == 0 &&
        snapshot.state == IVR_CONTROL_WORKER_READY) {
      ready = 1;
      break;
    }
    ivr_thread_sleep_ms(20);
  }
  check_true(ready);

  /* Epoch 2: worker reconnects reporting 1 orphan active dialog -> enters RECONCILING. */
  worker_status.connection_generation = 2u;
  worker_status.active_sessions = 1u;
  worker_status.health_generation = 2u;
  check_equal(ivr_control_gateway_send_worker_sync_v2(
                  gateway, "reconcile-sync-2", &worker_status), IVR_OK);

  /* Wait for RoomService's reconcile loop to send the inventory query. */
  memset(&inv_req, 0, sizeof(inv_req));
  for (i = 0; i < 250; ++i) {
    memset(&snapshot, 0, sizeof(snapshot));
    if (room_service_app_server_get_ivr_worker_snapshot(
            room_server, "ivr-reconcile-worker", &snapshot) == 0 &&
        snapshot.state == IVR_CONTROL_WORKER_RECONCILING &&
        snapshot.requires_reconcile) {
      reconciling = 1;
    }
    ivr_mutex_lock(&state.lock);
    if (state.has_inventory_query) {
      inv_req = state.inventory_query;
      state.has_inventory_query = 0;
      got_inv = 1;
      ivr_mutex_unlock(&state.lock);
      break;
    }
    ivr_mutex_unlock(&state.lock);
    ivr_thread_sleep_ms(20);
  }
  check_true(reconciling);
  check_true(got_inv);

  /* Reply with 1 active rebindable orphan record not owned by RoomService. */
  memset(&inv_page, 0, sizeof(inv_page));
  snprintf(inv_page.message_id, sizeof(inv_page.message_id), "%s", inv_req.message_id);
  snprintf(inv_page.worker_id, sizeof(inv_page.worker_id), "%s", inv_req.worker_id);
  inv_page.status_code = IVR_OK;
  inv_page.page.inventory_version = IVR_WORKER_INVENTORY_VERSION;
  inv_page.page.revision = 1u;
  inv_page.page.total_active = 1u;
  inv_page.page.count = 1u;
  inv_page.page.has_more = 0;
  snprintf(inv_page.page.records[0].worker_id,
           sizeof(inv_page.page.records[0].worker_id), "ivr-reconcile-worker");
  snprintf(inv_page.page.records[0].worker_instance_id,
           sizeof(inv_page.page.records[0].worker_instance_id), "reconcile-inst");
  inv_page.page.records[0].worker_epoch = 2u;
  snprintf(inv_page.page.records[0].tenant_id,
           sizeof(inv_page.page.records[0].tenant_id), "tenant-a");
  snprintf(inv_page.page.records[0].provider_session_id,
           sizeof(inv_page.page.records[0].provider_session_id), "orphan-sess-1");
  snprintf(inv_page.page.records[0].dialog_id,
           sizeof(inv_page.page.records[0].dialog_id), "orphan-dlg-1");
  snprintf(inv_page.page.records[0].room_id,
           sizeof(inv_page.page.records[0].room_id), "room-orphan");
  snprintf(inv_page.page.records[0].call_id,
           sizeof(inv_page.page.records[0].call_id), "call-orphan");
  inv_page.page.records[0].call_generation = 1u;
  inv_page.page.records[0].operation_generation = 1u;
  inv_page.page.records[0].state = IVR_WORKER_RESOURCE_ACTIVE;
  inv_page.page.records[0].rebindable = 1;
  check_equal(ivr_control_gateway_send_inventory_page(gateway, &inv_page), IVR_OK);

  /* RoomService must close the orphan dialog via SESSION_CLOSE. */
  memset(&close_cmd, 0, sizeof(close_cmd));
  for (i = 0; i < 250; ++i) {
    ivr_mutex_lock(&state.lock);
    if (state.has_close_command) {
      close_cmd = state.close_command;
      state.has_close_command = 0;
      got_close = 1;
      ivr_mutex_unlock(&state.lock);
      break;
    }
    ivr_mutex_unlock(&state.lock);
    ivr_thread_sleep_ms(20);
  }
  check_true(got_close);
  check_equal(close_cmd.dialog_id, "orphan-dlg-1");
  check_equal(close_cmd.provider_session_id, "orphan-sess-1");

  /* Acknowledge orphan SESSION_CLOSE so active_sessions drops to 0. */
  ivr_media_result_init(&close_res, &close_cmd);
  close_res.status_code = IVR_OK;
  check_equal(ivr_control_gateway_send_media_result(
                  gateway, IVR_MEDIA_RESULT_OUTCOME, &close_res), IVR_OK);

  /* Worker must automatically transition back to READY with 0 active sessions. */
  for (i = 0; i < 250; ++i) {
    memset(&snapshot, 0, sizeof(snapshot));
    if (room_service_app_server_get_ivr_worker_snapshot(
            room_server, "ivr-reconcile-worker", &snapshot) == 0 &&
        snapshot.state == IVR_CONTROL_WORKER_READY &&
        !snapshot.requires_reconcile &&
        snapshot.active_sessions == 0u) {
      recovered = 1;
      break;
    }
    ivr_thread_sleep_ms(20);
  }
  check_true(recovered);

  ivr_control_gateway_destroy(gateway);
  room_service_app_server_stop(room_server);
  room_service_app_server_destroy(room_server);
  data_bind_free(state.codec);
  ivr_mutex_destroy(&state.lock);
}
#endif

#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
static void test_customer_journal(void) {
  static const char directory[] =
      "{\"tenant\":\"team\",\"room\":\"desk\",\"customers\":["
      "{\"id\":\"A\",\"name\":\"Jamie\",\"tier\":\"Gold\",\"rtc_id\":\"web-A\","
      "\"phone\":\"+15550123\",\"tickets\":[{\"id\":\"t-1\",\"title\":\"Exchange\",\"status\":\"Open\"}]},"
      "{\"id\":\"B\",\"name\":\"Lee\",\"tier\":\"Standard\",\"rtc_id\":\"web-B\","
      "\"phone\":\"0123\",\"tickets\":[]}]}";
  char *catalog = tt_make_temp_file("customers", ".json");
  char *cdr = tt_make_temp_file("journal", ".jsonl");
  check_not_null(catalog);
  check_not_null(cdr);
  check_equal(tt_write_file(catalog, directory, sizeof(directory) - 1), 0);
  room_service_app_config_t config = {
    .ccxml_customer_file = catalog, .ccxml_cdr_file = cdr,
    .ccxml_prompt_worker_tenant = "team", .ccxml_room_id = "desk"
  };
  room_customer_store *store = room_customers_open(&config);
  check_not_null(store);
  room_interaction call = {0};
  room_customer_totals totals;
  char first[TURBO_MEDIA_CALL_GRANT_ID_SIZE], last[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
  for (int i = 0; i < 7; ++i) {
    check_equal(room_customer_begin(store, &call, NULL, i == 6 ? "web-B" : "web-A"), 0);
    if (i == 0) memcpy(first, call.id, sizeof(first));
    if (i == 5) memcpy(last, call.id, sizeof(last));
    call.queued_ms = call.started_ms + 100;
    call.answered_ms = call.queued_ms + 50;
    call.stopped_ms = call.answered_ms + 300;
    memcpy(call.agent, "seat-1", sizeof("seat-1"));
    if (i == 0 || i == 5) {
      json_value_t *input = json_create_object();
      check_not_null(input);
      char title[ROOM_TICKET_TITLE_BYTES + 2];
      memset(title, '"', sizeof(title) - 1);
      title[sizeof(title) - 1] = '\0';
      check_true(json_object_set_number(input, "revision", 0));
      check_true(json_object_set_string(input, "status", "open"));
      check_true(json_object_set_string(input, "title", title));
      check_equal(room_ticket_update(&call.ticket, input), -1);
      title[ROOM_TICKET_TITLE_BYTES] = '\0';
      check_true(json_object_set_string(input, "title", title));
      check_equal(room_ticket_update(&call.ticket, input), 0);
      check_equal(room_ticket_update(&call.ticket, input), 1);
      check_true(json_object_set_number(input, "revision", 1));
      check_true(json_object_set_string(input, "status", "unknown"));
      check_equal(room_ticket_update(&call.ticket, input), -1);
      check_true(json_object_set_string(input, "status", "resolved"));
      check_true(json_object_set_string(input, "title", "bad\nline"));
      check_equal(room_ticket_update(&call.ticket, input), -1);
      check_equal(call.ticket.revision, 1u);
      if (i == 5) {
        check_true(json_object_set_string(input, "title", "Refund"));
        check_equal(room_ticket_update(&call.ticket, input), 0);
      }
      json_free(input);
    }
    if (!i) {
      atomic_store(&cdr_syncs, 0);
      atomic_store(&cdr_gate, CDR_HOLD);
    }
    check_equal(room_customer_finish(store, &call), 1);
    if (!i) {
      wait_for_cdr_sync();
      check_equal(room_customer_finish(store, &call), 1);
      room_interaction observer = {0};
      check_equal(room_customer_begin(store, &observer, NULL, "web-A"), 0);
      char *pending = room_customer_summary(store, &observer);
      const int snapshot = room_customers_totals(store, &totals);
      atomic_store(&cdr_gate, CDR_NORMAL);
      check_equal(snapshot, 0);
      check_equal(totals.tickets_open, (size_t)0);
      check_equal(totals.calls, (size_t)0);
      check_not_null(pending);
      check_null(strstr(pending, first));
      json_serialize_free(pending);
      const uint64_t start = monotonic_ms();
      int rc;
      while ((rc = room_customer_finish(store, &call)) > 0 && monotonic_ms() - start < 3000u)
        sleep_ms(5);
      check_equal(rc, 0);
      check_equal(room_customer_finish(store, &call), 0);
      check_equal(atomic_load(&cdr_syncs), 1);
      check_equal(room_customers_totals(store, &totals), 0);
      check_equal(totals.calls, (size_t)1);
      check_equal(totals.connected, (size_t)1);
      check_equal(totals.queue_ms, UINT64_C(50));
      check_equal(totals.talk_ms, UINT64_C(300));
      char *committed = room_customer_summary(store, &observer);
      check_not_null(committed);
      check_contains(committed, first);
      json_serialize_free(committed);
      room_customer_cancel(store, &observer);
    }
    call = (room_interaction){0};
  }
  check_equal(room_customers_close(&store), 0);
  store = room_customers_open(&config);
  check_not_null(store);
  check_equal(room_customers_totals(store, &totals), 0);
  check_equal(totals.calls, (size_t)7);
  check_equal(totals.sip, (size_t)0);
  check_equal(totals.tickets_open, (size_t)1);
  check_equal(totals.tickets_resolved, (size_t)1);
  check_equal(totals.answered, (size_t)7);
  check_equal(totals.talk_ms, UINT64_C(2100));
  check_equal(room_customer_begin(store, &call, "+15550123", NULL), 0);
  char *text = room_customer_summary(store, &call);
  check_not_null(text);
  check_contains(text, "number_hint");
  check_contains(text, "Exchange");
  check_null(strstr(text, first));
  check_null(strstr(text, "+15550123"));
  check_null(strstr(text, "web-A"));
  json_value_t *result = json_parse(text, strlen(text));
  check_not_null(result);
  const json_value_t *rows = json_object_get(result, "history");
  check_equal(json_array_size(rows), (size_t)5);
  const json_value_t *latest = json_array_get(rows, 0);
  check_equal(strcmp(json_get_string(latest, "interaction_id"), last), 0);
  const json_value_t *ticket = json_object_get(latest, "ticket");
  check_not_null(ticket);
  check_equal(json_get_string(ticket, "title"), "Refund");
  check_equal(json_get_int(ticket, "revision", 0), 2);
  check_equal(json_get_int(latest, "queue_ms", 0), 50);
  check_equal(json_get_int(latest, "talk_ms", 0), 300);
  check_equal(json_get_int(latest, "duration_ms", 0), 450);
  json_free(result);
  json_serialize_free(text);
  room_customer_cancel(store, &call);
  /* Empty and partial numbers cannot fall through to the slot's RTC alias. */
  const char *unknown[] = {"", "123"};
  for (size_t i = 0; i < 2; ++i) {
    check_equal(room_customer_begin(store, &call, unknown[i], "web-A"), 0);
    text = room_customer_summary(store, &call);
    check_not_null(text);
    check_contains(text, "\"match\":\"anonymous\"");
    check_contains(text, "\"history\":[]");
    check_null(strstr(text, "Jamie"));
    json_serialize_free(text);
    room_customer_cancel(store, &call);
  }
  /* Seven committed calls plus every live reservation fill the journal.
     An aborted admission gives exactly one reservation back. */
  const size_t capacity = ROOM_CUSTOMER_CDR_LIMIT - 7;
  room_interaction *held = calloc(capacity, sizeof(*held));
  check_not_null(held);
  for (size_t i = 0; i < capacity; ++i)
    check_equal(room_customer_begin(store, &held[i], "", NULL), 0);
  check_not_equal(room_customer_begin(store, &call, "", NULL), 0);
  room_customer_cancel(store, &held[0]);
  check_equal(room_customer_begin(store, &held[0], "", NULL), 0);
  atomic_store(&cdr_syncs, 0);
  atomic_store(&cdr_gate, CDR_HOLD);
  held[0].stopped_ms = held[0].started_ms;
  check_equal(room_customer_finish(store, &held[0]), 1);
  wait_for_cdr_sync();
  const int over_capacity = room_customer_begin(store, &call, "", NULL);
  atomic_store(&cdr_gate, CDR_NORMAL);
  check_not_equal(over_capacity, 0);
  for (size_t i = 1; i < capacity; ++i) room_customer_cancel(store, &held[i]);
  free(held);
  check_equal(room_customers_close(&store), 0);

  config.ccxml_prompt_worker_tenant = "else";
  check_null(room_customers_open(&config));
  char ambiguous[sizeof(directory)];
  memcpy(ambiguous, directory, sizeof(directory));
  memcpy(strstr(ambiguous, "team"), "else", 4);
  check_equal(tt_write_file(catalog, ambiguous, sizeof(ambiguous) - 1), 0);
  check_null(room_customers_open(&config)); /* Journal belongs to team. */
  config.ccxml_prompt_worker_tenant = "team";
  memcpy(ambiguous, directory, sizeof(directory));
  memcpy(strstr(ambiguous, "web-B"), "web-A", 5);
  check_equal(tt_write_file(catalog, ambiguous, sizeof(ambiguous) - 1), 0);
  check_null(room_customers_open(&config));
  check_equal(tt_write_file(catalog, directory, sizeof(directory) - 1), 0);
  /* A transfer keeps one interaction. A duplicated journal row must not
     silently double totals, and an answered timeout still counts as connected. */
  static const char answered_timeout[] =
      "{\"tenant\":\"team\",\"room\":\"desk\",\"interaction_id\":\"11111111111111111111111111111111\","
      "\"customer_id\":\"\",\"agent_id\":\"seat-2\",\"channel\":\"sip\",\"match\":\"anonymous\","
      "\"outcome\":\"timeout\",\"started_at\":1,\"duration_ms\":600,\"queue_ms\":100,\"talk_ms\":450}\n";
  check_equal(tt_write_file(cdr, answered_timeout, sizeof(answered_timeout) - 1), 0);
  store = room_customers_open(&config);
  check_not_null(store);
  check_equal(room_customers_totals(store, &totals), 0);
  check_equal(totals.sip, (size_t)1);
  check_equal(totals.connected, (size_t)1);
  check_equal(totals.answered, (size_t)0);
  check_equal(totals.timeout, (size_t)1);
  check_equal(room_customers_close(&store), 0);
  char duplicate[2 * (sizeof(answered_timeout) - 1)];
  memcpy(duplicate, answered_timeout, sizeof(answered_timeout) - 1);
  memcpy(duplicate + sizeof(answered_timeout) - 1, answered_timeout, sizeof(answered_timeout) - 1);
  check_equal(tt_write_file(cdr, duplicate, sizeof(duplicate)), 0);
  store = room_customers_open(&config);
  check_not_null(store);
  check_equal(room_customers_totals(store, &totals), -1);
  check_equal(room_customers_close(&store), 0);
  static const char large_call[] =
      "{\"tenant\":\"team\",\"room\":\"desk\",\"interaction_id\":\"22222222222222222222222222222222\","
      "\"customer_id\":\"\",\"agent_id\":\"seat-2\",\"channel\":\"rtc\",\"match\":\"anonymous\","
      "\"outcome\":\"answered\",\"started_at\":1,\"duration_ms\":9007199254740900,"
      "\"queue_ms\":0,\"talk_ms\":9007199254740900}\n";
  char oversized[sizeof(large_call) + sizeof(answered_timeout) - 2];
  memcpy(oversized, large_call, sizeof(large_call) - 1);
  memcpy(oversized + sizeof(large_call) - 1, answered_timeout, sizeof(answered_timeout) - 1);
  check_equal(tt_write_file(cdr, oversized, sizeof(oversized)), 0);
  store = room_customers_open(&config);
  check_not_null(store);
  check_equal(room_customers_totals(store, &totals), -1);
  check_equal(room_customers_close(&store), 0);
  check_equal(tt_write_file(cdr, "{", 1), 0);
  check_null(room_customers_open(&config));
  check_equal(tt_remove_file(catalog), 0);
  check_equal(tt_remove_file(cdr), 0);
  free(catalog);
  free(cdr);
}
#endif

spec("test_room_service_app") {
#ifdef TURBO_MEDIA_HAS_CCXML_ADMISSION
  it("expires only the ringing offer while a queued caller still has time and a heartbeat") {
    room_handoff_t h = {.state = HANDOFF_DRAINING};
    const uint64_t now = HANDOFF_QUEUE_MS + 1000u;
    check_equal(room_handoff_expiry(&h, now), HANDOFF_CURRENT);
    h.state = HANDOFF_OFFERED;
    h.queued_at = now - HANDOFF_QUEUE_MS + 1u;
    h.offered_at = now - HANDOFF_OFFER_MS;
    h.last_seen[0] = now - 1u;
    check_equal(room_handoff_expiry(&h, now - 1u), HANDOFF_CURRENT);
    check_equal(room_handoff_expiry(&h, now), HANDOFF_OFFER_EXPIRED);
    check_equal(room_handoff_expiry(&h, now + 1u), HANDOFF_CALL_EXPIRED);
    h.last_seen[0] = now - HANDOFF_HEARTBEAT_MS;
    check_equal(room_handoff_expiry(&h, now), HANDOFF_CALL_EXPIRED);
    h.state = HANDOFF_QUEUED;
    check_equal(room_handoff_expiry(&h, now - 1u), HANDOFF_CURRENT);
    check_equal(room_handoff_expiry(&h, now), HANDOFF_CALL_EXPIRED);
  }
  it("checks both peers before allowing late status, media confirmation or customer access") {
    const uint64_t now = HANDOFF_QUEUE_MS + HANDOFF_CONNECT_MS + 1000u;
    room_handoff_t h = {.state = HANDOFF_CONNECTING, .queued_at = 1001u,
                        .accepted_at = now - HANDOFF_CONNECT_MS, .last_seen = {now - 1u, now - 1u}};
    check_equal(room_handoff_expiry(&h, now - 1u), HANDOFF_CURRENT);
    check_equal(room_handoff_expiry(&h, now), HANDOFF_CALL_EXPIRED);
    ++h.accepted_at;
    h.last_seen[0] = now - HANDOFF_HEARTBEAT_MS;
    check_equal(room_handoff_expiry(&h, now), HANDOFF_CALL_EXPIRED);
    h.state = HANDOFF_ACTIVE;
    for (int peer = 0; peer < 2; ++peer) {
      h.last_seen[peer] = now - HANDOFF_HEARTBEAT_MS;
      h.last_seen[!peer] = now - 1u;
      check_equal(room_handoff_expiry(&h, now - 1u), HANDOFF_CURRENT);
      check_equal(room_handoff_expiry(&h, now), HANDOFF_CALL_EXPIRED);
    }
  }
  it("reloads tenant-bound call history and isolates anonymous SIP calls from slot identities") {
    test_customer_journal();
  }
  group("VoiceXML menu") {
    after_each() {
      if (voice_menu_server) room_service_app_server_destroy(voice_menu_server);
      voice_menu_server = NULL;
      room_service_app_config_cleanup(&voice_menu_config);
    }
    it("routes authenticated DTMF through two menus and dispatches the typed exit to CCXML") {
      test_room_service_voice_menu();
    }
  }
  group("CCXML call media") {
    after_each() {
      atomic_store(&cdr_gate, CDR_NORMAL);
      if (ccxml_media_room_server) room_service_app_server_destroy(ccxml_media_room_server);
      atomic_store(&menu_worker, false);
      if (ccxml_media_sfu_server) sfu_node_app_server_destroy(ccxml_media_sfu_server);
      if (ccxml_media_peer) turbo_peer_connection_destroy(ccxml_media_peer);
      ccxml_media_room_server = NULL;
      ccxml_media_sfu_server = NULL;
      ccxml_media_peer = NULL;
      for (size_t i = 0; i < sizeof(shutdown_files) / sizeof(shutdown_files[0]); ++i) {
        if (!shutdown_files[i]) continue;
        check_equal(tt_remove_file(shutdown_files[i]), 0);
        free(shutdown_files[i]);
        shutdown_files[i] = NULL;
      }
    }
    it("binds real SFU media to the admitted call and revokes it before reuse") {
      test_room_service_ccxml_media_grant();
    }
    it("advances a VoiceXML menu during another customer's journal sync") {
      test_menu_during_journal_sync();
    }
    it("keeps other calls responsive and drains the journal once in submission order") {
      test_pending_journal(false);
    }
    it("reports failed journal sync to both callers and refuses further admission") {
      test_pending_journal(true);
    }
    it("rejects previous RTC commands after RoomService restart without records") {
      test_recreated_call_identity(false);
    }
    it("rejects previous SIP commands after RoomService restart with records") {
      test_recreated_call_identity(true);
    }
    it("loads complete skill routes atomically and rejects ambiguous or legacy mappings") {
      room_service_app_config_t settings;
      start_prompt_room(false, false, &settings);
      json_value_t *recording = NULL;
      check_equal(http_post_json_status_with_token(
          ccxml_room_url, "/api/v1/commands",
          "{\"type\":\"start_recording\",\"room_id\":\"ivr-media\","
          "\"recording_id\":\"audit\",\"mode\":\"compliance\"}", settings.control_token, &recording), 403);
      check_equal(json_string_value(recording, "code"), "CALL_RECORDING_FORBIDDEN");
      json_free(recording);
      check_equal(turbo_room_service_start_recording(
          room_service_app_server_get_service(ccxml_media_room_server),
          settings.ccxml_room_id, "audit", "compliance"), -1);
      const char *queues[] = {"support", "orders", "ordinary"};
      for (int i = 0; i < 3; ++i) {
        char body[128];
        const int n = fmt(body, sizeof(body),
            "{{\"type\":\"get_call_center_queue_depth\",\"queue_id\":\"{}\"}}", queues[i]);
        check_true(n > 0 && (size_t)n < sizeof(body));
        json_value_t *reply = NULL;
        check_equal(http_post_json_status_with_token(
            ccxml_room_url, "/api/v1/commands", body, settings.control_token, &reply), i < 2 ? 403 : 200);
        if (i < 2) check_equal(json_string_value(reply, "code"), "CCXML_ADMISSION_REQUIRED");
        else check_equal((int)json_int_value(reply, "caller_depth", -1), 0);
        json_free(reply);
      }
      char *path = tt_make_temp_file("desk-routes", ".toml");
      check_not_null(path);
      static const char first[] =
          "[[ccxml.routes]]\nexit=7\nqueue='support'\nskill='help'\npriority=0\n"
          "[[ccxml.routes]]\nexit=8\nqueue='returns'\nskill='help'\npriority=10\n";
      check_equal(tt_write_file(path, first, sizeof(first) - 1), 0);
      check_equal(room_service_app_config_load(&settings, path), 0);
      check_equal(settings.ccxml_route_count, 2);
      check_equal(settings.ccxml_routes[1].priority, 10);
      static const char *const invalid[] = {
          "[ccxml]\nagent_queue='support'\nagent_exit=7",
          "[ccxml]\nroutes='support'",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='help'",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\npriority=1",
          "[[ccxml.routes]]\nexit=0\nqueue='a'\nskill='help'\npriority=1",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='h~p'\npriority=1",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='help'\npriority=-1",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='help'\npriority=1\nextra=1",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='help'\npriority=1\n"
          "[[ccxml.routes]]\nexit=7\nqueue='b'\nskill='sales'\npriority=2",
          "[[ccxml.routes]]\nexit=7\nqueue='a'\nskill='help'\npriority=1\n"
          "[[ccxml.routes]]\nexit=8\nqueue='a'\nskill='sales'\npriority=2"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        check_equal(tt_write_file(path, invalid[i], strlen(invalid[i])), 0);
        check_equal(room_service_app_config_load(&settings, path), -1);
        check_equal(settings.ccxml_route_count, 2);
        check_equal(settings.ccxml_routes[1].queue, "returns");
      }
      check_equal(tt_write_file(path, "[ccxml]\n", 8), 0);
      check_equal(room_service_app_config_load(&settings, path), 0);
      check_equal(settings.ccxml_routes[1].skill, "help");
      check_equal(settings.ccxml_routes[1].exit_code, 8);
      static const char empty[] = "[ccxml]\nroutes=[]\n";
      check_equal(tt_write_file(path, empty, sizeof(empty) - 1), 0);
      check_equal(room_service_app_config_load(&settings, path), 0);
      check_equal(settings.ccxml_route_count, 0);
      check_null(settings.ccxml_routes[1].queue);
      settings.ccxml_route_count = ROOM_SERVICE_MAX_CCXML_ROUTES + 1;
      check_equal(room_service_app_config_validate(&settings), -1);
      room_service_app_config_cleanup(&settings);
      check_equal(tt_remove_file(path), 0);
      free(path);
    }
    it("requires a configured agent queue and a local WAV filename for queue audio") {
      room_service_app_config_t settings;
      start_prompt_room(false, false, &settings);
      check_null(settings.ccxml_queue_prompt);
      const char *invalid[] = {"", ".wav", "../hold.wav", "text:hello", "a/b.wav", "hold.mp3",
                               "0123456789012345678901234567890123456789012345678901234567890123.wav"};
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        settings.ccxml_queue_prompt = invalid[i];
        check_equal(room_service_app_config_validate(&settings), -1);
      }
      settings.ccxml_queue_prompt = "hold_1-en.wav";
      check_equal(room_service_app_config_validate(&settings), 0);
      settings.ccxml_route_count = 0;
      check_equal(room_service_app_config_validate(&settings), -1);
    }
    it("expires idle shifts at the heartbeat boundary and respects administrative offline state") {
      room_agent_shift_t shift = {.last_seen = 1000, .id = "owned"};
      check_false(room_shift_expired(&shift, 1000u + HANDOFF_HEARTBEAT_MS - 1u));
      check_true(room_shift_expired(&shift, 1000u + HANDOFF_HEARTBEAT_MS));
      room_service_app_config_t settings;
      start_prompt_room(false, false, &settings);
      turbo_room_service_t *service = room_service_app_server_get_service(ccxml_media_room_server);
      turbo_call_center_agent_state_t state;
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_SIGN_IN, &state), 0);
      check_equal(state, TURBO_CALL_CENTER_AGENT_AVAILABLE);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_PAUSE, &state), 0);
      check_equal(state, TURBO_CALL_CENTER_AGENT_OFFLINE);
      check_equal(turbo_room_service_set_call_center_agent_state(
          service, "seat", TURBO_CALL_CENTER_AGENT_AVAILABLE), TURBO_CALL_CENTER_AGENT_MANAGED);
      json_value_t *reply = NULL;
      check_equal(http_post_json_status_with_token(
          ccxml_room_url, "/api/v1/commands",
          "{\"type\":\"set_call_center_agent_state\",\"endpoint_id\":\"seat\",\"state\":\"available\"}",
          settings.control_token, &reply), 409);
      check_equal(json_string_value(reply, "code"), "AGENT_STATE_MANAGED");
      json_free(reply);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_FINISH, NULL), 1);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_RESUME, &state), 0);
      check_equal(state, TURBO_CALL_CENTER_AGENT_AVAILABLE);
      check_equal(turbo_room_service_set_call_center_agent_state(
          service, "seat", TURBO_CALL_CENTER_AGENT_OFFLINE), 0);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_RESUME, NULL), 1);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_SIGN_OUT, NULL), 0);
      check_equal(room_service_shift_transition(service, "seat", ROOM_SHIFT_SIGN_IN, NULL), 1);
      for (int i = 1; i < ROOM_SHIFT_IDENTITY_LIMIT; ++i) {
        char agent[32];
        const int n = fmt(agent, sizeof(agent), "seat-{}", i);
        check_true(n > 0 && (size_t)n < sizeof(agent));
        check_equal(room_service_shift_transition(service, agent, ROOM_SHIFT_SIGN_IN, NULL), 0);
        check_equal(room_service_shift_transition(service, agent, ROOM_SHIFT_SIGN_OUT, NULL), 0);
      }
      check_equal(room_service_shift_transition(service, "overflow", ROOM_SHIFT_SIGN_IN, NULL), -1);
      check_equal(room_service_shift_transition(service, "seat-1", ROOM_SHIFT_SIGN_IN, NULL), 0);
    }
    it("orders eligible queues globally and keeps the same seat exclusive across queues") {
      room_service_app_config_t settings;
      room_service_app_config_init(&settings);
      settings.bind_host = "127.0.0.1";
      ccxml_media_room_server = room_service_app_server_create(&settings);
      room_service_app_server_t *server = ccxml_media_room_server;
      check_not_null(server);
      turbo_room_service_t *service = room_service_app_server_get_service(server);
      const char *queues[] = {"sales", "support"};
      room_handoff_t first = {0}, next = {0}, urgent = {0}, other = {0};
      turbo_call_center_queue_entry_summary_t head;
      const uint64_t now = monotonic_ms();
      check_equal(room_handoff_enqueue(&first, server, "support", 5, "alice", now), 0);
      check_equal(room_handoff_enqueue(&next, server, "sales", 5, "bob", now), 0);
      check_equal(room_handoff_enqueue(&urgent, server, "sales", 10, "carol", now), 0);
      check_equal(room_handoff_enqueue(&other, server, "returns", 20, "dan", now), 0);
      check_equal(room_service_peek_queues(service, queues, 2, TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
      check_equal(head.entry_id, urgent.customer_entry);
      check_equal(room_handoff_offer(&urgent, server, "seat-a", now), 0);
      check_equal(room_handoff_offer(&first, server, "seat-a", now), -1);
      check_equal(room_service_peek_queues(service, queues, 2, TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
      check_equal(head.entry_id, first.customer_entry);
      const int64_t sequence = head.sequence;
      check_equal(room_handoff_offer(&first, server, "seat-b", now), 0);
      check_equal(room_handoff_decline(&first, server), 0);
      check_equal(room_service_peek_queues(service, queues, 2, TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
      check_equal(head.entry_id, first.customer_entry);
      check_equal(head.sequence, sequence);
      check_equal(room_service_peek_queues(service, queues, 1, TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
      check_equal(head.entry_id, next.customer_entry);
      check_equal(room_handoff_release(&urgent, server), 0);
      check_equal(room_handoff_release(&first, server), 0);
      check_equal(room_handoff_release(&next, server), 0);
      check_equal(room_service_peek_queues(service, queues, 2, TURBO_CALL_CENTER_QUEUE_CALLER, &head), -1);
      check_equal(turbo_room_service_peek_call_center_queue_entry(
          service, "returns", TURBO_CALL_CENTER_QUEUE_CALLER, &head), 0);
      check_equal(head.entry_id, other.customer_entry);
      check_equal(room_handoff_release(&other, server), 0);
      for (size_t i = 0; i < 2; ++i) {
        int depth = -1;
        check_equal(turbo_room_service_get_call_center_queue_depth(
            service, queues[i], TURBO_CALL_CENTER_QUEUE_CALLEE, &depth), 0);
        check_equal(depth, 0);
      }
    }
    it("pins a consultant without requeueing the caller and commits both seat states together") {
      room_service_app_config_t settings;
      room_service_app_config_init(&settings);
      settings.bind_host = "127.0.0.1";
      ccxml_media_room_server = room_service_app_server_create(&settings);
      room_service_app_server_t *server = ccxml_media_room_server;
      check_not_null(server);
      turbo_room_service_t *service = room_service_app_server_get_service(server);
      check_equal(room_service_shift_transition(service, "b", ROOM_SHIFT_SIGN_IN, NULL), 0);
      room_handoff_t call = {0};
      check_equal(room_handoff_enqueue(&call, server, "desk", 1, "customer", 1000), 0);
      check_equal(room_handoff_offer(&call, server, "a", 1001), 0);
      check_equal(room_service_consult_transition(service, "a", "b", ROOM_CONSULT_RESERVE), 1);
      check_equal(room_handoff_confirm(&call, server, true), 0);
      check_equal(room_handoff_confirm(&call, server, false), 0);
      check_equal(room_service_consult_transition(service, "a", "a", ROOM_CONSULT_RESERVE), 1);
      check_equal(room_service_consult_transition(service, "a", "b", ROOM_CONSULT_RESERVE), 0);
      check_equal(room_service_consult_transition(service, "a", "b", ROOM_CONSULT_RESERVE), 1);
      check_equal(room_service_shift_transition(service, "b", ROOM_SHIFT_PAUSE, NULL), 1);
      check_equal(turbo_room_service_set_call_center_agent_state(
          service, "b", TURBO_CALL_CENTER_AGENT_AVAILABLE), TURBO_CALL_CENTER_AGENT_MANAGED);
      const room_consult_t pending = {.agent = "b", .state = CONSULT_OFFERED, .since = 1000,
                                      .offer = "new", .last_seen = 2000};
      call.consult = pending;
      check_false(room_consult_expired(&call.consult, 1000 + HANDOFF_OFFER_MS - 1));
      check_true(room_consult_expired(&call.consult, 1000 + HANDOFF_OFFER_MS));
      call.consult.state = CONSULT_CONNECTING;
      check_true(room_consult_expired(&call.consult, 1000 + HANDOFF_CONNECT_MS));
      call.consult.state = CONSULT_PRIVATE;
      call.rejoining = true;
      call.accepted_at = 2000;
      call.last_seen[0] = call.last_seen[1] = 2000 + HANDOFF_CONNECT_MS - 1;
      check_equal(room_handoff_expiry(&call, 2000 + HANDOFF_CONNECT_MS - 1), HANDOFF_CURRENT);
      check_equal(room_handoff_expiry(&call, 2000 + HANDOFF_CONNECT_MS), HANDOFF_CALL_EXPIRED);
      call.rejoining = false;
      check_false(room_consult_expired(&call.consult, 2000 + HANDOFF_HEARTBEAT_MS - 1));
      check_true(room_consult_expired(&call.consult, 2000 + HANDOFF_HEARTBEAT_MS));
      check_equal(room_consult_finish(&call, server, false), 0);
      check_equal(call.agent, "a");
      check_equal(room_service_consult_transition(service, "a", "b", ROOM_CONSULT_COMMIT), 1);
      check_equal(room_service_consult_transition(service, "a", "b", ROOM_CONSULT_RESERVE), 0);
      call.consult = pending;
      call.consult.state = CONSULT_PRIVATE;
      char original[sizeof(call.offer)];
      memcpy(original, call.offer, sizeof(original));
      check_equal(room_consult_finish(&call, server, true), 0);
      check_equal(call.agent, "b");
      check_equal(call.offer, "new");
      check_equal(call.customer_offer, original);
      check_equal(room_service_shift_transition(service, "a", ROOM_SHIFT_FINISH, NULL), 0);
      check_equal(room_service_shift_transition(service, "b", ROOM_SHIFT_PAUSE, NULL), 1);
      check_equal(room_handoff_release(&call, server), 0);
      check_equal(room_service_shift_transition(service, "b", ROOM_SHIFT_FINISH, NULL), 0);
    }
    it("keeps a failed revoke reserved while another handoff connects") {
      test_handoff_claim_isolation();
    }
    it("reclaims a lost prompt admission without customer records and fences the old generation") {
      test_prompt_admission_timeout(false);
    }
    it("persists one timeout for a lost prompt admission with customer records") {
      test_prompt_admission_timeout(true);
    }
    it("retains the closing call across an SFU outage and persists exactly one shutdown record") {
      test_ccxml_shutdown(true);
    }
    it("reports an invalid CCXML disconnect during shutdown and persists the failure once") {
      test_ccxml_shutdown(false);
    }
  }
  it("admits an authenticated caller after CCXML accepts the call") {
    test_room_service_ccxml_join(CCXML_JOIN_POLICY("<accept/>"), 200, 0);
  }
  it("rejects the call before creating a room when CCXML rejects it") {
    test_room_service_ccxml_join(CCXML_JOIN_POLICY("<reject/>"), 403, 0);
  }
  it("keeps the room absent when the CCXML transition cannot commit") {
    test_room_service_ccxml_join(CCXML_JOIN_POLICY("<accept/><reject/>"), 503, 0);
  }
  it("rejects invalid CCXML at server creation") {
    test_room_service_ccxml_join("<invalid", 0, 0);
  }
  it("disconnects from the retained CCXML session and fences delayed call updates") {
    test_room_service_ccxml_join(
        CCXML_JOIN_POLICY(
            "<accept/></transition>"
            "<transition event='connection.connected'><disconnect/></transition>"
            "<transition event='connection.disconnected'><exit/>"),
        200, 1);
  }
#endif
  it("test_room_service_rejects_identifiers_that_do_not_fit_storage") { test_room_service_rejects_identifiers_that_do_not_fit_storage(); };
  it("test_room_service_http_lifecycle_repeated_start_stop") { test_room_service_http_lifecycle_repeated_start_stop(); };
  it("test_room_service_assign_replays_existing_state_and_closed_room_diag_stays_green") { test_room_service_assign_replays_existing_state_and_closed_room_diag_stays_green(); };
  it("test_room_sync_diagnostic_reports_null_when_room_has_no_sync_history") { test_room_sync_diagnostic_reports_null_when_room_has_no_sync_history(); };
  it("test_room_sync_diagnostic_http_endpoints_expose_latest_sync_state") { test_room_sync_diagnostic_http_endpoints_expose_latest_sync_state(); };
  it("test_room_sync_http_assign_and_resync_results_match_room_sync_diagnostic") { test_room_sync_http_assign_and_resync_results_match_room_sync_diagnostic(); };
  it("test_room_service_issues_scoped_sfu_command_tokens") { test_room_service_issues_scoped_sfu_command_tokens(); };
  it("test_room_service_config_reads_control_tokens_from_env") { test_room_service_config_reads_control_tokens_from_env(); };
  it("test_room_service_http_control_token_protects_modifying_commands") { test_room_service_http_control_token_protects_modifying_commands(); };
  it("test_room_service_facade_join_publish_and_subscribe") { test_room_service_facade_join_publish_and_subscribe(); };
  it("test_room_service_revocation_fanout_tracks_live_sfu_membership") { test_room_service_revocation_fanout_tracks_live_sfu_membership(); };
  it("test_room_service_routes_rooms_to_registered_sfu_nodes") { test_room_service_routes_rooms_to_registered_sfu_nodes(); };
  it("test_room_sync_http_warning_paths_surface_skipped_replay_state") { test_room_sync_http_warning_paths_surface_skipped_replay_state(); };
  it("test_room_sync_http_failed_replay_is_reflected_in_room_sync_diagnostic") { test_room_sync_http_failed_replay_is_reflected_in_room_sync_diagnostic(); };
  it("test_room_service_resync_room_repairs_sfu_drift") { test_room_service_resync_room_repairs_sfu_drift(); };
  it("test_room_service_conference_policy_materializes_and_syncs_screen_pin_and_active_speaker") { test_room_service_conference_policy_materializes_and_syncs_screen_pin_and_active_speaker(); };
  it("test_room_service_call_center_policy_materializes_and_syncs_supervisor_modes") { test_room_service_call_center_policy_materializes_and_syncs_supervisor_modes(); };
  it("test_room_service_http_call_center_policy_command_syncs_to_sfu_node") { test_room_service_http_call_center_policy_command_syncs_to_sfu_node(); };
  it("keeps two simultaneous customer and agent reservations paired") { test_call_center_claim_pairing(); };
  it("test_room_service_http_call_center_priority_queue_commands") { test_room_service_http_call_center_priority_queue_commands(); };
  it("test_room_service_recording_commands_sync_to_sfu_node") { test_room_service_recording_commands_sync_to_sfu_node(); };
  it("test_room_service_assign_sfu_rejects_closed_room_and_skips_draining_node") { test_room_service_assign_sfu_rejects_closed_room_and_skips_draining_node(); };
#ifdef TURBO_MEDIA_HAS_IVR_CONTROL
  it("test_room_service_ivr_worker_reconnect_reconcile_returns_to_ready") { test_room_service_ivr_worker_reconnect_reconcile_returns_to_ready(); };
#endif
}
