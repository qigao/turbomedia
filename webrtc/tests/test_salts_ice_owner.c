#include "salts_ice_owner.h"
#include "tinytest.h"

#include <stdint.h>
#include <string.h>

typedef struct {
    unsigned count;
    int status;
} ice_tracked_result_t;

static void record_tracked_result(void *operation, int status) {
    ice_tracked_result_t *result = operation;
    ++result->count;
    result->status = status;
}

suite("SaltsNet ICE owner") {
  group("lifecycle") {
    it("creates credentials and reaches terminal close") {
      ice_config_t config = ice_default_config();
      turbo_ice_owner_t *owner = turbo_ice_owner_create(&config, NULL);
      char ufrag[32] = {0};
      char pwd[64] = {0};
      ice_path_rtt_t sample = {.rtt_ms = 123u};

      check_not_null(owner);
      check_equal(turbo_ice_owner_get_path_rtt(owner, &sample),
                  TURBO_ICE_PATH_UNAVAILABLE);
      check_equal(sample.rtt_ms, 123u);
      check_equal(turbo_ice_owner_get_state(owner), ICE_STATE_NEW);
      check_equal(
          turbo_ice_owner_get_local_credentials(
              owner, ufrag, sizeof(ufrag), pwd, sizeof(pwd)),
          0);
      check(strlen(ufrag) >= ICE_UFRAG_LEN);
      check(strlen(pwd) >= ICE_PWD_LEN);

      turbo_ice_owner_close(owner);
      check_equal(turbo_ice_owner_get_state(owner), ICE_STATE_CLOSED);
      check_equal(turbo_ice_owner_get_path_rtt(owner, &sample),
                  TURBO_ICE_PATH_UNAVAILABLE);
      check_equal(sample.rtt_ms, 123u);
      check_equal(turbo_ice_owner_apply_remote_ice(owner, NULL, NULL,
                      0, ICE_ADMISSION_ROLE_KEEP, NULL, 0u, 1, NULL),
                  ICE_AGENT_ERROR_CLOSED);
      check_equal(turbo_ice_owner_set_allow_loopback(owner, 1),
                  ICE_AGENT_ERROR_CLOSED);
      check_equal(turbo_ice_owner_apply_remote_ice(owner, NULL, NULL,
                      0, ICE_ADMISSION_ROLE_CONTROLLING, NULL, 0u, 0, NULL),
                  ICE_AGENT_ERROR_CLOSED);
      turbo_ice_owner_destroy(owner);
    }

    it("commits role and generation on its owner thread and returns the new credentials") {
      ice_config_t config = ice_default_config();
      turbo_ice_owner_t *owner = turbo_ice_owner_create(&config, NULL);
      char first_ufrag[32] = {0};
      char first_pwd[64] = {0};
      turbo_ice_credentials_t snapshot = {0};
      char next_ufrag[32] = {0};
      char next_pwd[64] = {0};
      const char *const invalid[] = {
          "candidate:1 1 UDP 2130706431 127.0.0.1 65536 typ host"
      };
      const char *const valid[] = {
          "candidate:1 1 UDP 2130706431 127.0.0.1 41000 typ host ufrag second"
      };

      check_not_null(owner);
      check_equal(turbo_ice_owner_apply_remote_ice(owner, "first", "first-password",
                      0, ICE_ADMISSION_ROLE_CONTROLLED, NULL, 0u, 0, NULL), 0);
      check_equal(turbo_ice_owner_set_allow_loopback(owner, 1), 0);
      check_equal(
          turbo_ice_owner_get_local_credentials(
              owner, first_ufrag, sizeof(first_ufrag),
              first_pwd, sizeof(first_pwd)),
          0);
      check_equal(turbo_ice_owner_apply_remote_ice(owner, "second", "second-password",
                      1, ICE_ADMISSION_ROLE_CONTROLLING, invalid, 1u, 1, &snapshot), -3);
      check_equal(snapshot.ufrag[0], 0);
      check_equal(snapshot.pwd[0], 0);
      check_equal(turbo_ice_owner_get_local_credentials(owner,
                      next_ufrag, sizeof(next_ufrag), next_pwd, sizeof(next_pwd)), 0);
      check_equal(strcmp(first_ufrag, next_ufrag), 0);
      check_equal(strcmp(first_pwd, next_pwd), 0);
      check_equal(turbo_ice_owner_apply_remote_ice(owner, "second", "second-password",
                      1, ICE_ADMISSION_ROLE_CONTROLLING, valid, 1u, 1, &snapshot), 0);
      ice_path_rtt_t sample = {.path_generation = 9u, .rtt_ms = 123u, .age_ms = 17u};
      check_equal(turbo_ice_owner_get_path_rtt(owner, &sample),
                  TURBO_ICE_PATH_UNAVAILABLE);
      check_equal(sample.path_generation, 9u);
      check_equal(sample.rtt_ms, 123u);
      check_equal(sample.age_ms, 17u);
      check_equal(
          turbo_ice_owner_get_local_credentials(
              owner, next_ufrag, sizeof(next_ufrag),
              next_pwd, sizeof(next_pwd)),
          0);
      check_not_equal(first_ufrag, next_ufrag);
      check_not_equal(first_pwd, next_pwd);
      check_equal(strcmp(snapshot.ufrag, next_ufrag), 0);
      check_equal(strcmp(snapshot.pwd, next_pwd), 0);
      turbo_ice_owner_destroy(owner);
    }

    it("rejects an unsupported restart options version") {
      ice_config_t config = ice_default_config();
      turbo_ice_owner_t *owner = turbo_ice_owner_create(&config, NULL);
      ice_restart_options_t options = ice_restart_options_default();

      check_not_null(owner);
      options.version++;
      check_equal(
          turbo_ice_owner_restart(owner, &options),
          ICE_AGENT_ERROR_INVALID_OPTIONS);
      turbo_ice_owner_destroy(owner);
    }

    it("bounds asynchronous datagrams and rejects sends after close") {
      ice_config_t config = ice_default_config();
      turbo_ice_owner_t *owner = turbo_ice_owner_create(&config, NULL);
      uint8_t datagram[TURBO_ICE_OWNER_MAX_DATAGRAM_BYTES] = {0};
      uint8_t too_large[TURBO_ICE_OWNER_MAX_DATAGRAM_BYTES + 1] = {0};

      check_not_null(owner);
      check_equal(turbo_ice_owner_send_async(owner, NULL, 1), -1);
      check_equal(turbo_ice_owner_send_async(owner, datagram, 0), -1);
      check_equal(
          turbo_ice_owner_send_async(owner, too_large, sizeof(too_large)), -1);
      check_equal(
          turbo_ice_owner_send_async(owner, datagram, sizeof(datagram)), 0);

      /* A tracked send has exactly one completion, even when close races
       * the queued handoff. Stop must settle it before returning. */
      ice_tracked_result_t tracked = {0};
      check_equal(turbo_ice_owner_send_tracked(owner, datagram, 1,
                      record_tracked_result, &tracked), 0);
      turbo_ice_owner_stop(owner);
      check_equal(tracked.count, 1u);
      check_not_equal(tracked.status, 0);
      check_equal(turbo_ice_owner_get_state(owner), ICE_STATE_CLOSED);
      check_equal(turbo_ice_owner_send_async(owner, datagram, 1), -1);
      check_equal(turbo_ice_owner_send_tracked(owner, datagram, 1,
                      record_tracked_result, &tracked), -1);
      turbo_ice_owner_destroy(owner);
      check_equal(tracked.count, 1u);
    }
  }
}
