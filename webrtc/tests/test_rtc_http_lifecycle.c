#include "tinytest.h"
#include "turbo_rtc_client.h"
#include "turbo_rtc_subscriber.h"

#include <chttp_app/application.h>
#include <core/fmt.h>
#include <stdatomic.h>

#define RTC_TEST_ENDPOINT "/setup"
#define RTC_TEST_RESOURCE "/edge/session/1"

typedef struct rtc_http_fixture {
  int state;
  atomic_uint deletes;
} rtc_http_fixture;

cmeta_reflect_data(rtc_http_fixture, "turbomedia.test.RtcHttp", cmeta_field(int, state));
cmeta_component_empty(RtcHttpFixture);

static cmeta_status fixture_borrow(void *user, const cmeta_data_desc *data,
                                   const void *config,
                                   const salts_configurator_dependency *dependencies,
                                   size_t count, cmeta_object_ref *out) {
  (void)data;
  (void)config;
  (void)dependencies;
  (void)count;
  return cmeta_object_borrow(out, user, cmeta_reflected_data(rtc_http_fixture), NULL);
}

CHTTP_ACTION(rtc_test_create_resource);
int rtc_test_create_resource(void *user, const chttp_invocation *request) {
  (void)user;
  int rc = chttp_invocation_set_header(request, "Location", RTC_TEST_RESOURCE);
  if (rc == 0) rc = chttp_invocation_set_header(request, "ETag", "\"1\"");
  return rc == 0 ? chttp_invocation_respond(request, 201, "application/sdp", NULL, 0) : rc;
}

CHTTP_ACTION(rtc_test_delete_resource);
int rtc_test_delete_resource(void *user, const chttp_invocation *request) {
  rtc_http_fixture *fixture = user;
  const unsigned attempt = atomic_fetch_add(&fixture->deletes, 1u);
  return chttp_invocation_respond(request, attempt == 0 ? 503 : 204, NULL, NULL, 0);
}

static int consume_audio(void *context, const void *pcm, size_t bytes,
                         uint32_t rate, uint32_t channels, uint64_t timestamp) {
  (void)context;
  (void)pcm;
  (void)bytes;
  (void)rate;
  (void)channels;
  (void)timestamp;
  return TURBO_RTC_SUBSCRIBER_AUDIO_CONSUMED;
}

static int publish(chttp_application *http, void *user) {
  rtc_http_fixture *fixture = user;
  uint16_t port;
  int rc = chttp_application_port(http, &port);
  if (rc != 0) return rc;
  char base[64];
  fmt(base, sizeof(base), "http://127.0.0.1:{}/edge", port);

  turbo_rtc_client_config_t config;
  turbo_rtc_client_snapshot_t snapshot;
  turbo_rtc_client_t *client = NULL;
  turbo_rtc_client_config_init(&config);
  config.whip_base_url = base;
  config.whip_path = RTC_TEST_ENDPOINT;
  config.allow_plaintext_loopback = 1;
  config.allow_loopback = 1;
  rc = turbo_rtc_client_create(&config, &client);
  if (rc != 0) return rc;

  check_equal(turbo_rtc_client_prepare(client), TURBO_RTC_CLIENT_OK);
  check_equal(turbo_rtc_client_start(client), TURBO_RTC_CLIENT_EHTTP);
  turbo_rtc_client_snapshot_init(&snapshot);
  check_equal(turbo_rtc_client_snapshot(client, &snapshot), TURBO_RTC_CLIENT_OK);
  check_equal(snapshot.session_active, 1);
  check_equal(snapshot.last_http_status, 503);
  check_equal(turbo_rtc_client_stop(client), TURBO_RTC_CLIENT_OK);
  check_equal(turbo_rtc_client_snapshot(client, &snapshot), TURBO_RTC_CLIENT_OK);
  check_equal(snapshot.session_active, 0);
  check_equal(atomic_load(&fixture->deletes), 2u);
  return turbo_rtc_client_destroy(client);
}

static int subscribe(chttp_application *http, void *user) {
  rtc_http_fixture *fixture = user;
  uint16_t port;
  int rc = chttp_application_port(http, &port);
  if (rc != 0) return rc;
  char base[64];
  fmt(base, sizeof(base), "http://127.0.0.1:{}/edge", port);

  turbo_rtc_subscriber_config_t config;
  turbo_rtc_subscriber_snapshot_t snapshot;
  turbo_rtc_subscriber_t *subscriber = NULL;
  turbo_rtc_subscriber_config_init(&config);
  config.whep_base_url = base;
  config.whep_path = RTC_TEST_ENDPOINT;
  config.allow_plaintext_loopback = 1;
  config.allow_loopback = 1;
  config.on_audio = consume_audio;
  rc = turbo_rtc_subscriber_create(&config, &subscriber);
  if (rc != 0) return rc;

  check_equal(turbo_rtc_subscriber_prepare(subscriber), TURBO_RTC_CLIENT_OK);
  check_equal(turbo_rtc_subscriber_start(subscriber), TURBO_RTC_CLIENT_EHTTP);
  turbo_rtc_subscriber_snapshot_init(&snapshot);
  check_equal(turbo_rtc_subscriber_snapshot(subscriber, &snapshot), TURBO_RTC_CLIENT_OK);
  check_equal(snapshot.session_active, 1);
  check_equal(snapshot.last_http_status, 503);
  check_equal(turbo_rtc_subscriber_stop(subscriber), TURBO_RTC_CLIENT_OK);
  check_equal(turbo_rtc_subscriber_snapshot(subscriber, &snapshot), TURBO_RTC_CLIENT_OK);
  check_equal(snapshot.session_active, 0);
  check_equal(atomic_load(&fixture->deletes), 2u);
  return turbo_rtc_subscriber_destroy(subscriber);
}

static void check_cleanup_retry(chttp_application_body_fn exercise) {
  static const chttp_action actions[] = {
      CHTTP_MAPPING(CHTTP_METHOD_POST, "/edge" RTC_TEST_ENDPOINT, rtc_test_create_resource),
      CHTTP_MAPPING(CHTTP_METHOD_DELETE, RTC_TEST_RESOURCE, rtc_test_delete_resource),
  };
  rtc_http_fixture fixture = {0};
  const salts_configurator_provider_binding provider = {
      sizeof(provider), SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION,
      cmeta_component_meta(RtcHttpFixture), &fixture, NULL, fixture_borrow, NULL, NULL};
  const salts_configurator_deployment deployment = {&provider, NULL, NULL};
  const chttp_controller controller = {
      .component_id = "RtcHttpFixture", .receiver = cmeta_reflected_data(rtc_http_fixture),
      .actions = actions, .action_count = sizeof(actions) / sizeof(actions[0])};
  chttp_application_config config = chttp_application_config_default();
  config.components = &deployment;
  config.component_count = 1;
  config.dependency_capacity = 1;
  config.controllers = &controller;
  config.controller_count = 1;

  chttp_application app = {0};
  chttp_application_outcome outcome = {0};
  check_equal(chttp_application_with(&app, &config, exercise, &fixture, &outcome), 0);
  check_equal(outcome.operation_status, 0);
  check_equal(outcome.close_status, 0);
}

spec("RTC HTTP cleanup after receiving Location with an empty SDP answer") {
  it("retries WHIP cleanup against the exact resource path after a failed DELETE") {
    check_cleanup_retry(publish);
  }
  it("retries WHEP cleanup against the exact resource path after a failed DELETE") {
    check_cleanup_retry(subscribe);
  }
}
