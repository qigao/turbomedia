/*
 * Exercise the real TurboMedia DataChannel Peer destroy barrier.
 *
 * This test builds the first-party DataChannel/DTLS/SCTP sources directly into
 * a private executable so Linux CI can instrument those exact translation
 * units under ThreadSanitizer. It does not enable the private C11 SCTP engine
 * in production; it validates the existing Peer operation/callback drain
 * contract that a future C11 adapter must reuse.
 */
#include "turbo_datachannel.h"
#include "turbo_datachannel_internal.h"
#include "turbo_srtp_defs.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <threads/threads.h>
#include <core/clock.h>
#include <core/tlog.h>

typedef struct peer_destroy_gate {
  sync_mutex_t mutex;
  sync_cond_t changed;
  turbo_dc_peer_t *peer;
  int callback_entered;
  int release_callback;
  int callback_returned;
  int feed_returned;
  int destroy_started;
  int destroy_returned;
} peer_destroy_gate;

static void transport_data_callback(void *opaque, const uint8_t *data,
                                    size_t len) {
  peer_destroy_gate *gate = (peer_destroy_gate *)opaque;
  assert(gate != NULL);
  /* External/ICE ingress is marshalled to the DataChannel state owner. */
  assert(turbo_dc_peer_is_on_owner(gate->peer));
  assert(data != NULL && len == 4u);
  assert(data[0] == 0x80u && data[1] == 0x60u);

  /* Deregistering from inside the callback must not wait for itself. */
  turbo_dc_peer_set_transport_data_handler(gate->peer, NULL, NULL);

  sync_mutex_lock(&gate->mutex);
  gate->callback_entered = 1;
  sync_cond_broadcast(&gate->changed);
  while (!gate->release_callback)
    sync_cond_wait(&gate->changed, &gate->mutex);
  gate->callback_returned = 1;
  sync_cond_broadcast(&gate->changed);
  sync_mutex_unlock(&gate->mutex);
}

static void feed_thread(void *opaque) {
  peer_destroy_gate *gate = (peer_destroy_gate *)opaque;
  static const uint8_t rtp_packet[4] = {0x80u, 0x60u, 0u, 0u};
  turbo_dc_peer_feed_transport_data(gate->peer, rtp_packet,
                                    sizeof(rtp_packet));
  sync_mutex_lock(&gate->mutex);
  gate->feed_returned = 1;
  sync_cond_broadcast(&gate->changed);
  sync_mutex_unlock(&gate->mutex);
}

static void destroy_thread(void *opaque) {
  peer_destroy_gate *gate = (peer_destroy_gate *)opaque;
  sync_mutex_lock(&gate->mutex);
  gate->destroy_started = 1;
  sync_cond_broadcast(&gate->changed);
  sync_mutex_unlock(&gate->mutex);

  turbo_dc_peer_destroy(gate->peer);

  sync_mutex_lock(&gate->mutex);
  gate->destroy_returned = 1;
  sync_cond_broadcast(&gate->changed);
  sync_mutex_unlock(&gate->mutex);
}

static void test_peer_destroy_waits_for_inflight_transport_callback(void) {
  peer_destroy_gate gate = {0};
  sync_thread_t feeder = NULL;
  sync_thread_t destroyer = NULL;
  turbo_dc_config_t config = {0};
  unsigned attempt;
  int saw_destroying = 0;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;

  sync_mutex_init(&gate.mutex);
  sync_cond_init(&gate.changed);
  assert(gate.mutex != NULL && gate.changed != NULL);

  turbo_dc_context_t *ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  gate.peer = turbo_dc_peer_create(ctx, NULL, 0u, &gate);
  assert(gate.peer != NULL);

  turbo_dc_peer_set_transport_data_handler(gate.peer,
                                           transport_data_callback, &gate);
  assert(sync_thread_create(&feeder, feed_thread, &gate) == 0);

  sync_mutex_lock(&gate.mutex);
  while (!gate.callback_entered)
    sync_cond_wait(&gate.changed, &gate.mutex);
  sync_mutex_unlock(&gate.mutex);

  assert(sync_thread_create(&destroyer, destroy_thread, &gate) == 0);
  sync_mutex_lock(&gate.mutex);
  while (!gate.destroy_started)
    sync_cond_wait(&gate.changed, &gate.mutex);
  sync_mutex_unlock(&gate.mutex);

  /*
   * The production destroy path closes Peer admission and then waits on
   * operation_cond until active_operations and transport_data_callbacks are
   * zero. Poll the protected predicate with a bounded deadline because the
   * current implementation does not signal a separate "destroying" event.
   * The callback remains blocked, so the Peer cannot be freed in this loop.
   */
  for (attempt = 0u; attempt < 5000u; ++attempt) {
    int destroying;
    uint32_t active_operations;
    uint32_t active_callbacks;
    int ssl_alive;

    sync_mutex_lock(&gate.peer->operation_mutex);
    destroying = gate.peer->destroying;
    active_operations = gate.peer->active_operations;
    active_callbacks = gate.peer->transport_data_callbacks;
    ssl_alive = gate.peer->dtls.flow != NULL;
    sync_mutex_unlock(&gate.peer->operation_mutex);

    if (destroying) {
      assert(active_operations >= 1u);
      assert(active_callbacks == 1u);
      assert(ssl_alive);
      saw_destroying = 1;
      break;
    }
    sleep_ms(1u);
  }
  assert(saw_destroying);

  sync_mutex_lock(&gate.mutex);
  assert(!gate.callback_returned);
  assert(!gate.feed_returned);
  assert(!gate.destroy_returned);
  gate.release_callback = 1;
  sync_cond_broadcast(&gate.changed);
  sync_mutex_unlock(&gate.mutex);

  assert(sync_thread_join(&feeder) == 0);
  assert(sync_thread_join(&destroyer) == 0);

  sync_mutex_lock(&gate.mutex);
  assert(gate.callback_returned);
  assert(gate.feed_returned);
  assert(gate.destroy_returned);
  sync_mutex_unlock(&gate.mutex);

  /* The Peer was unlinked/freed by destroyer; context teardown is now safe. */
  turbo_dc_context_destroy(ctx);
  sync_cond_destroy(&gate.changed);
  sync_mutex_destroy(&gate.mutex);
}

typedef struct handshake_owner_probe {
  turbo_dc_peer_t *peer;
  unsigned sends;
  unsigned state_callbacks;
} handshake_owner_probe;

static void observe_owner_send(void *opaque, const void *data, size_t len) {
  handshake_owner_probe *probe = (handshake_owner_probe *)opaque;
  assert(probe != NULL && probe->peer != NULL);
  assert(data != NULL && len > 0u);
  assert(turbo_dc_peer_is_on_owner(probe->peer));
  ++probe->sends;
}

static void observe_owner_state(turbo_dc_peer_t *peer,
                                turbo_dc_state_t old_state,
                                turbo_dc_state_t new_state,
                                void *opaque) {
  handshake_owner_probe *probe = (handshake_owner_probe *)opaque;
  (void)old_state;
  (void)new_state;
  assert(probe != NULL && probe->peer == peer);
  assert(turbo_dc_peer_is_on_owner(peer));
  ++probe->state_callbacks;
}

