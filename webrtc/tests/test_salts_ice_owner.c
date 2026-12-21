#include "salts_ice_owner.h"
#include "tinytest.h"

#include <core/clock.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <threads/threads.h>

typedef struct {
    unsigned count;
    int status;
} ice_tracked_result_t;

static void record_tracked_result(void *operation, int status) {
    ice_tracked_result_t *result = operation;
    ++result->count;
    result->status = status;
}

typedef struct {
    sync_mutex_t mutex;
    sync_cond_t cond;
    int entered;
    int release;
} ice_blocking_done_t;

static void blocking_tracked_done(void *operation, int status) {
    ice_blocking_done_t *gate = (ice_blocking_done_t *)operation;
    (void)status;
    sync_mutex_lock(&gate->mutex);
    gate->entered = 1;
    sync_cond_broadcast(&gate->cond);
    while (!gate->release) {
        sync_cond_wait(&gate->cond, &gate->mutex);
    }
    sync_mutex_unlock(&gate->mutex);
}

typedef struct {
    turbo_ice_owner_t *owner;
    atomic_int result;
} ice_checks_arg_t;

static void run_start_checks(void *arg) {
    ice_checks_arg_t *ctx = (ice_checks_arg_t *)arg;
    atomic_store(&ctx->result, turbo_ice_owner_start_checks(ctx->owner));
}

typedef struct {
    turbo_ice_owner_t *owner;
    atomic_int stop;
    atomic_uint sent;
    atomic_uint full;
} ice_continuous_sender_t;

static void run_continuous_sender(void *arg) {
    ice_continuous_sender_t *sender = (ice_continuous_sender_t *)arg;
    uint8_t payload[64];
    memset(payload, 0xA5, sizeof(payload));
    while (!atomic_load(&sender->stop)) {
        int rc = turbo_ice_owner_send_async(sender->owner, payload, sizeof(payload));
        if (rc == 0) {
            atomic_fetch_add(&sender->sent, 1u);
        } else if (rc == -EAGAIN) {
            atomic_fetch_add(&sender->full, 1u);
            sleep_ms(1);
        } else {
            break;
        }
    }
}

