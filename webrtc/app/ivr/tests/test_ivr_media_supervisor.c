#include "ivr_media_supervisor.h"
#include "ivr_peer_link.h"
#include "ivr_thread.h"
#include "ivr_whep_transport.h"
#include "ivr_whip_transport.h"
#include "tinytest.h"

#include <string.h>

typedef struct {
    ivr_mutex_t lock;
    unsigned restart_count;
    uint64_t last_restart_generation;
    unsigned disconnected;
    unsigned reconnected;
    unsigned exhausted;
    unsigned input_stalled;
} supervisor_probe_t;

static ivr_media_supervisor_t *g_supervisor;
static supervisor_probe_t g_probe;

static uint32_t probe_restart(void *context, uint64_t generation) {
    supervisor_probe_t *probe = (supervisor_probe_t *)context;
    ivr_mutex_lock(&probe->lock);
    probe->restart_count++;
    probe->last_restart_generation = generation;
    ivr_mutex_unlock(&probe->lock);
    return 0;
}

static void probe_event(void *context, ivr_media_reconnect_event_t event,
                        uint64_t generation) {
    supervisor_probe_t *probe = (supervisor_probe_t *)context;
    (void)generation;
    ivr_mutex_lock(&probe->lock);
    if (event == IVR_MEDIA_RECONNECT_EVENT_DISCONNECTED) {
        probe->disconnected++;
    } else if (event == IVR_MEDIA_RECONNECT_EVENT_RECONNECTED) {
        probe->reconnected++;
    } else if (event == IVR_MEDIA_RECONNECT_EVENT_RETRY_EXHAUSTED) {
        probe->exhausted++;
    } else if (event == IVR_MEDIA_RECONNECT_EVENT_INPUT_STALLED) {
        probe->input_stalled++;
    }
    ivr_mutex_unlock(&probe->lock);
}

static int wait_for(unsigned *field, unsigned expected, uint64_t timeout_ms) {
    uint64_t waited = 0;
    while (waited < timeout_ms) {
        unsigned value;
        ivr_mutex_lock(&g_probe.lock);
        value = *field;
        ivr_mutex_unlock(&g_probe.lock);
        if (value >= expected) {
            return 1;
        }
        ivr_thread_sleep_ms(10);
        waited += 10;
    }
    return 0;
}

void setUp(void) {
    ivr_media_supervisor_config_t config;
    memset(&g_probe, 0, sizeof(g_probe));
    check_equal((int)(ivr_mutex_init(&g_probe.lock)), (int)(0));
    memset(&config, 0, sizeof(config));
    config.reconnect.max_attempts = 3;
    config.reconnect.initial_backoff_ms = 20;
    config.reconnect.max_backoff_ms = 40;
    config.reconnect.total_deadline_ms = 500;
    config.restart = probe_restart;
    config.restart_context = &g_probe;
    config.on_event = probe_event;
    config.event_context = &g_probe;
    check_equal(ivr_media_supervisor_create(&config, &g_supervisor), IVR_OK);
    check_equal(ivr_media_supervisor_start(g_supervisor), IVR_OK);
    check_true(wait_for(&g_probe.restart_count, 1, 500));
}

void tearDown(void) {
    ivr_media_supervisor_destroy(g_supervisor);
    g_supervisor = NULL;
    ivr_mutex_destroy(&g_probe.lock);
}

void test_callbacks_are_copied_and_retry_runs_on_owner(void) {
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHIP, 1,
                    IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE), IVR_OK);
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHEP, 1,
                    IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE), IVR_OK);
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHIP, 1,
                    IVR_MEDIA_LINK_DISCONNECTED, IVR_MEDIA_ERROR_NONE), IVR_OK);
    check_true(wait_for(&g_probe.disconnected, 1, 500));
    check_true(wait_for(&g_probe.restart_count, 2, 500));

    ivr_mutex_lock(&g_probe.lock);
    check_equal((uint64_t)(g_probe.last_restart_generation), (uint64_t)(2u));
    ivr_mutex_unlock(&g_probe.lock);
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHIP, 2,
                    IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE), IVR_OK);
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHEP, 2,
                    IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE), IVR_OK);
    check_true(wait_for(&g_probe.reconnected, 1, 500));
}