static void test_external_dtls_handshake_runs_on_owner(void) {
  turbo_dc_config_t config = {0};
  handshake_owner_probe probe = {0};
  turbo_dc_context_t *ctx;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  turbo_dc_peer_on_state(probe.peer, observe_owner_state);
  assert(turbo_dc_peer_set_dtls_role(probe.peer, 0) == 0);
  assert(turbo_dc_peer_is_dtls_server(probe.peer) == 0);
  assert(turbo_dc_peer_set_remote_fingerprint(
      probe.peer, "sha-256",
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:"
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA") == 0);
  assert(turbo_dc_peer_set_external_transport(
      probe.peer, &probe, observe_owner_send) == 0);

  /* The public caller is not the DataChannel owner. External sends, the
   * ClientHello, state callbacks, and SRTP-key queries use the owner. */
  {
    static const uint8_t probe_packet[2] = {0x16u, 0xfeu};
    uint8_t key_material[64] = {0};
    turbo_dc_peer_send_transport_data(probe.peer, probe_packet,
                                      sizeof(probe_packet));
    assert(probe.sends == 1u);
    assert(turbo_dc_peer_get_srtp_keys(probe.peer, key_material) == 0);
  }
  assert(turbo_dc_peer_connect(probe.peer) == 0);
  assert(probe.sends > 0u);
  turbo_dc_peer_close(probe.peer);
  assert(probe.state_callbacks >= 1u);

  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

static void unused_channel_open(turbo_dc_channel_t *channel, void *opaque) {
  (void)channel;
  (void)opaque;
}

static void unused_channel_message(turbo_dc_channel_t *channel,
                                   const void *data, size_t len,
                                   int is_binary, void *opaque) {
  (void)channel;
  (void)data;
  (void)len;
  (void)is_binary;
  (void)opaque;
}

static void unused_channel_close(turbo_dc_channel_t *channel, void *opaque) {
  (void)channel;
  (void)opaque;
}

static void unused_peer_channel(turbo_dc_peer_t *peer,
                                turbo_dc_channel_t *channel, void *opaque) {
  (void)peer;
  (void)channel;
  (void)opaque;
}

static void unused_peer_error(turbo_dc_peer_t *peer, int error_code,
                              const char *error_message, void *opaque) {
  (void)peer;
  (void)error_code;
  (void)error_message;
  (void)opaque;
}

static void test_channel_callback_metadata_is_owner_dispatched(void) {
  turbo_dc_config_t config = {0};
  turbo_dc_context_t *ctx;
  turbo_dc_peer_t *peer;
  turbo_dc_channel_t *channel;
  int marker = 42;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  peer = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(peer != NULL);
  turbo_dc_peer_on_channel(peer, unused_peer_channel);
  turbo_dc_peer_on_error(peer, unused_peer_error);

  channel = turbo_dc_channel_create(peer, "owner-contract", NULL);
  assert(channel != NULL);
  turbo_dc_channel_on_open(channel, unused_channel_open);
  turbo_dc_channel_on_message(channel, unused_channel_message);
  turbo_dc_channel_on_close(channel, unused_channel_close);
  turbo_dc_channel_set_user_data(channel, &marker);
  assert(turbo_dc_channel_get_user_data(channel) == &marker);
  assert(strcmp(turbo_dc_channel_get_label(channel), "owner-contract") == 0);
  assert(turbo_dc_channel_get_id(channel) == channel->id);
  assert(turbo_dc_channel_is_open(channel) == 0);
  assert(turbo_dc_channel_buffered_amount(channel) == 0u);

  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(ctx);
}

typedef struct callback_destroy_probe {
  sync_mutex_t mutex;
  sync_cond_t changed;
  turbo_dc_peer_t *peer;
  unsigned callbacks;
  int callback_returned;
  int retired;
} callback_destroy_probe;

static void request_callback_destroy(callback_destroy_probe *probe) {
  turbo_dc_peer_t *peer = probe->peer;
  assert(turbo_dc_peer_is_on_owner(peer));
  ++probe->callbacks;
  turbo_dc_peer_destroy(peer);
  turbo_dc_peer_destroy(peer); /* Reentrant repeat is idempotent. */
  assert(dc_peer_acquire(peer) != 0); /* Admission closes immediately. */
  assert(peer->dtls.flow != NULL);    /* Callback still owns live storage. */
  probe->callback_returned = 1;
}

static void destroy_from_state(turbo_dc_peer_t *peer,
                               turbo_dc_state_t old_state,
                               turbo_dc_state_t new_state, void *opaque) {
  (void)peer;
  (void)old_state;
  (void)new_state;
  request_callback_destroy((callback_destroy_probe *)opaque);
}

static void destroy_from_error(turbo_dc_peer_t *peer, int code,
                               const char *message, void *opaque) {
  (void)peer;
  (void)code;
  (void)message;
  request_callback_destroy((callback_destroy_probe *)opaque);
}

static void destroy_from_transport(void *opaque, const uint8_t *data,
                                   size_t len) {
  (void)data;
  (void)len;
  request_callback_destroy((callback_destroy_probe *)opaque);
}

static void observe_retirement(turbo_dc_peer_t *peer) {
  callback_destroy_probe *probe = (callback_destroy_probe *)peer->user_data;
  assert(turbo_dc_peer_is_on_owner(peer));
  assert(probe->callback_returned);
  assert(peer->active_operations == 0u);
  assert(peer->transport_data_callbacks == 0u);
  sync_mutex_lock(&probe->mutex);
  probe->retired = 1;
  sync_cond_broadcast(&probe->changed);
  sync_mutex_unlock(&probe->mutex);
}

static void trigger_error(void *arg1, void *arg2) {
  (void)arg2;
  dc_fail_peer((turbo_dc_peer_t *)arg1, TURBO_DC_ERROR_DTLS_HANDSHAKE,
               "callback destruction regression");
}

static void test_destroy_from_owner_callback(unsigned kind) {
  static const dc_transport_ops_t ops = {NULL, NULL, observe_retirement};
  static const uint8_t rtp[4] = {0x80u, 0x60u, 0u, 0u};
  turbo_dc_config_t config = {0};
  callback_destroy_probe probe = {0};
  turbo_dc_context_t *ctx;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;
  sync_mutex_init(&probe.mutex);
  sync_cond_init(&probe.changed);
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  /* Configure before publication to the active owner. */
  assert(dc_peer_acquire(probe.peer) == 0);
  probe.peer->transport_ops = &ops;
  if (kind == 0u) {
    turbo_dc_peer_on_state(probe.peer, destroy_from_state);
    turbo_dc_peer_close(probe.peer);
  } else if (kind == 1u) {
    turbo_dc_peer_on_error(probe.peer, destroy_from_error);
    turbo_dc_peer_on_state(probe.peer, destroy_from_state);
    assert(dc_peer_post_owner_sync(probe.peer, trigger_error,
                                   probe.peer, NULL) == SALTS_OK);
  } else {
    turbo_dc_peer_set_transport_data_handler(probe.peer,
                                             destroy_from_transport, &probe);
    turbo_dc_peer_feed_transport_data(probe.peer, rtp, sizeof(rtp));
  }
  assert(probe.callback_returned);
  assert(probe.callbacks == 1u); /* No later callback after destroy request. */
  sync_mutex_lock(&probe.mutex);
  assert(!probe.retired); /* An independent admitted lease still holds it. */
  sync_mutex_unlock(&probe.mutex);
  dc_peer_release(probe.peer);
  sync_mutex_lock(&probe.mutex);
  while (!probe.retired)
    assert(sync_cond_timedwait(&probe.changed, &probe.mutex,
                               UINT64_C(5000000000)) == 0);
  sync_mutex_unlock(&probe.mutex);
  /* Context destruction also waits for unlink/free after the observer fires. */
  turbo_dc_context_destroy(ctx);
  sync_cond_destroy(&probe.changed);
  sync_mutex_destroy(&probe.mutex);
}

typedef struct state_reentry_probe {
  turbo_dc_peer_t *peer;
  unsigned errors;
  unsigned failed;
  unsigned disconnecting;
  unsigned closed;
  unsigned connected;
  int close_from_error;
} state_reentry_probe;

static void observe_terminal_state(turbo_dc_peer_t *peer,
                                   turbo_dc_state_t old_state,
                                   turbo_dc_state_t new_state, void *opaque) {
  state_reentry_probe *probe = (state_reentry_probe *)opaque;
  (void)old_state;
  assert(probe != NULL && probe->peer == peer);
  assert(turbo_dc_peer_is_on_owner(peer));
  if (new_state == TURBO_DC_STATE_FAILED) ++probe->failed;
  if (new_state == TURBO_DC_STATE_DISCONNECTING) ++probe->disconnecting;
  if (new_state == TURBO_DC_STATE_CLOSED) ++probe->closed;
  if (new_state == TURBO_DC_STATE_CONNECTED) ++probe->connected;
}

static void close_from_terminal_error(turbo_dc_peer_t *peer, int code,
                                      const char *message, void *opaque) {
  state_reentry_probe *probe = (state_reentry_probe *)opaque;
  assert(probe != NULL && probe->peer == peer);
  assert(code == TURBO_DC_ERROR_DTLS_HANDSHAKE);
  assert(message != NULL);
  assert(turbo_dc_peer_is_on_owner(peer));
  assert(peer->state == TURBO_DC_STATE_FAILED);
  ++probe->errors;
  if (probe->close_from_error) turbo_dc_peer_close(peer);
}

static void fail_then_publish_connected(void *arg1, void *arg2) {
  state_reentry_probe *probe = (state_reentry_probe *)arg1;
  (void)arg2;
  assert(probe != NULL && probe->peer != NULL);
  assert(turbo_dc_peer_is_on_owner(probe->peer));
  dc_fail_peer(probe->peer, TURBO_DC_ERROR_DTLS_HANDSHAKE,
               "terminal state publication regression");
  dc_notify_state(probe->peer, TURBO_DC_STATE_CONNECTED);
}

static void test_terminal_state_publication(int close_from_error) {
  turbo_dc_config_t config = {0};
  state_reentry_probe probe = {0};
  turbo_dc_context_t *ctx;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  probe.close_from_error = close_from_error;
  turbo_dc_peer_on_state(probe.peer, observe_terminal_state);
  turbo_dc_peer_on_error(probe.peer, close_from_terminal_error);
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, fail_then_publish_connected,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);

  assert(probe.errors == 1u);
  assert(probe.connected == 0u);
  if (close_from_error) {
    assert(probe.failed == 0u);
    assert(probe.disconnecting == 1u);
    assert(probe.closed == 1u);
    assert(turbo_dc_peer_get_state(probe.peer) == TURBO_DC_STATE_CLOSED);
  } else {
    assert(probe.failed == 1u);
    assert(probe.disconnecting == 0u);
    assert(probe.closed == 0u);
    assert(turbo_dc_peer_get_state(probe.peer) == TURBO_DC_STATE_FAILED);
  }

  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

/* A native timer publishes a wake, not proof that the provider's monotonic
 * deadline has elapsed. In particular the released Windows timer uses a
 * relative TimerQueue due time while DTLS uses the QPC-based monotonic clock.
 * Drive only actual timer notifications; never force provider time forward. */
static void wait_for_retransmit_notification(turbo_dc_peer_t *peer,
                                             uint64_t limit_ms) {
  sync_mutex_lock(&peer->operation_mutex);
  while (!peer->dtls_retransmit_pending) {
    const uint64_t now = monotonic_ms();
    assert(now < limit_ms);
    assert(sync_cond_timedwait(&peer->operation_cond, &peer->operation_mutex,
                               (limit_ms - now) * UINT64_C(1000000)) == 0);
  }
  sync_mutex_unlock(&peer->operation_mutex);
}

static void retransmit_while_owner_busy(void *arg1, void *arg2) {
  handshake_owner_probe *probe = (handshake_owner_probe *)arg1;
  turbo_dc_peer_t *peer = probe->peer;
  unsigned sends;
  uint64_t deadline, next_deadline;
  (void)arg2;
  assert(turbo_dc_peer_is_on_owner(peer));
  assert(turbo_dc_peer_connect(peer) == 0);
  sends = probe->sends;
  assert(sends > 0u && peer->dtls.retransmit_timer != NULL);
  crypto_dtls_stream *stream = dtls_session_stream(peer);
  assert(stream != NULL);
  assert(crypto_dtls_stream_retransmit_deadline(stream, &deadline) == 0);

  /* The actual native timer must notify without waiting for this busy owner.
   * An early wake is consumed by the production pump, which must preserve
   * the deadline and arm another actual notification. Once the deadline is
   * due, the same pump must retransmit immediately. No retries after a due
   * wake fails and no test-side timer rearming. */
  const uint64_t limit_ms = deadline + UINT64_C(5000);
  for (;;) {
    wait_for_retransmit_notification(peer, limit_ms);
    const uint64_t now = monotonic_ms();
    dtls_poll_retransmit(peer);
    if (probe->sends > sends) {
      assert(monotonic_ms() >= deadline);
      break;
    }
    fprintf(stderr, "DTLS timer wake without retransmit: now=%llu deadline=%llu sends=%u\n",
            (unsigned long long)now, (unsigned long long)deadline, probe->sends);
    assert(now < deadline);
    assert(crypto_dtls_stream_retransmit_deadline(stream, &next_deadline) == 0);
    assert(next_deadline == deadline);
    assert(monotonic_ms() < limit_ms);
  }
  assert(crypto_dtls_stream_retransmit_deadline(stream, &next_deadline) == 0);
  assert(next_deadline > deadline);
  wait_for_retransmit_notification(peer, next_deadline + UINT64_C(5000));
  sends = probe->sends;
  peer->dtls.handshake_done = 1;
  dtls_poll_retransmit(peer); /* Completion stops the native timer on owner. */
  assert(probe->sends == sends);
  assert(!peer->dtls_retransmit_pending);
  dtls_session_cleanup(peer);
  assert(peer->dtls.retransmit_timer == NULL);
}

static void test_native_timer_does_not_wait_for_owner(void) {
  turbo_dc_config_t config = {0};
  handshake_owner_probe probe = {0};
  turbo_dc_context_t *ctx;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  assert(turbo_dc_peer_set_dtls_role(probe.peer, 0) == 0);
  assert(turbo_dc_peer_set_remote_fingerprint(
      probe.peer, "sha-256",
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:"
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA") == 0);
  assert(turbo_dc_peer_set_external_transport(
      probe.peer, &probe, observe_owner_send) == 0);
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, retransmit_while_owner_busy,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

typedef struct delayed_dtls_send {
  turbo_dc_transport_send_done_cb done;
  void *operation;
} delayed_dtls_send;

static int hold_dtls_terminal(void *user, const void *data, size_t size,
                              turbo_dc_transport_send_done_cb done, void *operation) {
  delayed_dtls_send *send = user;
  assert(data && size > 13u && !send->done);
  send->done = done;
  send->operation = operation;
  return 0;
}

static void ignore_raw_datagram(void *user, const void *data, size_t size) {
  (void)user;
  (void)data;
  (void)size;
}

static void test_dtls_terminal_survives_peer_destroy(void) {
  const turbo_dc_config_t config = {.transport = TURBO_DC_TRANSPORT_ICE, .disable_sctp = 1};
  turbo_dc_context_t *ctx = turbo_dc_context_create(&config);
  assert(ctx);
  turbo_dc_peer_t *peer = turbo_dc_peer_create(ctx, NULL, 0, NULL);
  assert(peer);
  assert(turbo_dc_peer_set_remote_fingerprint(peer, "sha-256",
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:"
      "AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA:AA") == 0);
  delayed_dtls_send send = {0};
  assert(turbo_dc_peer_set_external_transport_async(peer, &send, ignore_raw_datagram,
                                                   hold_dtls_terminal) == 0);
  assert(turbo_dc_peer_connect(peer) == 0);
  assert(send.done && send.operation);
  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(ctx);
  send.done(send.operation, -1);
}

static void get_listener_port(void *user, void *result) {
  turbo_dc_peer_t *peer = user;
  cnet_stream_endpoint endpoint = CNET_STREAM_ENDPOINT_INIT;
  const int status = peer->ctx->transport == TURBO_DC_TRANSPORT_TCP ?
      cnet_listener_local_endpoint(&peer->listener, &endpoint) :
      cnet_datagram_local_endpoint(&peer->datagram, &endpoint);
  assert(status == SALTS_OK);
  *(uint16_t *)result = endpoint.port;
}

/* Both endpoints have a real DTLS session, but the remote endpoint has
 * SCTP disabled. Start one genuine native association and observe the
 * library's INIT timeout counter rather than a synthetic timer callback. */
static void prepare_unanswered_sctp(void *user, void *unused) {
  turbo_dc_peer_t *peer = user;
  (void)unused;
  assert(turbo_dc_peer_is_on_owner(peer));
  assert(peer->dtls.handshake_done && !peer->sctp.socket);
  assert(sctp_session_init(peer) == 0);
  const struct sctp_rtoinfo rto = {
      .srto_assoc_id = SCTP_FUTURE_ASSOC,
      .srto_initial = 300u, .srto_min = 200u, .srto_max = 1000u
  };
  assert(usrsctp_setsockopt(peer->sctp.socket, IPPROTO_SCTP, SCTP_RTOINFO,
                           &rto, sizeof(rto)) == 0);
  /* Use the native association retry limit, not injected timer events.
   * Leave at least one retry for the existing real retransmission gate. */
  const struct sctp_initmsg init = {
      .sinit_max_attempts = 2u, .sinit_max_init_timeo = 600u
  };
  assert(usrsctp_setsockopt(peer->sctp.socket, IPPROTO_SCTP, SCTP_INITMSG,
                           &init, sizeof(init)) == 0);
}

static void start_unanswered_sctp(void *user, void *witness) {
  turbo_dc_peer_t *peer = user;
  atomic_uint *packets = witness;
  assert(turbo_dc_peer_is_on_owner(peer));
  assert(sctp_start_association(peer) == 0);
  /* connect() ran on this same owner and produced a native INIT. It must
   * publish the packet, not invoke DTLS transport code on the native stack. */
  assert(atomic_load_explicit(packets, memory_order_acquire) == 0u);
  sync_mutex_lock(&peer->operation_mutex);
  assert(peer->sctp.callback_count > 0u);
  sync_mutex_unlock(&peer->operation_mutex);
}

typedef struct {
  turbo_dc_peer_t *peer;
  atomic_uint packets;
} sctp_timer_output_probe_t;

/* Observe the initial native INIT and its retransmission after the real
 * UDP/DTLS handshake. Query the native socket during owner-side encrypted
 * output: neither connect() nor the timer may hold its native callback
 * stack waiting for this code. */
static void observe_sctp_timer_output(void *context, const void *data, size_t length) {
  sctp_timer_output_probe_t *probe = context;
  assert(turbo_dc_peer_is_on_owner(probe->peer));
  if (length < 13u || ((const uint8_t *)data)[0] != 23u) return;
  struct sctp_rtoinfo rto = {.srto_assoc_id = SCTP_FUTURE_ASSOC};
  socklen_t size = sizeof(rto);
  assert(usrsctp_getsockopt(probe->peer->sctp.socket, IPPROTO_SCTP, SCTP_RTOINFO,
                           &rto, &size) == 0);
  atomic_fetch_add_explicit(&probe->packets, 1u, memory_order_release);
}

static void install_sctp_timer_output_probe(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = arg1;
  assert(turbo_dc_peer_is_on_owner(peer));
  /* The direct transport remains owned and will be destroyed normally.
   * dc_submit_dtls uses an explicit external send when one is installed. */
  peer->external_transport = arg2;
  peer->external_transport_send = arg2 ? observe_sctp_timer_output : NULL;
}

typedef struct {
  atomic_int stop;
  atomic_uint passes;
} sctp_native_pump_probe_t;

static void pump_native_sctp_timers(void *context) {
  sctp_native_pump_probe_t *probe = context;
  while (!atomic_load_explicit(&probe->stop, memory_order_acquire)) {
    turbo_dc_handle_timers();
    atomic_fetch_add_explicit(&probe->passes, 1u, memory_order_release);
    sleep_ms(1);
  }
}

static void qualify_sctp_operation_clock(void *user, void *witness) {
  turbo_dc_peer_t *peer = user;
  turbo_dc_peer_t *sibling = turbo_dc_peer_create(peer->ctx, NULL, 0, NULL);
  assert(sibling && !sibling->sctp.socket);
  const enum {
    CLOCK_INPUT, CLOCK_SEND, CLOCK_STREAM_RESET, CLOCK_SOCKET_CREATE, CLOCK_SOCKET_CLOSE
  } operations[] = {
    CLOCK_INPUT, CLOCK_SEND, CLOCK_STREAM_RESET, CLOCK_SOCKET_CREATE, CLOCK_SOCKET_CLOSE
  };
  for (size_t i = 0; i < sizeof(operations) / sizeof(operations[0]); ++i) {
    if (operations[i] == CLOCK_SOCKET_CLOSE) {
      assert(sctp_session_init(sibling) == 0);
      assert(sctp_start_association(sibling) == 0);
    }
    prepare_unanswered_sctp(peer, NULL);
    start_unanswered_sctp(peer, witness);
    struct sctpstat before = {0}, after = {0};
    usrsctp_get_stat(&before);
    sleep_ms(450);

    /* No external pump runs here. Each operation must account for the
     * elapsed time owed to the outstanding native INIT timer. */
    switch (operations[i]) {
    case CLOCK_INPUT: {
      const uint8_t header[12] = {0};
      sctp_session_input(peer, header, sizeof(header));
      break;
    }
    case CLOCK_SEND: {
      const uint8_t byte = 1u;
      struct sctp_sendv_spa spa = {.sendv_flags = SCTP_SEND_SNDINFO_VALID};
      spa.sendv_sndinfo.snd_ppid = htonl(SCTP_PPID_BINARY);
      (void)sctp_send_message(peer, &byte, sizeof(byte), &spa);
      break;
    }
    case CLOCK_STREAM_RESET:
      (void)sctp_reset_channel_stream(peer, 0u);
      break;
    case CLOCK_SOCKET_CREATE:
      assert(sctp_session_init(sibling) == 0);
      break;
    case CLOCK_SOCKET_CLOSE: {
      void *identity = sibling->sctp.address;
      uint8_t wire[12] = {0};
      sctp_session_close(sibling);
      assert(!sibling->sctp.socket && !sibling->sctp.address);
      assert(!sibling->sctp.callback_count);
      assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);
      break;
    }
    }

    usrsctp_get_stat(&after);
    assert(after.sctps_timoinit == before.sctps_timoinit + 1u);
    /* Retire before owner progress can deliver any queued test packets. */
    sctp_session_close(peer);
    if (operations[i] == CLOCK_SOCKET_CREATE)
      sctp_session_close(sibling);
  }
  turbo_dc_peer_destroy(sibling);
}

static void qualify_sctp_timer_progress(turbo_dc_peer_t *client) {
  struct sctpstat before = {0}, observed = {0};
  sctp_timer_output_probe_t probe = {.peer = client};
  atomic_init(&probe.packets, 0u);
  assert(dc_peer_post_owner_sync(client, install_sctp_timer_output_probe,
                                  client, &probe) == SALTS_OK);
  assert(dc_peer_post_owner_sync(client, qualify_sctp_operation_clock,
                                  client, &probe.packets) == SALTS_OK);
  assert(dc_peer_post_owner_sync(client, prepare_unanswered_sctp,
                                  client, NULL) == SALTS_OK);
  /* Prepare before the idle interval so socket creation does not advance
   * the clock immediately before native Connect. */
  turbo_dc_handle_timers();
  sleep_ms(450);
  assert(dc_peer_post_owner_sync(client, start_unanswered_sctp,
                                  client, &probe.packets) == SALTS_OK);
  const uint64_t started = monotonic_ms();
  usrsctp_get_stat(&before);
  const uint64_t initial_deadline = started + 3000u;
  while (!atomic_load_explicit(&probe.packets, memory_order_acquire) &&
         monotonic_ms() < initial_deadline) sleep_ms(1);
  const unsigned initial_packets = atomic_load_explicit(&probe.packets, memory_order_acquire);
  assert(initial_packets > 0u);

  /* The first pump must not charge the earlier 450 ms idle interval to
   * this new association. Repeated calls must not multiply elapsed time
   * either; a second initialized context already exists in this test. */
  do {
    turbo_dc_handle_timers();
    turbo_dc_handle_timers();
    sleep_ms(1);
  } while (monotonic_ms() - started < 50u);
  usrsctp_get_stat(&observed);
  assert(observed.sctps_timoinit == before.sctps_timoinit);

  const uint64_t deadline = started + 3000u;
  do {
    turbo_dc_handle_timers();
    usrsctp_get_stat(&observed);
    if (observed.sctps_timoinit != before.sctps_timoinit &&
        atomic_load_explicit(&probe.packets, memory_order_acquire) > initial_packets) break;
    sleep_ms(2);
  } while (monotonic_ms() < deadline);
  assert(observed.sctps_timoinit > before.sctps_timoinit);
  assert(monotonic_ms() - started >= 200u);
  assert(dc_peer_post_owner_sync(client, install_sctp_timer_output_probe,
                                  client, NULL) == SALTS_OK);
  assert(atomic_load_explicit(&probe.packets, memory_order_acquire) > initial_packets);

  /* Allow real T1-init retries to exhaust on a concurrent external timer
   * driver. The owner must retire the socket on the natural CANT_STR_ASSOC
   * notification, with no test-side notification injection. */
  void *identity = client->sctp.address;
  assert(identity);
  sctp_native_pump_probe_t pump;
  atomic_init(&pump.stop, 0);
  atomic_init(&pump.passes, 0u);
  sync_thread_t timer_thread;
  assert(sync_thread_create(&timer_thread, pump_native_sctp_timers, &pump) == 0);
  const uint64_t failure_deadline = monotonic_ms() + 6000u;
  turbo_dc_state_t state;
  do {
    state = turbo_dc_peer_get_state(client);
    if (state == TURBO_DC_STATE_FAILED) break;
    sleep_ms(2);
  } while (monotonic_ms() < failure_deadline);
  assert(state == TURBO_DC_STATE_FAILED);
  assert(turbo_dc_peer_get_error(client).code == TURBO_DC_ERROR_SCTP_CONNECT);
  assert(!client->sctp.socket && !client->sctp.address);
  uint8_t wire[12] = {0};
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);

  /* The timer producer remains live while the actual peer/context-owned
   * native resources are destroyed, and continues after peer reclamation. */
  assert(atomic_load_explicit(&pump.passes, memory_order_acquire) > 0u);
  turbo_dc_peer_destroy(client);
  const unsigned after_destroy = atomic_load_explicit(&pump.passes, memory_order_acquire);
  const uint64_t drain_deadline = monotonic_ms() + 3000u;
  while (atomic_load_explicit(&pump.passes, memory_order_acquire) == after_destroy &&
         monotonic_ms() < drain_deadline) sleep_ms(1);
  assert(atomic_load_explicit(&pump.passes, memory_order_acquire) > after_destroy);
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);
  atomic_store_explicit(&pump.stop, 1, memory_order_release);
  assert(sync_thread_join(&timer_thread) == 0);
  sync_thread_destroy(&timer_thread);
}

static void test_direct_dtls(turbo_dc_transport_t transport) {
  const turbo_dc_config_t client_config = {.transport = transport, .disable_sctp = 1};
  const turbo_dc_config_t server_config = {.transport = transport, .disable_sctp = 1, .is_server = 1};
  turbo_dc_context_t *client_context = turbo_dc_context_create(&client_config);
  turbo_dc_context_t *server_context = turbo_dc_context_create(&server_config);
  assert(client_context && server_context);
  turbo_dc_peer_t *server = turbo_dc_peer_create(server_context, "127.0.0.1", 0, NULL);
  assert(server);
  const int server_rc = turbo_dc_peer_connect(server);
  if (server_rc != 0) {
    const turbo_dc_error_t error = turbo_dc_peer_get_error(server);
    fprintf(stderr, "Direct DTLS %s listener failed: %d (%s): %s\n",
            transport == TURBO_DC_TRANSPORT_TCP ? "TCP" : "UDP",
            (int)error.code, error.message,
            error.detail ? error.detail : "");
  }
  assert(server_rc == 0);
  uint16_t port = 0;
  assert(dc_peer_post_owner_sync(server, get_listener_port, server, &port) == SALTS_OK && port);
  turbo_dc_peer_t *client = turbo_dc_peer_create(client_context, "127.0.0.1", port, NULL);
  assert(client);
  char hash[16], digest[128];
  assert(turbo_dc_context_get_local_fingerprint(server_context, hash, sizeof(hash), digest, sizeof(digest)) == 0);
  assert(turbo_dc_peer_set_remote_fingerprint(client, hash, digest) == 0);
  assert(turbo_dc_context_get_local_fingerprint(client_context, hash, sizeof(hash), digest, sizeof(digest)) == 0);
  assert(turbo_dc_peer_set_remote_fingerprint(server, hash, digest) == 0);
  assert(turbo_dc_peer_connect(client) == 0);
  for (unsigned i = 0; i < 1500; ++i) {
    const turbo_dc_state_t a = turbo_dc_peer_get_state(client);
    const turbo_dc_state_t b = turbo_dc_peer_get_state(server);
    assert(a != TURBO_DC_STATE_FAILED && b != TURBO_DC_STATE_FAILED);
    if (a == TURBO_DC_STATE_CONNECTED && b == TURBO_DC_STATE_CONNECTED) break;
    sleep_ms(2);
  }
  srtp_keying_material_t client_material = {0}, server_material = {0};
  const uint16_t profile = turbo_dc_peer_get_srtp_keys(client, &client_material);
  assert(profile && turbo_dc_peer_get_srtp_keys(server, &server_material) == profile);
  assert(memcmp(&client_material, &server_material, sizeof(client_material)) == 0);
  /* UDP qualification also destroys the client while its native timer
   * driver is still running; context destruction handles the other peers. */
  if (transport == TURBO_DC_TRANSPORT_UDP)
    qualify_sctp_timer_progress(client);
  turbo_dc_context_destroy(client_context);
  turbo_dc_context_destroy(server_context);
}

#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
static unsigned g_channel_send_calls;
static uint16_t g_channel_send_sid;
static uint32_t g_channel_send_ppid;
static size_t g_channel_send_length;
static uint8_t g_channel_send_first_byte;
static uint16_t g_channel_send_snd_flags;
static unsigned int g_channel_sendv_flags;
static uint16_t g_channel_send_pr_policy;
static uint32_t g_channel_send_pr_value;

ssize_t turbo_media_test_channel_sendv(
    struct socket *socket, const void *data, size_t length,
    struct sockaddr *address, int address_count, void *info,
    socklen_t info_length, unsigned int info_type, int flags) {
  const struct sctp_sendv_spa *spa = (const struct sctp_sendv_spa *)info;
  assert(socket != NULL && data != NULL && length > 0u);
  assert(address == NULL && address_count == 0);
  assert(spa != NULL && info_length == sizeof(*spa));
  assert(info_type == SCTP_SENDV_SPA && flags == 0);
  assert((spa->sendv_flags & SCTP_SEND_SNDINFO_VALID) != 0);
  ++g_channel_send_calls;
  g_channel_send_sid = spa->sendv_sndinfo.snd_sid;
  g_channel_send_ppid = ntohl(spa->sendv_sndinfo.snd_ppid);
  g_channel_send_length = length;
  g_channel_send_first_byte = ((const uint8_t *)data)[0];
  g_channel_send_snd_flags = spa->sendv_sndinfo.snd_flags;
  g_channel_sendv_flags = spa->sendv_flags;
  g_channel_send_pr_policy = spa->sendv_prinfo.pr_policy;
  g_channel_send_pr_value = spa->sendv_prinfo.pr_value;
  return (ssize_t)length;
}
#endif

#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
static unsigned g_dcep_ack_admissions;
static unsigned g_dcep_send_calls;
static uint16_t g_dcep_send_sid;
static size_t g_dcep_send_length;
static uint8_t g_dcep_send_bytes[DCEP_MAX_PACKET_SIZE];

ssize_t turbo_media_test_dcep_sendv(
    struct socket *socket, const void *data, size_t length,
    struct sockaddr *address, int address_count, void *info,
    socklen_t info_length, unsigned int info_type, int flags) {
  const struct sctp_sendv_spa *spa = (const struct sctp_sendv_spa *)info;
  assert(socket != NULL);
  assert(data != NULL && length > 0u && length <= sizeof(g_dcep_send_bytes));
  assert(address == NULL && address_count == 0);
  assert(spa != NULL && info_length == sizeof(*spa));
  assert(info_type == SCTP_SENDV_SPA && flags == 0);
  assert((spa->sendv_flags & SCTP_SEND_SNDINFO_VALID) != 0);
  assert(ntohl(spa->sendv_sndinfo.snd_ppid) == SCTP_PPID_DCEP);
  ++g_dcep_send_calls;
  g_dcep_send_sid = spa->sendv_sndinfo.snd_sid;
  g_dcep_send_length = length;
  memcpy(g_dcep_send_bytes, data, length);
  if (length == 1u && ((const uint8_t *)data)[0] == DCEP_DATA_CHANNEL_ACK)
    ++g_dcep_ack_admissions;
  return (ssize_t)length;
}
#endif

typedef struct channel_lease_probe {
  sync_mutex_t mutex;
  sync_cond_t changed;
  turbo_dc_peer_t *peer;
  turbo_dc_channel_t *channel;
  uint16_t sid;
  unsigned channels;
  unsigned opens;
  unsigned closes;
  unsigned messages;
  size_t last_length;
  int last_binary;
  uint8_t last_byte;
  uint8_t last_data[8];
  int entered;
  int release;
  int read_after_close;
} channel_lease_probe;

static void receive_test_fragment(
    channel_lease_probe *probe, uint16_t stream_id, uint16_t stream_sequence,
    sctp_assoc_t association_id, uint32_t ppid, uint16_t receive_flags,
    int callback_flags, const uint8_t *bytes, size_t length) {
  union sctp_sockstore address;
  struct sctp_rcvinfo info;
  void *packet = malloc(length);
  assert(packet != NULL);
  memcpy(packet, bytes, length);
  memset(&address, 0, sizeof(address));
  memset(&info, 0, sizeof(info));
  info.rcv_sid = stream_id;
  info.rcv_ssn = stream_sequence;
  info.rcv_flags = receive_flags;
  info.rcv_ppid = htonl(ppid);
  info.rcv_assoc_id = association_id;
  assert(sctp_inbound_packet_cb(NULL, address, packet, length, info,
                                callback_flags, probe->peer->sctp.address) == 1);
}

static void receive_test_packet(channel_lease_probe *probe, uint32_t ppid,
                                 const uint8_t *bytes, size_t length) {
  receive_test_fragment(probe, probe->sid, 0u, 0u, ppid, 0u, MSG_EOR,
                        bytes, length);
}

static void channel_open_probe(turbo_dc_channel_t *channel, void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  (void)channel;
  ++probe->opens;
}

static void channel_close_probe(turbo_dc_channel_t *channel, void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  ++probe->closes;
  assert(strcmp(turbo_dc_channel_get_label(channel), "x") == 0);
  /* Closing from on_close must not issue another reset/callback/free. */
  turbo_dc_channel_close(channel);
}

static void close_during_dcep(turbo_dc_peer_t *peer,
                               turbo_dc_channel_t *channel, void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  ++probe->channels;
  turbo_dc_channel_set_user_data(channel, probe);
  turbo_dc_channel_on_open(channel, channel_open_probe);
  turbo_dc_channel_on_close(channel, channel_close_probe);
  turbo_dc_channel_close(channel);
  assert(strcmp(channel->label, "x") == 0);
  sync_mutex_lock(&peer->operation_mutex);
  assert(peer_get_channel(peer, channel->id) == NULL);
  assert(roaring_bitmap_contains(peer->channel_ids, channel->id));
  sync_mutex_unlock(&peer->operation_mutex);
}

static void dcep_close_owner_task(void *arg1, void *arg2) {
  static const uint8_t open[] = {
    DCEP_DATA_CHANNEL_OPEN, DCEP_CHANNEL_RELIABLE_ORDERED,
    0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 'x'
  };
  (void)arg2;
  channel_lease_probe *probe = arg1;
  receive_test_packet(probe, SCTP_PPID_DCEP, open, sizeof(open));
  assert(probe->channels == 0u);
  sctp_owner_drain_callbacks(probe->peer);
}

static void test_dcep_reentrant_close_keeps_channel_until_return(void) {
  turbo_dc_config_t config = {0};
  channel_lease_probe probe = {0};
  turbo_dc_context_t *ctx;
  config.is_server = 1;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  turbo_dc_peer_on_channel(probe.peer, close_during_dcep);
  assert(dc_peer_acquire(probe.peer) == 0);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  g_dcep_ack_admissions = 0u;
#endif
  assert(dc_peer_post_owner_sync(probe.peer, dcep_close_owner_task,
                                 &probe, NULL) == SALTS_OK);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  assert(g_dcep_ack_admissions == 1u);
#endif
  assert(probe.channels == 1u && probe.opens == 0u && probe.closes == 1u);
  sync_mutex_lock(&probe.peer->operation_mutex);
  assert(peer_get_channel(probe.peer, probe.sid) == NULL);
  assert(!roaring_bitmap_contains(probe.peer->channel_ids, probe.sid));
  sync_mutex_unlock(&probe.peer->operation_mutex);
  dc_peer_release(probe.peer);
  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

typedef struct dcep_policy_probe {
  unsigned channels;
  uint16_t stream_ids[2];
  turbo_dc_channel_config_t configs[2];
} dcep_policy_probe;

static size_t make_dcep_open(uint8_t *packet, size_t capacity,
                             uint8_t channel_type, uint32_t reliability,
                             uint8_t label) {
  assert(packet != NULL && capacity >= 13u);
  memset(packet, 0, 13u);
  packet[0] = DCEP_DATA_CHANNEL_OPEN;
  packet[1] = channel_type;
  put_be32(packet + 4u, reliability);
  put_be16(packet + 8u, 1u);
  packet[12] = label;
  return 13u;
}

static void observe_dcep_policy(turbo_dc_peer_t *peer,
                                turbo_dc_channel_t *channel, void *opaque) {
  dcep_policy_probe *probe = (dcep_policy_probe *)opaque;
  unsigned index;
  assert(peer != NULL && channel != NULL && probe != NULL);
  assert(turbo_dc_peer_is_on_owner(peer));
  index = probe->channels;
  assert(index < 2u);
  probe->stream_ids[index] = channel->id;
  probe->configs[index] = channel->config;
  ++probe->channels;
  /* A peer-created channel is already open. Reentrant Open is idempotent and
   * must not emit a second DCEP OPEN on the remote role's SID. */
  assert(turbo_dc_channel_open(channel) == 0);
  turbo_dc_channel_close(channel);
}

static void set_peer_connected_on_owner(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = (turbo_dc_peer_t *)arg1;
  (void)arg2;
  assert(peer != NULL);
  peer->state = TURBO_DC_STATE_CONNECTED;
}

typedef struct dcep_receive_command {
  channel_lease_probe *lease;
  uint16_t stream_id;
  const uint8_t *packet;
  size_t length;
} dcep_receive_command;

static void receive_dcep_message_on_owner(void *arg1, void *arg2) {
  dcep_receive_command *command = (dcep_receive_command *)arg1;
  (void)arg2;
  assert(command != NULL);
  receive_test_fragment(command->lease, command->stream_id, 0u, 0u,
                        SCTP_PPID_DCEP, 0u, MSG_EOR,
                        command->packet, command->length);
  sctp_owner_drain_callbacks(command->lease->peer);
}

static void deliver_dcep_message(channel_lease_probe *lease,
                                 uint16_t stream_id,
                                 const uint8_t *packet, size_t length) {
  dcep_receive_command command = {lease, stream_id, packet, length};
  assert(lease != NULL && lease->peer != NULL);
  assert(dc_peer_acquire(lease->peer) == 0);
  assert(dc_peer_post_owner_sync(lease->peer, receive_dcep_message_on_owner,
                                 &command, NULL) == SALTS_OK);
  dc_peer_release(lease->peer);
}

static void deliver_dcep_open(channel_lease_probe *lease, uint16_t stream_id,
                              const uint8_t *packet, size_t length) {
  deliver_dcep_message(lease, stream_id, packet, length);
}

static void test_incoming_dcep_uses_full_reliability_parameter(void) {
  turbo_dc_config_t config = {0};
  channel_lease_probe lease = {0};
  dcep_policy_probe policy = {0};
  turbo_dc_context_t *ctx;
  uint8_t packet[16];
  size_t length;
  unsigned sends;

  /* Local DTLS server receives even SIDs from the remote DTLS client. */
  config.is_server = 1;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  lease.peer = turbo_dc_peer_create(ctx, NULL, 0u, &policy);
  assert(lease.peer != NULL);
  turbo_dc_peer_on_channel(lease.peer, observe_dcep_policy);
  assert(dc_peer_post_owner_sync(lease.peer, set_peer_connected_on_owner,
                                 lease.peer, NULL) == SALTS_OK);

#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  g_dcep_ack_admissions = 0u;
  g_dcep_send_calls = 0u;
#endif
  length = make_dcep_open(packet, sizeof(packet), DCEP_CHANNEL_REXMIT,
                          70000u, 'r');
  deliver_dcep_open(&lease, 0u, packet, length);
  assert(policy.channels == 1u);
  assert(policy.stream_ids[0] == 0u);
  assert(policy.configs[0].ordered);
  assert(policy.configs[0].max_retransmits == 70000);
  assert(policy.configs[0].max_lifetime_ms == 0);

  length = make_dcep_open(packet, sizeof(packet),
                          DCEP_CHANNEL_RELIABLE_UNORDERED |
                              DCEP_CHANNEL_TIMED,
                          70001u, 't');
  deliver_dcep_open(&lease, 2u, packet, length);
  assert(policy.channels == 2u);
  assert(policy.stream_ids[1] == 2u);
  assert(!policy.configs[1].ordered);
  assert(policy.configs[1].max_retransmits == 0);
  assert(policy.configs[1].max_lifetime_ms == 70001);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  assert(g_dcep_ack_admissions == 2u);
  assert(g_dcep_send_calls == 2u);
  assert(g_dcep_send_sid == 2u);
#endif

  /* Wrong DTLS-role parity, trailing bytes, and a value the public signed-int
   * config cannot represent are rejected before ACK or publication. */
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  sends = g_dcep_send_calls;
#else
  sends = 0u;
#endif
  length = make_dcep_open(packet, sizeof(packet), DCEP_CHANNEL_REXMIT,
                          3u, 'p');
  deliver_dcep_open(&lease, 1u, packet, length);
  packet[length] = 0u;
  deliver_dcep_open(&lease, 4u, packet, length + 1u);
  length = make_dcep_open(packet, sizeof(packet), DCEP_CHANNEL_REXMIT,
                          UINT32_C(0x80000000), 'o');
  deliver_dcep_open(&lease, 4u, packet, length);
  length = make_dcep_open(packet, sizeof(packet),
                          DCEP_CHANNEL_RELIABLE_ORDERED, 0u, 0xc0u);
  put_be16(packet + 8u, 2u);
  packet[13] = 0xafu; /* Overlong UTF-8 form. */
  deliver_dcep_open(&lease, 4u, packet, length + 1u);
  assert(policy.channels == 2u);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  assert(g_dcep_send_calls == sends);
#else
  (void)sends;
#endif

  turbo_dc_peer_destroy(lease.peer);
  turbo_dc_context_destroy(ctx);
}

static void open_channel_on_owner(void *arg1, void *arg2);

typedef struct webrtc_receive_command {
  channel_lease_probe *probe;
  uint16_t stream_id;
  uint16_t stream_sequence;
  sctp_assoc_t association_id;
  uint32_t ppid;
  uint16_t receive_flags;
  int callback_flags;
  const uint8_t *bytes;
  size_t length;
} webrtc_receive_command;

static void observe_webrtc_message(turbo_dc_channel_t *channel,
                                   const void *data, size_t length,
                                   int binary, void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  assert(channel == probe->channel);
  ++probe->messages;
  probe->last_length = length;
  probe->last_binary = binary;
  probe->last_byte = length ? ((const uint8_t *)data)[0] : 0u;
  memset(probe->last_data, 0, sizeof(probe->last_data));
  if (length != 0u) {
    size_t copied = length < sizeof(probe->last_data) ?
        length : sizeof(probe->last_data);
    memcpy(probe->last_data, data, copied);
  }
}

static void receive_webrtc_message_on_owner(void *arg1, void *arg2) {
  webrtc_receive_command *command = (webrtc_receive_command *)arg1;
  (void)arg2;
  receive_test_fragment(
      command->probe, command->stream_id, command->stream_sequence,
      command->association_id, command->ppid, command->receive_flags,
      command->callback_flags, command->bytes, command->length);
  sctp_owner_drain_callbacks(command->probe->peer);
}

static void deliver_webrtc_fragment(
    channel_lease_probe *probe, uint16_t stream_id, uint16_t stream_sequence,
    sctp_assoc_t association_id, uint32_t ppid, uint16_t receive_flags,
    int callback_flags, const uint8_t *bytes, size_t length) {
  webrtc_receive_command command;
  memset(&command, 0, sizeof(command));
  command.probe = probe;
  command.stream_id = stream_id;
  command.stream_sequence = stream_sequence;
  command.association_id = association_id;
  command.ppid = ppid;
  command.receive_flags = receive_flags;
  command.callback_flags = callback_flags;
  command.bytes = bytes;
  command.length = length;
  assert(dc_peer_acquire(probe->peer) == 0);
  assert(dc_peer_post_owner_sync(probe->peer,
                                 receive_webrtc_message_on_owner,
                                 &command, NULL) == SALTS_OK);
  dc_peer_release(probe->peer);
}

static void deliver_webrtc_message(channel_lease_probe *probe, uint32_t ppid,
                                   const uint8_t *bytes, size_t length) {
  deliver_webrtc_fragment(probe, probe->sid, 0u, 0u, ppid, 0u, MSG_EOR,
                           bytes, length);
}

static void test_webrtc_empty_ppid_framing(void) {
  static const uint8_t zero[] = {0u};
  static const uint8_t malformed[] = {1u};
  static const uint8_t text[] = {'x'};
  turbo_dc_config_t config = {0};
  channel_lease_probe probe = {0};
  turbo_dc_context_t *ctx;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  probe.channel = turbo_dc_channel_create(probe.peer, "webrtc-ppid", NULL);
  assert(probe.channel != NULL);
  probe.sid = turbo_dc_channel_get_id(probe.channel);
  turbo_dc_channel_set_user_data(probe.channel, &probe);
  turbo_dc_channel_on_message(probe.channel, observe_webrtc_message);
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  assert(turbo_dc_channel_is_open(probe.channel));

#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
  g_channel_send_calls = 0u;
  assert(turbo_dc_channel_send(probe.channel, zero, 0u, 0) == 0);
  assert(g_channel_send_calls == 1u);
  assert(g_channel_send_sid == probe.sid);
  assert(g_channel_send_ppid == SCTP_PPID_STRING_EMPTY);
  assert(g_channel_send_length == 1u && g_channel_send_first_byte == 0u);

  assert(turbo_dc_channel_send(probe.channel, zero, 0u, 1) == 0);
  assert(g_channel_send_calls == 2u);
  assert(g_channel_send_ppid == SCTP_PPID_BINARY_EMPTY);
  assert(g_channel_send_length == 1u && g_channel_send_first_byte == 0u);

  assert(turbo_dc_channel_send(probe.channel, text, sizeof(text), 0) == 0);
  assert(g_channel_send_calls == 3u);
  assert(g_channel_send_ppid == SCTP_PPID_STRING);
  assert(g_channel_send_length == 1u && g_channel_send_first_byte == 'x');
#endif

  deliver_webrtc_message(&probe, SCTP_PPID_STRING_EMPTY, zero, sizeof(zero));
  assert(probe.messages == 1u && probe.last_length == 0u &&
         probe.last_binary == 0);
  deliver_webrtc_message(&probe, SCTP_PPID_BINARY_EMPTY, zero, sizeof(zero));
  assert(probe.messages == 2u && probe.last_length == 0u &&
         probe.last_binary == 1);
  deliver_webrtc_message(&probe, SCTP_PPID_STRING, text, sizeof(text));
  assert(probe.messages == 3u && probe.last_length == 1u &&
         probe.last_binary == 0 && probe.last_byte == 'x');

  deliver_webrtc_message(&probe, SCTP_PPID_STRING_EMPTY,
                          malformed, sizeof(malformed));
  assert(probe.messages == 3u);
  assert(turbo_dc_peer_get_error(probe.peer).code ==
         TURBO_DC_ERROR_SCTP_RECEIVE);
  deliver_webrtc_message(&probe, 52u, zero, sizeof(zero));
  assert(probe.messages == 3u);
  assert(turbo_dc_peer_get_error(probe.peer).code ==
         TURBO_DC_ERROR_SCTP_RECEIVE);

  turbo_dc_channel_close(probe.channel);
  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}


typedef struct sctp_notification_command {
  turbo_dc_peer_t *peer;
  const void *bytes;
  size_t length;
} sctp_notification_command;

static void receive_sctp_notification_on_owner(void *arg1, void *arg2) {
  sctp_notification_command *command = (sctp_notification_command *)arg1;
  union sctp_sockstore address;
  struct sctp_rcvinfo info;
  void *packet = malloc(command->length);
  (void)arg2;
  assert(packet != NULL);
  memcpy(packet, command->bytes, command->length);
  memset(&address, 0, sizeof(address));
  memset(&info, 0, sizeof(info));
  assert(sctp_inbound_packet_cb(NULL, address, packet, command->length, info,
                                MSG_NOTIFICATION, command->peer->sctp.address) == 1);
  sctp_owner_drain_callbacks(command->peer);
}

static void deliver_sctp_notification(turbo_dc_peer_t *peer,
                                      const void *bytes, size_t length) {
  sctp_notification_command command = {peer, bytes, length};
  assert(dc_peer_acquire(peer) == 0);
  assert(dc_peer_post_owner_sync(peer, receive_sctp_notification_on_owner,
                                 &command, NULL) == SALTS_OK);
  dc_peer_release(peer);
}

static void abort_partial_delivery(turbo_dc_peer_t *peer,
                                   sctp_assoc_t association_id,
                                   uint16_t stream_id,
                                   uint16_t stream_sequence) {
  struct sctp_pdapi_event event;
  memset(&event, 0, sizeof(event));
  event.pdapi_type = SCTP_PARTIAL_DELIVERY_EVENT;
  event.pdapi_length = sizeof(event);
  event.pdapi_indication = SCTP_PARTIAL_DELIVERY_ABORTED;
  event.pdapi_stream = stream_id;
  event.pdapi_seq = stream_sequence;
  event.pdapi_assoc_id = association_id;
  deliver_sctp_notification(peer, &event, sizeof(event));
}

static void reset_streams(turbo_dc_peer_t *peer,
                          sctp_assoc_t association_id, uint16_t flags,
                          const uint16_t *stream_ids, size_t count) {
  uint8_t bytes[sizeof(struct sctp_stream_reset_event) +
                2u * sizeof(uint16_t)];
  struct sctp_stream_reset_event event;
  size_t length = sizeof(event) + count * sizeof(uint16_t);
  assert(count <= 2u && (count == 0u || stream_ids != NULL));
  memset(&event, 0, sizeof(event));
  event.strreset_type = SCTP_STREAM_RESET_EVENT;
  event.strreset_flags = flags;
  event.strreset_length = (uint32_t)length;
  event.strreset_assoc_id = association_id;
  memcpy(bytes, &event, sizeof(event));
  if (count > 0u)
    memcpy(bytes + sizeof(event), stream_ids, count * sizeof(uint16_t));
  deliver_sctp_notification(peer, bytes, length);
}

static void test_sctp_partial_delivery_reassembly(void) {
  static const uint8_t first[] = {'a', 'b'};
  static const uint8_t last[] = {'c', 'd'};
  static const uint8_t one[] = {'x'};
  static const uint8_t two[] = {'y'};
  static const uint8_t valid[] = {'v'};
  const sctp_assoc_t association_id = 77u;
  turbo_dc_config_t config = {0};
  channel_lease_probe probe = {0};
  turbo_dc_context_t *ctx;
  uint8_t *limit;
  unsigned i;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  probe.channel = turbo_dc_channel_create(probe.peer, "fragmented", NULL);
  assert(probe.channel != NULL);
  probe.sid = turbo_dc_channel_get_id(probe.channel);
  turbo_dc_channel_set_user_data(probe.channel, &probe);
  turbo_dc_channel_on_message(probe.channel, observe_webrtc_message);
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  assert(turbo_dc_channel_is_open(probe.channel));

  deliver_webrtc_fragment(&probe, probe.sid, 11u, association_id,
                           SCTP_PPID_STRING, 0u, 0, first, sizeof(first));
  assert(probe.messages == 0u);
  deliver_webrtc_fragment(&probe, probe.sid, 11u, association_id,
                           SCTP_PPID_STRING, 0u, MSG_EOR, last, sizeof(last));
  assert(probe.messages == 1u && probe.last_length == 4u);
  assert(memcmp(probe.last_data, "abcd", 4u) == 0);

  /* PPID and other record identity are immutable until EOR. A mismatch drops
   * the partial record and cannot contaminate the next complete message. */
  deliver_webrtc_fragment(&probe, probe.sid, 12u, association_id,
                           SCTP_PPID_STRING, 0u, 0, one, sizeof(one));
  deliver_webrtc_fragment(&probe, probe.sid, 12u, association_id,
                           SCTP_PPID_BINARY, 0u, MSG_EOR, two, sizeof(two));
  assert(probe.messages == 1u);
  assert(turbo_dc_peer_get_error(probe.peer).code ==
         TURBO_DC_ERROR_SCTP_RECEIVE);
  deliver_webrtc_fragment(&probe, probe.sid, 12u, association_id,
                           SCTP_PPID_STRING, 0u, MSG_EOR,
                           valid, sizeof(valid));
  assert(probe.messages == 2u && probe.last_byte == 'v');

  deliver_webrtc_fragment(&probe, probe.sid, 13u, association_id,
                           SCTP_PPID_STRING, 0u, 0, one, sizeof(one));
  abort_partial_delivery(probe.peer, association_id, probe.sid, 13u);
  deliver_webrtc_fragment(&probe, probe.sid, 13u, association_id,
                           SCTP_PPID_STRING, 0u, MSG_EOR, two, sizeof(two));
  assert(probe.messages == 3u && probe.last_length == 1u &&
         probe.last_byte == 'y');

  limit = (uint8_t *)malloc(SCTP_REASSEMBLY_MESSAGE_MAX);
  assert(limit != NULL);
  memset(limit, 'z', SCTP_REASSEMBLY_MESSAGE_MAX);
  deliver_webrtc_fragment(&probe, probe.sid, 15u, association_id,
                           SCTP_PPID_STRING, 0u, 0, limit,
                           SCTP_REASSEMBLY_MESSAGE_MAX / 2u);
  deliver_webrtc_fragment(&probe, probe.sid, 15u, association_id,
                           SCTP_PPID_STRING, 0u, MSG_EOR,
                           limit + SCTP_REASSEMBLY_MESSAGE_MAX / 2u,
                           SCTP_REASSEMBLY_MESSAGE_MAX / 2u);
  assert(probe.messages == 4u &&
         probe.last_length == SCTP_REASSEMBLY_MESSAGE_MAX &&
         probe.last_byte == 'z');

  deliver_webrtc_fragment(&probe, probe.sid, 16u, association_id,
                           SCTP_PPID_STRING, 0u, 0, limit,
                           SCTP_REASSEMBLY_MESSAGE_MAX);
  deliver_webrtc_fragment(&probe, probe.sid, 16u, association_id,
                           SCTP_PPID_STRING, 0u, MSG_EOR, one, sizeof(one));
  free(limit);
  assert(probe.messages == 4u);
  assert(turbo_dc_peer_get_error(probe.peer).code ==
         TURBO_DC_ERROR_SCTP_RECEIVE);

  /* Fill every bounded slot. The ninth record is rejected, and Peer teardown
   * must release all eight retained 24 KiB buffers (covered again by ASan). */
  for (i = 0u; i < SCTP_REASSEMBLY_SLOTS; ++i) {
    deliver_webrtc_fragment(&probe, (uint16_t)(100u + i), (uint16_t)i,
                             association_id, SCTP_PPID_STRING, 0u, 0,
                             one, sizeof(one));
  }
  deliver_webrtc_fragment(&probe, 200u, 200u, association_id,
                           SCTP_PPID_STRING, 0u, 0, one, sizeof(one));
  assert(turbo_dc_peer_get_error(probe.peer).code ==
         TURBO_DC_ERROR_SCTP_RECEIVE);
  assert(turbo_dc_peer_get_state(probe.peer) == TURBO_DC_STATE_FAILED);

  turbo_dc_channel_close(probe.channel);
  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

static void stream_reset_close_probe(turbo_dc_channel_t *channel,
                                     void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  assert(turbo_dc_peer_is_on_owner(probe->peer));
  assert(channel != NULL && channel->closing && !channel->is_open);
  ++probe->closes;
  /* A reentrant application close is idempotent while the SCTP callback
   * keeps the retired Channel allocation leased. */
  turbo_dc_channel_close(channel);
}

static void test_incoming_stream_reset_closes_channels(void) {
  static const uint8_t partial[] = {'p'};
  const sctp_assoc_t association_id = 91u;
  turbo_dc_config_t config = {0};
  channel_lease_probe probe = {0};
  turbo_dc_context_t *ctx;
  turbo_dc_channel_t *first;
  turbo_dc_channel_t *second;
  uint16_t first_id;
  uint16_t second_id;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  first = turbo_dc_channel_create(probe.peer, "reset-first", NULL);
  second = turbo_dc_channel_create(probe.peer, "reset-second", NULL);
  assert(first != NULL && second != NULL);
  first_id = turbo_dc_channel_get_id(first);
  second_id = turbo_dc_channel_get_id(second);
  turbo_dc_channel_set_user_data(first, &probe);
  turbo_dc_channel_set_user_data(second, &probe);
  turbo_dc_channel_on_close(first, stream_reset_close_probe);
  turbo_dc_channel_on_close(second, stream_reset_close_probe);

  probe.channel = first;
  probe.sid = first_id;
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  probe.channel = second;
  probe.sid = second_id;
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  assert(turbo_dc_channel_is_open(first));
  assert(turbo_dc_channel_is_open(second));

  /* Outgoing-only completion and denied incoming resets do not represent a
   * peer close. They must leave the live channel published. */
  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_OUTGOING_SSN, &first_id, 1u);
  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_INCOMING_SSN | SCTP_STREAM_RESET_DENIED,
                &first_id, 1u);
  assert(probe.closes == 0u && turbo_dc_channel_is_open(first));

  deliver_webrtc_fragment(&probe, first_id, 7u, association_id,
                           SCTP_PPID_STRING, 0u, 0,
                           partial, sizeof(partial));
  assert(probe.peer->sctp.reassembly[0].used);

  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_INCOMING_SSN, &first_id, 1u);
  assert(probe.closes == 1u);
  sync_mutex_lock(&probe.peer->operation_mutex);
  for (size_t i = 0u; i < SCTP_REASSEMBLY_SLOTS; ++i)
    assert(!probe.peer->sctp.reassembly[i].used ||
           probe.peer->sctp.reassembly[i].stream_id != first_id);
  assert(peer_get_channel(probe.peer, first_id) == NULL);
  assert(!roaring_bitmap_contains(probe.peer->channel_ids, first_id));
  assert(peer_get_channel(probe.peer, second_id) == second);
  sync_mutex_unlock(&probe.peer->operation_mutex);

  /* A repeated notification is callback-idempotent. RFC 6525 defines an
   * empty successful list as all streams, so it retires the other channel. */
  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_INCOMING_SSN, &first_id, 1u);
  assert(probe.closes == 1u);
  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_INCOMING_SSN, NULL, 0u);
  assert(probe.closes == 2u);
  sync_mutex_lock(&probe.peer->operation_mutex);
  assert(peer_get_channel(probe.peer, second_id) == NULL);
  assert(!roaring_bitmap_contains(probe.peer->channel_ids, second_id));
  sync_mutex_unlock(&probe.peer->operation_mutex);
  reset_streams(probe.peer, association_id,
                SCTP_STREAM_RESET_INCOMING_SSN, NULL, 0u);
  assert(probe.closes == 2u);

  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

static void held_channel_message(turbo_dc_channel_t *channel,
                                  const void *data, size_t length,
                                  int binary, void *opaque) {
  channel_lease_probe *probe = (channel_lease_probe *)opaque;
  assert(!binary && length == 3u && memcmp(data, "abc", 3u) == 0);
  assert(turbo_dc_peer_is_on_owner(probe->peer));
  /* Close on the actual owner while this callback borrows the channel. */
  turbo_dc_channel_close(channel);
  sync_mutex_lock(&probe->mutex);
  ++probe->messages;
  probe->entered = 1;
  sync_cond_broadcast(&probe->changed);
  while (!probe->release)
    sync_cond_wait(&probe->changed, &probe->mutex);
  /* The real SCTP callback still owns the unlinked channel allocation. */
  assert(strcmp(channel->label, "borrowed") == 0);
  probe->read_after_close = 1;
  sync_mutex_unlock(&probe->mutex);
}

static void channel_receive_worker(void *opaque) {
  static const uint8_t bytes[] = {'a', 'b', 'c'};
  receive_test_packet((channel_lease_probe *)opaque, SCTP_PPID_STRING,
                       bytes, sizeof(bytes));
}

typedef struct {
  turbo_dc_peer_t *source;
  channel_lease_probe *target;
  atomic_int returned;
} foreign_sctp_submit_t;

static void submit_from_foreign_owner(void *arg1, void *arg2) {
  foreign_sctp_submit_t *submit = arg1;
  (void)arg2;
  assert(turbo_dc_peer_is_on_owner(submit->source));
  assert(!turbo_dc_peer_is_on_owner(submit->target->peer));
  channel_receive_worker(submit->target);
  atomic_store_explicit(&submit->returned, 1, memory_order_release);
}

static void run_foreign_sctp_submit(void *context) {
  foreign_sctp_submit_t *submit = context;
  assert(dc_peer_post_owner_sync(submit->source, submit_from_foreign_owner,
                                 submit, NULL) == SALTS_OK);
}

static void open_channel_on_owner(void *arg1, void *arg2) {
  channel_lease_probe *probe = (channel_lease_probe *)arg1;
  static const uint8_t ack[] = {DCEP_DATA_CHANNEL_ACK};
  (void)arg2;
  assert(probe != NULL && probe->channel != NULL);
  if (!probe->channel->dcep_sent)
    assert(dcep_send_open(probe->channel) == 0);
  receive_test_packet(probe, SCTP_PPID_DCEP, ack, sizeof(ack));
  sctp_owner_drain_callbacks(probe->peer);
}

typedef struct dcep_open_command {
  turbo_dc_channel_t *channel;
  int result;
} dcep_open_command;

static void send_dcep_open_on_owner(void *arg1, void *arg2) {
  dcep_open_command *command = (dcep_open_command *)arg1;
  (void)arg2;
  assert(command != NULL && command->channel != NULL);
  command->result = dcep_send_open(command->channel);
}

static void test_local_dcep_text_validation(void) {
  static const char invalid_overlong[] = {(char)0xc0, (char)0xaf, '\0'};
  static const char invalid_surrogate[] = {
      (char)0xed, (char)0xa0, (char)0x80, '\0'};
  static const char valid_scalar[] = {
      (char)0xf0, (char)0x9f, (char)0x98, (char)0x80, '\0'};
  turbo_dc_config_t config = {0};
  turbo_dc_channel_config_t channel_config = {0};
  turbo_dc_context_t *ctx;
  turbo_dc_peer_t *peer;
  turbo_dc_channel_t *channel;
  char label[MAX_LABEL_LEN + 2u];
  char protocol[MAX_PROTOCOL_LEN + 2u];

  config.transport = TURBO_DC_TRANSPORT_ICE;
  channel_config.ordered = 1;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  peer = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(peer != NULL);

  assert(turbo_dc_channel_create(peer, invalid_overlong,
                                 &channel_config) == NULL);
  channel_config.protocol = invalid_surrogate;
  assert(turbo_dc_channel_create(peer, "valid", &channel_config) == NULL);

  memset(label, 'l', sizeof(label));
  label[MAX_LABEL_LEN + 1u] = '\0';
  channel_config.protocol = NULL;
  assert(turbo_dc_channel_create(peer, label, &channel_config) == NULL);
  memset(protocol, 'p', sizeof(protocol));
  protocol[MAX_PROTOCOL_LEN + 1u] = '\0';
  channel_config.protocol = protocol;
  assert(turbo_dc_channel_create(peer, "valid", &channel_config) == NULL);

  /* Both configured limits are inclusive and valid four-byte Unicode scalar
   * values remain accepted. Failed validation above must not consume SID 0. */
  label[MAX_LABEL_LEN] = '\0';
  channel_config.protocol = valid_scalar;
  channel = turbo_dc_channel_create(peer, label, &channel_config);
  assert(channel != NULL);
  assert(channel->id == 0u);
  turbo_dc_channel_close(channel);

  turbo_dc_peer_destroy(peer);
  turbo_dc_context_destroy(ctx);
}

static void test_outgoing_dcep_and_prinfo_use_full_policy(void) {
  static const uint8_t payload[] = {'p'};
  static const uint8_t ack[] = {DCEP_DATA_CHANNEL_ACK};
  static const uint8_t malformed_ack[] = {DCEP_DATA_CHANNEL_ACK, 0u};
  turbo_dc_config_t config = {0};
  turbo_dc_channel_config_t channel_config = {0};
  channel_lease_probe probe = {0};
  dcep_open_command command = {0};
  turbo_dc_context_t *ctx;
  turbo_dc_channel_t *retransmit;
  turbo_dc_channel_t *timed;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);

  channel_config.ordered = 0;
  channel_config.max_retransmits = 70000;
  retransmit = turbo_dc_channel_create(probe.peer, "retransmit",
                                       &channel_config);
  assert(retransmit != NULL);
  probe.channel = retransmit;
  probe.sid = retransmit->id;
  turbo_dc_channel_set_user_data(retransmit, &probe);
  turbo_dc_channel_on_open(retransmit, channel_open_probe);

  /* A channel allocation alone is not DCEP WAIT_ACK state. Neither a
   * premature ACK nor an ACK with trailing bytes can publish OPEN. */
  deliver_dcep_message(&probe, retransmit->id, ack, sizeof(ack));
  assert(!turbo_dc_channel_is_open(retransmit));
  assert(probe.opens == 0u);
  command.channel = retransmit;
  command.result = -1;
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  g_dcep_send_calls = 0u;
#endif
  assert(dc_peer_post_owner_sync(probe.peer, send_dcep_open_on_owner,
                                 &command, NULL) == SALTS_OK);
  assert(command.result == 0);
  assert(retransmit->dcep_sent);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  assert(g_dcep_send_calls == 1u);
  assert(g_dcep_send_sid == retransmit->id);
  assert(g_dcep_send_length == 22u);
  assert(g_dcep_send_bytes[0] == DCEP_DATA_CHANNEL_OPEN);
  assert(g_dcep_send_bytes[1] ==
         (DCEP_CHANNEL_RELIABLE_UNORDERED | DCEP_CHANNEL_REXMIT));
  assert(get_be32(g_dcep_send_bytes + 4u) == 70000u);
  assert(get_be16(g_dcep_send_bytes + 8u) == 10u);
  assert(get_be16(g_dcep_send_bytes + 10u) == 0u);
#endif
  deliver_dcep_message(&probe, retransmit->id, malformed_ack,
                       sizeof(malformed_ack));
  assert(!turbo_dc_channel_is_open(retransmit));
  assert(probe.opens == 0u);
  deliver_dcep_message(&probe, retransmit->id, ack, sizeof(ack));
  assert(turbo_dc_channel_is_open(retransmit));
  assert(probe.opens == 1u);
  deliver_dcep_message(&probe, retransmit->id, ack, sizeof(ack));
  assert(probe.opens == 1u);
#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
  g_channel_send_calls = 0u;
#endif
  assert(turbo_dc_channel_send(retransmit, payload, sizeof(payload), 0) == 0);
#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
  assert(g_channel_send_calls == 1u);
  assert(g_channel_send_sid == retransmit->id);
  assert((g_channel_send_snd_flags & SCTP_UNORDERED) != 0u);
  assert((g_channel_sendv_flags & SCTP_SEND_PRINFO_VALID) != 0u);
  assert(g_channel_send_pr_policy == SCTP_PR_SCTP_RTX);
  assert(g_channel_send_pr_value == 70000u);
#endif

  memset(&channel_config, 0, sizeof(channel_config));
  channel_config.ordered = 1;
  channel_config.max_lifetime_ms = 70001;
  timed = turbo_dc_channel_create(probe.peer, "timed", &channel_config);
  assert(timed != NULL);
  command.channel = timed;
  command.result = -1;
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  g_dcep_send_calls = 0u;
#endif
  assert(dc_peer_post_owner_sync(probe.peer, send_dcep_open_on_owner,
                                 &command, NULL) == SALTS_OK);
  assert(command.result == 0);
#ifdef TURBO_MEDIA_TEST_DCEP_SENDV
  assert(g_dcep_send_calls == 1u);
  assert(g_dcep_send_sid == timed->id);
  assert(g_dcep_send_length == 17u);
  assert(g_dcep_send_bytes[1] == DCEP_CHANNEL_TIMED);
  assert(get_be32(g_dcep_send_bytes + 4u) == 70001u);
#endif
  probe.channel = timed;
  probe.sid = timed->id;
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  assert(turbo_dc_channel_is_open(timed));
#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
  g_channel_send_calls = 0u;
#endif
  assert(turbo_dc_channel_send(timed, payload, sizeof(payload), 1) == 0);
#ifdef TURBO_MEDIA_TEST_CHANNEL_SENDV
  assert(g_channel_send_calls == 1u);
  assert(g_channel_send_sid == timed->id);
  assert((g_channel_send_snd_flags & SCTP_UNORDERED) == 0u);
  assert((g_channel_sendv_flags & SCTP_SEND_PRINFO_VALID) != 0u);
  assert(g_channel_send_pr_policy == SCTP_PR_SCTP_TTL);
  assert(g_channel_send_pr_value == 70001u);
#endif
  turbo_dc_channel_close(retransmit);
  turbo_dc_channel_close(timed);

  turbo_dc_peer_destroy(probe.peer);
  turbo_dc_context_destroy(ctx);
}