static void record_received_marker(
    salts_ice_agent_t *agent, const void *data, size_t len, void *user_data) {
    atomic_uint *received = (atomic_uint *)user_data;
    (void)agent;
    if (data && len >= 4u && memcmp(data, "PING", 4u) == 0) {
        atomic_fetch_add(received, 1u);
    }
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

    it("returns -EAGAIN on full send ring without failing the owner") {
      ice_config_t config = ice_default_config();
      turbo_ice_owner_t *owner = turbo_ice_owner_create(&config, NULL);
      uint8_t datagram[16] = {1};
      ice_blocking_done_t gate = {0};

      check_not_null(owner);
      sync_mutex_init(&gate.mutex);
      sync_cond_init(&gate.cond);

      /* Pause the owner thread inside a tracked send callback so the send ring
       * fills deterministically. */
      check_equal(turbo_ice_owner_send_tracked(
                      owner, datagram, sizeof(datagram),
                      blocking_tracked_done, &gate), 0);
      sync_mutex_lock(&gate.mutex);
      while (!gate.entered) {
        sync_cond_wait(&gate.cond, &gate.mutex);
      }
      sync_mutex_unlock(&gate.mutex);

      for (int i = 0; i < TURBO_ICE_OWNER_SEND_CAPACITY; ++i) {
        check_equal(
            turbo_ice_owner_send_async(owner, datagram, sizeof(datagram)), 0);
      }

      /* Ring is full: both async and tracked sends must report -EAGAIN,
       * leaving the owner live rather than closed/failed. */
      ice_tracked_result_t overflow = {0};
      check_equal(
          turbo_ice_owner_send_async(owner, datagram, sizeof(datagram)),
          -EAGAIN);
      check_equal(
          turbo_ice_owner_send_tracked(owner, datagram, sizeof(datagram),
                                       record_tracked_result, &overflow),
          -EAGAIN);
      check_equal(overflow.count, 0u);
      check_equal(turbo_ice_owner_get_state(owner), ICE_STATE_NEW);

      /* Unblock the owner thread and verify the ring drains and accepts again. */
      sync_mutex_lock(&gate.mutex);
      gate.release = 1;
      sync_cond_broadcast(&gate.cond);
      sync_mutex_unlock(&gate.mutex);

      uint64_t deadline = monotonic_ms() + 2000u;
      int resumed = -EAGAIN;
      while (monotonic_ms() < deadline) {
        resumed = turbo_ice_owner_send_async(owner, datagram, sizeof(datagram));
        if (resumed == 0) break;
        sleep_ms(1);
      }
      check_equal(resumed, 0);

      turbo_ice_owner_destroy(owner);
      sync_cond_destroy(&gate.cond);
      sync_mutex_destroy(&gate.mutex);
    }

    it("does not starve inbound polling under continuous async sends") {
      ice_config_t cfg_a = ice_default_config();
      ice_config_t cfg_b = ice_default_config();
      atomic_uint received_on_a = 0;
      ice_callbacks_t cb_a = {.on_data = record_received_marker, .user_data = &received_on_a};
      char ufrag_a[32] = {0}, pwd_a[64] = {0};
      char ufrag_b[32] = {0}, pwd_b[64] = {0};
      char cand_a_buf[ICE_MAX_CANDIDATES][256];
      char cand_b_buf[ICE_MAX_CANDIDATES][256];
      const char *cand_a_ptrs[ICE_MAX_CANDIDATES];
      const char *cand_b_ptrs[ICE_MAX_CANDIDATES];
      int count_a, count_b;

      cfg_a.is_controlling = 1;
      cfg_a.allow_loopback = 1;
      cfg_b.is_controlling = 0;
      cfg_b.allow_loopback = 1;

      turbo_ice_owner_t *owner_a = turbo_ice_owner_create(&cfg_a, &cb_a);
      turbo_ice_owner_t *owner_b = turbo_ice_owner_create(&cfg_b, NULL);
      check_not_null(owner_a);
      check_not_null(owner_b);

      check_equal(turbo_ice_owner_gather_candidates(owner_a), 0);
      check_equal(turbo_ice_owner_gather_candidates(owner_b), 0);
      check_equal(turbo_ice_owner_get_local_credentials(
                      owner_a, ufrag_a, sizeof(ufrag_a), pwd_a, sizeof(pwd_a)), 0);
      check_equal(turbo_ice_owner_get_local_credentials(
                      owner_b, ufrag_b, sizeof(ufrag_b), pwd_b, sizeof(pwd_b)), 0);

      count_a = turbo_ice_owner_get_local_candidate_count(owner_a);
      count_b = turbo_ice_owner_get_local_candidate_count(owner_b);
      check(count_a > 0);
      check(count_b > 0);
      for (int i = 0; i < count_a; ++i) {
        ice_candidate_t cand;
        check_equal(turbo_ice_owner_get_local_candidate(owner_a, i, &cand), 0);
        check(ice_candidate_to_sdp(&cand, cand_a_buf[i], sizeof(cand_a_buf[i])) > 0);
        cand_a_ptrs[i] = cand_a_buf[i];
      }
      for (int i = 0; i < count_b; ++i) {
        ice_candidate_t cand;
        check_equal(turbo_ice_owner_get_local_candidate(owner_b, i, &cand), 0);
        check(ice_candidate_to_sdp(&cand, cand_b_buf[i], sizeof(cand_b_buf[i])) > 0);
        cand_b_ptrs[i] = cand_b_buf[i];
      }

      check_equal(turbo_ice_owner_apply_remote_ice(
                      owner_a, ufrag_b, pwd_b, 0, ICE_ADMISSION_ROLE_CONTROLLING,
                      cand_b_ptrs, (size_t)count_b, 1, NULL), 0);
      check_equal(turbo_ice_owner_apply_remote_ice(
                      owner_b, ufrag_a, pwd_a, 0, ICE_ADMISSION_ROLE_CONTROLLED,
                      cand_a_ptrs, (size_t)count_a, 1, NULL), 0);

      ice_checks_arg_t arg_a = {.owner = owner_a};
      ice_checks_arg_t arg_b = {.owner = owner_b};
      atomic_init(&arg_a.result, -1);
      atomic_init(&arg_b.result, -1);
      sync_thread_t check_a, check_b;
      check_equal(sync_thread_create(&check_a, run_start_checks, &arg_a), 0);
      check_equal(sync_thread_create(&check_b, run_start_checks, &arg_b), 0);
      (void)sync_thread_join(&check_a);
      (void)sync_thread_join(&check_b);
      sync_thread_destroy(&check_a);
      sync_thread_destroy(&check_b);
      check_equal(atomic_load(&arg_a.result), 0);
      check_equal(atomic_load(&arg_b.result), 0);

      /* Continuously saturate owner_a's async send ring while owner_b sends
       * inbound PING datagrams to owner_a. */
      ice_continuous_sender_t sender = {.owner = owner_a};
      atomic_init(&sender.stop, 0);
      atomic_init(&sender.sent, 0u);
      atomic_init(&sender.full, 0u);
      sync_thread_t flood_thread;
      check_equal(sync_thread_create(&flood_thread, run_continuous_sender, &sender), 0);

      const uint8_t ping[] = {'P', 'I', 'N', 'G', 1, 2, 3, 4};
      uint64_t deadline = monotonic_ms() + 3000u;
      while (monotonic_ms() < deadline && atomic_load(&received_on_a) < 5u) {
        (void)turbo_ice_owner_send_async(owner_b, ping, sizeof(ping));
        sleep_ms(5);
      }

      atomic_store(&sender.stop, 1);
      (void)sync_thread_join(&flood_thread);
      sync_thread_destroy(&flood_thread);

      check(atomic_load(&sender.sent) > 0u);
      check(atomic_load(&received_on_a) >= 5u);

      turbo_ice_owner_destroy(owner_a);
      turbo_ice_owner_destroy(owner_b);
    }
  }
}