void test_input_stall_is_distinct_and_retried(void) {
    check_equal(ivr_media_supervisor_submit_state(
                    g_supervisor, IVR_MEDIA_LINK_WHEP, 1,
                    IVR_MEDIA_LINK_DISCONNECTED,
                    IVR_MEDIA_ERROR_INPUT_STALLED), IVR_OK);
    check_true(wait_for(&g_probe.input_stalled, 1, 500));
    check_true(wait_for(&g_probe.disconnected, 1, 500));
    check_true(wait_for(&g_probe.restart_count, 2, 500));
}

void test_stop_is_callback_barrier(void) {
    ivr_media_supervisor_stop(g_supervisor);
    check_equal(ivr_media_supervisor_submit_state(
                         g_supervisor, IVR_MEDIA_LINK_WHIP, 1,
                         IVR_MEDIA_LINK_FAILED,
                         IVR_MEDIA_ERROR_PEER_FAILED), IVR_ECLOSED);
}

typedef struct {
    ivr_mutex_t lock;
    int block_restart;
    int restart_entered;
    int fail_first_restart;
    unsigned restart_count;
    uint64_t last_restart_generation;
    unsigned input_stalled;
    unsigned exhausted;
    unsigned reconnected;
} custom_supervisor_probe_t;

static uint32_t custom_probe_restart(void *context, uint64_t generation) {
    custom_supervisor_probe_t *probe = (custom_supervisor_probe_t *)context;
    int should_fail = 0;
    ivr_mutex_lock(&probe->lock);
    probe->restart_count++;
    probe->last_restart_generation = generation;
    probe->restart_entered = 1;
    should_fail = probe->fail_first_restart && generation == 1u;
    ivr_mutex_unlock(&probe->lock);
    for (;;) {
        int blocked;
        ivr_mutex_lock(&probe->lock);
        blocked = probe->block_restart;
        ivr_mutex_unlock(&probe->lock);
        if (!blocked) {
            break;
        }
        ivr_thread_sleep_ms(5);
    }
    return should_fail ? IVR_MEDIA_RESTART_WHIP_FAILED : 0u;
}

static void custom_probe_event(void *context,
                               ivr_media_reconnect_event_t event,
                               uint64_t generation) {
    custom_supervisor_probe_t *probe = (custom_supervisor_probe_t *)context;
    (void)generation;
    ivr_mutex_lock(&probe->lock);
    if (event == IVR_MEDIA_RECONNECT_EVENT_INPUT_STALLED) {
        probe->input_stalled++;
    } else if (event == IVR_MEDIA_RECONNECT_EVENT_RETRY_EXHAUSTED) {
        probe->exhausted++;
    } else if (event == IVR_MEDIA_RECONNECT_EVENT_RECONNECTED) {
        probe->reconnected++;
    }
    ivr_mutex_unlock(&probe->lock);
}

static int custom_wait_for(custom_supervisor_probe_t *probe, unsigned *field,
                           unsigned expected, uint64_t timeout_ms) {
    uint64_t waited = 0;
    while (waited < timeout_ms) {
        unsigned value;
        ivr_mutex_lock(&probe->lock);
        value = *field;
        ivr_mutex_unlock(&probe->lock);
        if (value >= expected) {
            return 1;
        }
        ivr_thread_sleep_ms(10);
        waited += 10;
    }
    return 0;
}

static void test_input_stall_exhaustion_emits_terminal_event(void) {
    custom_supervisor_probe_t probe;
    ivr_media_supervisor_config_t config;
    ivr_media_supervisor_t *supervisor = NULL;

    memset(&probe, 0, sizeof(probe));
    check_equal(ivr_mutex_init(&probe.lock), 0);
    memset(&config, 0, sizeof(config));
    config.reconnect.max_attempts = 1;
    config.reconnect.initial_backoff_ms = 20;
    config.reconnect.max_backoff_ms = 40;
    config.reconnect.total_deadline_ms = 500;
    config.restart = custom_probe_restart;
    config.restart_context = &probe;
    config.on_event = custom_probe_event;
    config.event_context = &probe;
    check_equal(ivr_media_supervisor_create(&config, &supervisor), IVR_OK);
    check_equal(ivr_media_supervisor_start(supervisor), IVR_OK);
    check_true(custom_wait_for(&probe, &probe.restart_count, 1, 500));

    check_equal(ivr_media_supervisor_submit_state(
                    supervisor, IVR_MEDIA_LINK_WHEP, 1,
                    IVR_MEDIA_LINK_DISCONNECTED,
                    IVR_MEDIA_ERROR_INPUT_STALLED),
                IVR_OK);
    check_true(custom_wait_for(&probe, &probe.input_stalled, 1, 500));
    check_true(custom_wait_for(&probe, &probe.exhausted, 1, 500));

    ivr_media_supervisor_destroy(supervisor);
    ivr_mutex_destroy(&probe.lock);
}