/* Exercise the actual native callback admission entry points with the
 * retained opaque address, never a freed Peer pointer. A stale token must
 * reject both callbacks, including a state-changing association event. */
static void submit_sctp_assoc_change(void *identity, uint16_t state) {
  struct sctp_assoc_change *notification = calloc(1, sizeof(*notification));
  assert(notification);
  notification->sac_type = SCTP_ASSOC_CHANGE;
  notification->sac_length = sizeof(*notification);
  notification->sac_state = state;
  union sctp_sockstore address = {0};
  struct sctp_rcvinfo info = {0};
  assert(sctp_inbound_packet_cb(NULL, address, notification, sizeof(*notification),
                                info, MSG_NOTIFICATION, identity) == 1);
}

static void assert_retired_sctp_identity(void *identity) {
  uint8_t wire[12] = {0};
  assert(identity);
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);
  submit_sctp_assoc_change(identity, SCTP_COMM_UP);
}

static void close_on_assoc_up(turbo_dc_peer_t *peer, turbo_dc_state_t previous,
                             turbo_dc_state_t state, void *context) {
  (void)previous;
  (void)context;
  assert(turbo_dc_peer_is_on_owner(peer));
  if (state == TURBO_DC_STATE_CONNECTED) {
    assert(turbo_dc_peer_poll(peer) == -1);
    /* The context list must not be locked while publishing a callback.
     * Creation/retirement of a different peer in this context is real
     * registry work, not a synthetic lock probe. */
    turbo_dc_peer_t *other = turbo_dc_peer_create(peer->ctx, NULL, 0u, NULL);
    assert(other);
    turbo_dc_peer_destroy(other);
    turbo_dc_peer_close(peer);
  }
}

static void queue_assoc_notification(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = arg1;
  const uint16_t state = *(const uint16_t *)arg2;
  assert(peer->state == TURBO_DC_STATE_NEW && peer->sctp.socket);
  submit_sctp_assoc_change(peer->sctp.address, state);
  /* No native notification changes state inline, even on the owner. */
  assert(peer->state == TURBO_DC_STATE_NEW && peer->sctp.socket);
  /* Deliberately do not drain here. The automatic progress pass must
   * publish this notification before executing the next owner command. */
}

/* A deterministic native callback boundary exercise. Fill the real queue
 * during an owner command so no scheduler-dependent timing is needed. */
static void queue_sctp_saturation(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = arg1;
  (void)arg2;
  void *identity = peer->sctp.address;
  uint8_t wire[12] = {0};
  submit_sctp_assoc_change(identity, SCTP_COMM_UP);
  for (size_t i = 1; i < SCTP_CALLBACK_CAPACITY; ++i)
    submit_sctp_assoc_change(identity, SCTP_RESTART);
  sync_mutex_lock(&peer->operation_mutex);
  assert(peer->sctp.callback_count == SCTP_CALLBACK_CAPACITY);
  assert(!peer->sctp.callback_delivery_failed);
  sync_mutex_unlock(&peer->operation_mutex);

  /* A rejected outbound callback propagates failure to native SCTP.
   * A lost inbound notification is different: it invalidates the
   * ordered stream and latches a terminal error. */
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);
  sync_mutex_lock(&peer->operation_mutex);
  assert(!peer->sctp.callback_delivery_failed);
  sync_mutex_unlock(&peer->operation_mutex);
  submit_sctp_assoc_change(identity, SCTP_COMM_UP);
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == -1);
  sync_mutex_lock(&peer->operation_mutex);
  assert(peer->sctp.callback_count == SCTP_CALLBACK_CAPACITY);
  assert(peer->sctp.callback_delivery_failed);
  sync_mutex_unlock(&peer->operation_mutex);
  assert(peer->state == TURBO_DC_STATE_NEW);
}