static void test_queue_overflow_emits_terminal_event(void) {
    custom_supervisor_probe_t probe;
    ivr_media_supervisor_config_t config;
    ivr_media_supervisor_t *supervisor = NULL;
    ivr_media_reconnect_snapshot_t snapshot;
    uint64_t overflows = 0u;
    int entered = 0;

    memset(&probe, 0, sizeof(probe));
    check_equal(ivr_mutex_init(&probe.lock), 0);
    probe.block_restart = 1;
    memset(&config, 0, sizeof(config));
    config.reconnect.max_attempts = 3;
    config.reconnect.initial_backoff_ms = 20;
    config.reconnect.max_backoff_ms = 40;
    config.reconnect.total_deadline_ms = 500;
    config.restart = custom_probe_restart;
    config.restart_context = &probe;
    config.on_event = custom_probe_event;
    config.event_context = &probe;
    check_equal(ivr_media_supervisor_create(&config, &supervisor), IVR_OK);
    check_equal(ivr_media_supervisor_start(supervisor), IVR_OK);

    for (int i = 0; i < 100 && !entered; ++i) {
        ivr_mutex_lock(&probe.lock);
        entered = probe.restart_entered;
        ivr_mutex_unlock(&probe.lock);
        if (!entered) {
            ivr_thread_sleep_ms(5);
        }
    }
    check_true(entered);

    /* Fill the 16-slot supervisor queue while the owner thread is blocked in
       restart, then overflow on the 17th submission. */
    for (int i = 0; i < 16; ++i) {
        check_equal(ivr_media_supervisor_submit_state(
                        supervisor, IVR_MEDIA_LINK_WHIP, 1,
                        IVR_MEDIA_LINK_CONNECTING, IVR_MEDIA_ERROR_NONE),
                    IVR_OK);
    }
    check_equal(ivr_media_supervisor_submit_state(
                    supervisor, IVR_MEDIA_LINK_WHIP, 1,
                    IVR_MEDIA_LINK_CONNECTING, IVR_MEDIA_ERROR_NONE),
                IVR_ENOSPC);

    ivr_mutex_lock(&probe.lock);
    probe.block_restart = 0;
    ivr_mutex_unlock(&probe.lock);

    check_true(custom_wait_for(&probe, &probe.exhausted, 1, 1000));
    check_equal(ivr_media_supervisor_snapshot(supervisor, &snapshot,
                                              &overflows),
                IVR_OK);
    check_equal(overflows, (uint64_t)1u);

    ivr_media_supervisor_destroy(supervisor);
    ivr_mutex_destroy(&probe.lock);
}

typedef struct {
    ivr_mutex_t lock;
    uint64_t last_generation;
    unsigned connecting_count;
} transport_gen_probe_t;

static void on_transport_gen_state(void *context, const ivr_call_ref_t *call,
                                   uint64_t attempt_generation,
                                   ivr_media_link_state_t state,
                                   int error_code) {
    transport_gen_probe_t *probe = (transport_gen_probe_t *)context;
    (void)call;
    (void)error_code;
    ivr_mutex_lock(&probe->lock);
    if (state == IVR_MEDIA_LINK_CONNECTING) {
        probe->last_generation = attempt_generation;
        probe->connecting_count++;
    }
    ivr_mutex_unlock(&probe->lock);
}

static int dummy_whep_audio(void *context, const ivr_call_ref_t *call,
                            const uint8_t *pcm, size_t length,
                            uint32_t sample_rate, uint64_t rtp_timestamp) {
    (void)context;
    (void)call;
    (void)pcm;
    (void)length;
    (void)sample_rate;
    (void)rtp_timestamp;
    return 0;
}