static void reject_invalidated_assoc_up(turbo_dc_peer_t *peer,
    turbo_dc_state_t previous, turbo_dc_state_t state, void *context) {
  (void)previous;
  (void)context;
  assert(turbo_dc_peer_is_on_owner(peer));
  /* The earlier queued COMM_UP must not be delivered once receive
   * admission has failed. The live association is already invalid. */
  assert(state != TURBO_DC_STATE_CONNECTED);
}

static void queue_sctp_rejected_output(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = arg1;
  (void)arg2;
  uint8_t wire[12] = {0};
  assert(!peer->dtls.handshake_done);
  /* Exercise deferred output rejection at the real callback boundary.
   * Native admission succeeded, but this peer cannot accept DTLS data. */
  assert(sctp_outbound_packet_cb(peer->sctp.address, wire, sizeof(wire), 0, 0) == 0);
}

static void queue_sctp_then_close(void *arg1, void *arg2) {
  turbo_dc_peer_t *peer = arg1;
  (void)arg2;
  void *identity = peer->sctp.address;
  uint8_t wire[12] = {0};
  submit_sctp_assoc_change(identity, SCTP_COMM_UP);
  assert(sctp_outbound_packet_cb(identity, wire, sizeof(wire), 0, 0) == 0);
  turbo_dc_peer_close(peer);
  assert(peer->state == TURBO_DC_STATE_CLOSED);
  assert(!peer->sctp.address && !peer->sctp.socket);
  sync_mutex_lock(&peer->operation_mutex);
  assert(!peer->sctp.callback_head && !peer->sctp.callback_tail &&
         !peer->sctp.callback_count && !peer->sctp.callback_delivery_failed);
  sync_mutex_unlock(&peer->operation_mutex);
  assert_retired_sctp_identity(identity);
}

static void test_sctp_callback_retains_closed_channel(void) {
  turbo_dc_config_t config = {0};
  channel_lease_probe probe = {0};
  sync_thread_t receiver = NULL;
  turbo_dc_context_t *ctx;
  config.transport = TURBO_DC_TRANSPORT_ICE;
  sync_mutex_init(&probe.mutex);
  sync_cond_init(&probe.changed);
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  probe.peer = turbo_dc_peer_create(ctx, NULL, 0u, &probe);
  assert(probe.peer != NULL);
  probe.channel = turbo_dc_channel_create(probe.peer, "borrowed", NULL);
  assert(probe.channel != NULL);
  probe.sid = turbo_dc_channel_get_id(probe.channel);
  turbo_dc_channel_set_user_data(probe.channel, &probe);
  turbo_dc_channel_on_message(probe.channel, held_channel_message);
  assert(dc_peer_acquire(probe.peer) == 0);
  assert(dc_peer_post_owner_sync(probe.peer, open_channel_on_owner,
                                 &probe, NULL) == SALTS_OK);
  dc_peer_release(probe.peer);
  turbo_dc_context_t *source_ctx = turbo_dc_context_create(&config);
  assert(source_ctx);
  turbo_dc_peer_t *source = turbo_dc_peer_create(source_ctx, NULL, 0u, NULL);
  assert(source);
  foreign_sctp_submit_t submit = {.source = source, .target = &probe};
  atomic_init(&submit.returned, 0);
  assert(sync_thread_create(&receiver, run_foreign_sctp_submit, &submit) == 0);
  sync_mutex_lock(&probe.mutex);
  while (!probe.entered)
    sync_cond_wait(&probe.changed, &probe.mutex);
  sync_mutex_unlock(&probe.mutex);

  /* The foreign owner must have returned even while the target callback
   * remains held in application code. No synchronous cross-owner wait. */
  const uint64_t deadline = monotonic_ms() + 3000u;
  while (!atomic_load_explicit(&submit.returned, memory_order_acquire) &&
         monotonic_ms() < deadline) sleep_ms(1);
  assert(atomic_load_explicit(&submit.returned, memory_order_acquire));
  assert(sync_thread_join(&receiver) == 0);
  sync_thread_destroy(&receiver);
  turbo_dc_peer_destroy(source);
  turbo_dc_context_destroy(source_ctx);
  sync_mutex_lock(&probe.peer->operation_mutex);
  assert(peer_get_channel(probe.peer, probe.sid) == NULL);
  assert(probe.channel->closing && probe.channel->callback_refs == 1u);
  assert(roaring_bitmap_contains(probe.peer->channel_ids, probe.sid));
  sync_mutex_unlock(&probe.peer->operation_mutex);
  channel_receive_worker(&probe); /* No new callback after unpublish. */
  sync_mutex_lock(&probe.mutex);
  assert(probe.messages == 1u);
  probe.release = 1;
  sync_cond_broadcast(&probe.changed);
  sync_mutex_unlock(&probe.mutex);
  /* A synchronous state query is an owner barrier after callback release. */
  (void)turbo_dc_peer_get_state(probe.peer);
  assert(probe.read_after_close);
  sync_mutex_lock(&probe.peer->operation_mutex);
  assert(!roaring_bitmap_contains(probe.peer->channel_ids, probe.sid));
  sync_mutex_unlock(&probe.peer->operation_mutex);

  void *retired_identity = probe.peer->sctp.address;
  assert(retired_identity);
  turbo_dc_peer_close(probe.peer);
  assert(probe.peer->sctp.address == NULL);
  assert_retired_sctp_identity(retired_identity);
  turbo_dc_peer_destroy(probe.peer);

  /* A subsequent native socket may reuse storage addresses, but must
   * never reuse the old AF_CONN/ulp_info identity. */
  turbo_dc_peer_t *next = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(next && next->sctp.address && next->sctp.address != retired_identity);
  assert_retired_sctp_identity(retired_identity);
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_NEW);
  void *next_identity = next->sctp.address;
  turbo_dc_peer_on_state(next, close_on_assoc_up);
  uint16_t state = SCTP_COMM_UP;
  assert(dc_peer_post_owner_sync(next, queue_assoc_notification, next, &state) == SALTS_OK);
  /* Back-to-back commands, no manual timer or callback queue pump. */
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_CLOSED);
  assert_retired_sctp_identity(next_identity);
  turbo_dc_peer_destroy(next);

  /* Native terminal notifications must not leave a falsely connected peer
   * or require an application-side status poll to notice failure. */
  next = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(next);
  state = SCTP_CANT_STR_ASSOC;
  assert(dc_peer_post_owner_sync(next, queue_assoc_notification, next, &state) == SALTS_OK);
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_FAILED);
  assert(turbo_dc_peer_get_error(next).code == TURBO_DC_ERROR_SCTP_CONNECT);
  assert(!next->sctp.socket && !next->sctp.address);
  turbo_dc_peer_destroy(next);

  next = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(next);
  next_identity = next->sctp.address;
  turbo_dc_peer_on_state(next, reject_invalidated_assoc_up);
  assert(dc_peer_post_owner_sync(next, queue_sctp_saturation, next, NULL) == SALTS_OK);
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_FAILED);
  assert(turbo_dc_peer_get_error(next).code == TURBO_DC_ERROR_SCTP_RECEIVE);
  assert(!next->sctp.socket && !next->sctp.address);
  sync_mutex_lock(&next->operation_mutex);
  assert(!next->sctp.callback_count && !next->sctp.callback_delivery_failed);
  sync_mutex_unlock(&next->operation_mutex);
  assert_retired_sctp_identity(next_identity);
  turbo_dc_peer_destroy(next);

  next = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(next);
  next_identity = next->sctp.address;
  assert(dc_peer_post_owner_sync(next, queue_sctp_rejected_output, next, NULL) == SALTS_OK);
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_FAILED);
  assert(turbo_dc_peer_get_error(next).code == TURBO_DC_ERROR_SCTP_SEND);
  assert(!next->sctp.socket && !next->sctp.address);
  assert_retired_sctp_identity(next_identity);
  turbo_dc_peer_destroy(next);

  next = turbo_dc_peer_create(ctx, NULL, 0u, NULL);
  assert(next);
  assert(dc_peer_post_owner_sync(next, queue_sctp_then_close, next, NULL) == SALTS_OK);
  assert(turbo_dc_peer_get_state(next) == TURBO_DC_STATE_CLOSED);
  turbo_dc_peer_destroy(next);
  turbo_dc_context_destroy(ctx);
  sync_cond_destroy(&probe.changed);
  sync_mutex_destroy(&probe.mutex);
}