static void test_explicit_attempt_generation_propagation(void) {
    /* 1. Supervisor advances generation after early restart failure and
       rejects stale generation 1 callbacks while accepting generation 2. */
    {
        custom_supervisor_probe_t probe;
        ivr_media_supervisor_config_t config;
        ivr_media_supervisor_t *supervisor = NULL;
        ivr_media_reconnect_snapshot_t snapshot;
        uint64_t overflows = 0u;

        memset(&probe, 0, sizeof(probe));
        check_equal(ivr_mutex_init(&probe.lock), 0);
        probe.fail_first_restart = 1;
        memset(&config, 0, sizeof(config));
        config.reconnect.max_attempts = 3;
        config.reconnect.initial_backoff_ms = 20;
        config.reconnect.max_backoff_ms = 40;
        config.reconnect.total_deadline_ms = 500;
        config.restart = custom_probe_restart;
        config.restart_context = &probe;
        config.on_event = custom_probe_event;
        config.event_context = &probe;
        check_equal(ivr_media_supervisor_create(&config, &supervisor), IVR_OK);
        check_equal(ivr_media_supervisor_start(supervisor), IVR_OK);
        check_true(custom_wait_for(&probe, &probe.restart_count, 2, 500));

        ivr_mutex_lock(&probe.lock);
        check_equal(probe.last_restart_generation, (uint64_t)2u);
        ivr_mutex_unlock(&probe.lock);

        check_equal(ivr_media_supervisor_submit_state(
                        supervisor, IVR_MEDIA_LINK_WHIP, 1,
                        IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE),
                    IVR_OK);
        check_equal(ivr_media_supervisor_submit_state(
                        supervisor, IVR_MEDIA_LINK_WHIP, 2,
                        IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE),
                    IVR_OK);
        check_equal(ivr_media_supervisor_submit_state(
                        supervisor, IVR_MEDIA_LINK_WHEP, 2,
                        IVR_MEDIA_LINK_CONNECTED, IVR_MEDIA_ERROR_NONE),
                    IVR_OK);
        check_true(custom_wait_for(&probe, &probe.reconnected, 1, 500));
        check_equal(ivr_media_supervisor_snapshot(supervisor, &snapshot,
                                                  &overflows),
                    IVR_OK);
        check_equal(snapshot.stale_callbacks, (uint64_t)1u);
        check_equal(overflows, (uint64_t)0u);

        ivr_media_supervisor_destroy(supervisor);
        ivr_mutex_destroy(&probe.lock);
    }

    /* 2. WHIP and WHEP start_generation validate generation != 0 and emit the
       exact explicit generation even across early start failures. */
    {
        transport_gen_probe_t whip_probe;
        transport_gen_probe_t whep_probe;
        ivr_whip_transport_config_t whip_cfg;
        ivr_whep_transport_config_t whep_cfg;
        ivr_whip_transport_t *whip = NULL;
        ivr_whep_transport_t *whep = NULL;
        const ivr_call_ref_t call = {
            .tenant_id = {"tenant-1", 8},
            .provider_session_id = {"sess-1", 6},
            .dialog_id = {"dlg-1", 5},
            .room_id = {"room-1", 6},
            .call_id = {"call-1", 6},
            .call_generation = 1u,
            .expected_room_version = 1u};

        memset(&whip_probe, 0, sizeof(whip_probe));
        memset(&whep_probe, 0, sizeof(whep_probe));
        check_equal(ivr_mutex_init(&whip_probe.lock), 0);
        check_equal(ivr_mutex_init(&whep_probe.lock), 0);

        memset(&whip_cfg, 0, sizeof(whip_cfg));
        whip_cfg.sfu_base_url = "http://127.0.0.1:1";
        whip_cfg.allow_plaintext_loopback = 1;
        whip_cfg.allow_loopback = 1;
        whip_cfg.http_timeout_ms = 50;
        whip_cfg.on_state = on_transport_gen_state;
        whip_cfg.state_context = &whip_probe;
        check_equal(ivr_whip_transport_create(&whip_cfg, &whip), IVR_OK);

        memset(&whep_cfg, 0, sizeof(whep_cfg));
        whep_cfg.sfu_base_url = "http://127.0.0.1:1";
        whep_cfg.allow_plaintext_loopback = 1;
        whep_cfg.allow_loopback = 1;
        whep_cfg.http_timeout_ms = 50;
        whep_cfg.on_state = on_transport_gen_state;
        whep_cfg.state_context = &whep_probe;
        whep_cfg.on_audio = dummy_whep_audio;
        check_equal(ivr_whep_transport_create(&whep_cfg, &whep), IVR_OK);

        check_equal(ivr_whip_transport_start_generation(whip, &call, 0u),
                    IVR_EINVAL);
        check_equal(
            ivr_whep_transport_start_generation(whep, &call, "call-1-rx", 0u),
            IVR_EINVAL);

        check_not_equal(ivr_whip_transport_start_generation(whip, &call, 7u),
                        IVR_OK);
        check_equal(whip_probe.connecting_count, 1u);
        check_equal(whip_probe.last_generation, (uint64_t)7u);

        check_not_equal(ivr_whip_transport_start_generation(whip, &call, 11u),
                        IVR_OK);
        check_equal(whip_probe.connecting_count, 2u);
        check_equal(whip_probe.last_generation, (uint64_t)11u);

        check_not_equal(
            ivr_whep_transport_start_generation(whep, &call, "call-1-rx", 13u),
            IVR_OK);
        check_equal(whep_probe.connecting_count, 1u);
        check_equal(whep_probe.last_generation, (uint64_t)13u);

        check_not_equal(
            ivr_whep_transport_start_generation(whep, &call, "call-1-rx", 19u),
            IVR_OK);
        check_equal(whep_probe.connecting_count, 2u);
        check_equal(whep_probe.last_generation, (uint64_t)19u);

        ivr_whep_transport_destroy(whep);
        ivr_whip_transport_destroy(whip);
        ivr_mutex_destroy(&whep_probe.lock);
        ivr_mutex_destroy(&whip_probe.lock);
    }
}