int main(int argc, char **argv) {
  /* Match the Peer bridge fixture: the installed Salts logger DSO is not
   * TSan-instrumented, so its async queue's synchronization is not visible
   * to this source-instrumented Peer test. Exclude routine handshake traffic
   * before starting workers; ERROR/FATAL diagnostics and every lifecycle
   * assertion remain enabled. This does not qualify the external logger. */
  assert(tlog_set_level_ex(tlog_get_default(), SALTS_LOG_LEVEL_ERROR) == 0);
  if (argc == 2 && strcmp(argv[1], "dtls-udp") == 0) {
    test_direct_dtls(TURBO_DC_TRANSPORT_UDP);
    puts("Production DataChannel direct UDP DTLS PASS");
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "dtls-tcp") == 0) {
    test_direct_dtls(TURBO_DC_TRANSPORT_TCP);
    puts("Production DataChannel direct TCP DTLS PASS");
    return 0;
  }
  if (argc != 1 && (argc != 2 || strcmp(argv[1], "lifecycle") != 0)) {
    fprintf(stderr, "Usage: %s [lifecycle|dtls-udp|dtls-tcp]\n", argv[0]);
    return 2;
  }
  test_peer_destroy_waits_for_inflight_transport_callback();
  test_external_dtls_handshake_runs_on_owner();
  test_channel_callback_metadata_is_owner_dispatched();
  test_destroy_from_owner_callback(0u);
  test_destroy_from_owner_callback(1u);
  test_destroy_from_owner_callback(2u);
  test_terminal_state_publication(0);
  test_terminal_state_publication(1);
  test_native_timer_does_not_wait_for_owner();
  test_dtls_terminal_survives_peer_destroy();
  /* Preserve the full suite for standalone/instrumented executable callers. */
  if (argc == 1) {
    test_direct_dtls(TURBO_DC_TRANSPORT_UDP);
    test_direct_dtls(TURBO_DC_TRANSPORT_TCP);
  }
  test_dcep_reentrant_close_keeps_channel_until_return();
  test_incoming_dcep_uses_full_reliability_parameter();
  test_webrtc_empty_ppid_framing();
  test_sctp_partial_delivery_reassembly();
  test_incoming_stream_reset_closes_channels();
  test_local_dcep_text_validation();
  test_outgoing_dcep_and_prinfo_use_full_policy();
  test_sctp_callback_retains_closed_channel();
  puts("Production DataChannel Peer owner/drain contract PASS");
  return 0;
}