spec("test_ivr_media_supervisor") {
  before_each() { setUp(); }
  after_each() { tearDown(); }
  it("keeps polling when the last connection poll delivered CONNECTED") {
    ivr_media_link_state_t link = IVR_MEDIA_LINK_CONNECTING;
    int error = -1;
    check_false(ivr_peer_link_expire(&link, 100, 149, 50));
    check_true(ivr_peer_link_update(&link, TURBO_PEER_STATE_CONNECTED, &error));
    check_equal(error, IVR_MEDIA_ERROR_NONE);
    check_false(ivr_peer_link_expire(&link, 100, 150, 50));
    check_true(ivr_peer_link_live(link));
    check_equal(link, IVR_MEDIA_LINK_CONNECTED);
    check_false(ivr_peer_link_update(&link, TURBO_PEER_STATE_CONNECTED, &error));
    check_true(ivr_peer_link_update(&link, TURBO_PEER_STATE_DISCONNECTED, &error));
    check_false(ivr_peer_link_live(link));
    check_false(ivr_peer_link_update(&link, TURBO_PEER_STATE_CONNECTED, &error));
    check_equal(link, IVR_MEDIA_LINK_DISCONNECTED);
  };
  it("commits exactly one expiry and ignores callbacks for the expired attempt") {
    ivr_media_link_state_t link = IVR_MEDIA_LINK_CONNECTING;
    int error = -1;
    check_true(ivr_peer_link_expire(&link, 100, 150, 50));
    check_false(ivr_peer_link_live(link));
    check_false(ivr_peer_link_expire(&link, 100, 151, 50));
    check_false(ivr_peer_link_update(&link, TURBO_PEER_STATE_CONNECTED, &error));
    check_false(ivr_peer_link_update(&link, TURBO_PEER_STATE_CLOSED, &error));
    check_equal(link, IVR_MEDIA_LINK_FAILED);
    link = IVR_MEDIA_LINK_CONNECTING;
    check_true(ivr_peer_link_update(&link, TURBO_PEER_STATE_FAILED, &error));
    check_equal(error, IVR_MEDIA_ERROR_PEER_FAILED);
    check_false(ivr_peer_link_expire(&link, 100, 150, 50));
  };
  it("test_callbacks_are_copied_and_retry_runs_on_owner") { test_callbacks_are_copied_and_retry_runs_on_owner(); };
  it("test_input_stall_is_distinct_and_retried") { test_input_stall_is_distinct_and_retried(); };
  it("test_stop_is_callback_barrier") { test_stop_is_callback_barrier(); };
  it("test_input_stall_exhaustion_emits_terminal_event") { test_input_stall_exhaustion_emits_terminal_event(); };
  it("test_queue_overflow_emits_terminal_event") { test_queue_overflow_emits_terminal_event(); };
  it("test_explicit_attempt_generation_propagation") { test_explicit_attempt_generation_propagation(); };
}
