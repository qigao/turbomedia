#include "turbo_datachannel.h"
#include "turbo_datachannel_internal.h"
#include "sctp_assoc_internal.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "sctp_cookie_mac.h"
#include <threads/threads.h>
#include <core/tlog.h>

/* Private test target only: production still routes DTLS plaintext to usrsctp. */
enum { QCAP = 32, DCAP = 4096, PCAP = CNET_SCTP_ASSOC_MAX_PACKET };
typedef struct endpoint endpoint;
typedef struct {
  turbo_dc_peer_t *dst;
  size_t len;
  int deadline_probe;
  uint8_t bytes[DCAP];
} datagram;
typedef struct { sync_mutex_t mutex; datagram q[QCAP]; size_t head, count; int failed; } packet_queue;
struct endpoint {
  packet_queue *queue;
  turbo_dc_peer_t *peer, *remote;
  uint16_t local_port, remote_port;
  int client, assoc_initialized, started, data_sent;
  int mark_deadline_probe;
  int deadline_advanced;
  int rotated_cookie_key, rotation_while_previous_retained_rejected;
  sctp_cookie_mac cookie_mac;
  uint64_t now;
  cnet_sctp_assoc assoc;
  atomic_int failure, received, acked;
};
static void fail(endpoint *e, int code) {
  if (e) atomic_store_explicit(&e->failure, code ? code : -1, memory_order_release);
}
static int owner(void *p) {
  endpoint *e = (endpoint *)p;
  return e && turbo_dc_peer_is_on_owner(e->peer);
}
static void wipe_key(void *memory, size_t length) {
  volatile uint8_t *bytes = (volatile uint8_t *)memory;
  while (length != 0u) { *bytes++ = 0u; --length; }
}
static int entropy(void *p, uint8_t *out, size_t n) {
  (void)p;
  return out && salts_crypto_random(out, n) == 0 ? 0 : -1;
}
static int mac(void *p, const uint8_t *msg, size_t n,
               uint8_t out[CNET_SCTP_ASSOC_MAC_BYTES]) {
  endpoint *e = (endpoint *)p;
  if (!e) return -1;
  return sctp_cookie_mac_sign(&e->cookie_mac, msg, n, out);
}
static int verify_mac(void *p, const uint8_t *msg, size_t n,
                      const uint8_t claimed[CNET_SCTP_ASSOC_MAC_BYTES]) {
  endpoint *e = (endpoint *)p;
  if (!e) return -1;
  return sctp_cookie_mac_verify(&e->cookie_mac, msg, n, claimed);
}
static int init_cookie_mac(endpoint *e) {
  uint8_t key[SCTP_COOKIE_KEY_BYTES] = {0};
  int status;
  if (!e || salts_crypto_random(key, sizeof(key)) != 0) {
    wipe_key(key, sizeof(key));
    return -1;
  }
  status = sctp_cookie_mac_init(&e->cookie_mac, key, sizeof(key));
  wipe_key(key, sizeof(key));
  return status;
}
static void send_datagram(void *p, const void *data, size_t len) {
  endpoint *e = (endpoint *)p; packet_queue *q; size_t tail;
  if (!e || !e->queue || !e->remote || !data || !len || len > DCAP) { fail(e, -1); return; }
  q = e->queue; sync_mutex_lock(&q->mutex);
  if (q->count == QCAP) { q->failed = 1; sync_mutex_unlock(&q->mutex); fail(e, -2); return; }
  tail = (q->head + q->count) % QCAP; q->q[tail].dst = e->remote; q->q[tail].len = len;
  q->q[tail].deadline_probe = e->mark_deadline_probe;
  e->mark_deadline_probe = 0;
  memcpy(q->q[tail].bytes, data, len); q->count++; sync_mutex_unlock(&q->mutex);
}
static int pop_packet(packet_queue *q, datagram *d) {
  sync_mutex_lock(&q->mutex);
  if (!q->count) { sync_mutex_unlock(&q->mutex); return 0; }
  *d = q->q[q->head]; q->head = (q->head + 1u) % QCAP; q->count--;
  sync_mutex_unlock(&q->mutex); return 1;
}
static int queue_failed(packet_queue *q) {
  int failed; sync_mutex_lock(&q->mutex); failed = q->failed; sync_mutex_unlock(&q->mutex); return failed;
}

/* Preserve the original ClientHello bytes and deliver the fragmented flight
 * through the same ICE-facing entry point as a browser. */
static void feed_client_hello_fragment(const datagram *d, size_t offset, size_t length,
                                       int conflict) {
  enum { HEADER = 25, HANDSHAKE_HEADER = 12 };
  uint8_t wire[DCAP];
  assert(offset <= d->len - HEADER && length <= d->len - HEADER - offset);
  memcpy(wire, d->bytes, HEADER);
  memcpy(wire + HEADER, d->bytes + HEADER + offset, length);
  const size_t record_length = HANDSHAKE_HEADER + length;
  wire[11] = (uint8_t)(record_length >> 8);
  wire[12] = (uint8_t)record_length;
  wire[19] = 0;
  wire[20] = (uint8_t)(offset >> 8);
  wire[21] = (uint8_t)offset;
  wire[22] = 0;
  wire[23] = (uint8_t)(length >> 8);
  wire[24] = (uint8_t)length;
  if (conflict)
    wire[HEADER] ^= 1u;
  turbo_dc_peer_feed_transport_data(d->dst, wire, HEADER + length);
}

static void init_assoc(void *p, void *result_ptr) {
  endpoint *e = (endpoint *)p; int *result = (int *)result_ptr; cnet_sctp_assoc_config c = {0};
  if (result) *result = -1;
  if (!e || !owner(e)) { fail(e, -3); return; }
  if (init_cookie_mac(e) != 0) { fail(e, -13); return; }
  c.local_port=e->local_port; c.remote_port=e->remote_port; c.receive_window=8192u;
  c.outbound_streams=4u; c.inbound_streams=4u; c.t1_ms=100u; c.t1_max_ms=400u;
  c.cookie_lifetime_ms=5000u; c.peer_binding=((uint64_t)e->local_port<<32)|e->remote_port;
  c.max_retransmits=3u; c.is_owner=owner; c.entropy=entropy; c.mac=mac; c.verify_mac=verify_mac; c.provider_context=e;
  if (cnet_sctp_assoc_init(&e->assoc, &c, 0u) != CNET_SCTP_ASSOC_OK) {
    sctp_cookie_mac_retire(&e->cookie_mac);
    fail(e,-4);
    return;
  }
  e->assoc_initialized=1; if (result) *result=0;
}
static void cleanup_assoc(void *p, void *result_ptr) {
  endpoint *e=(endpoint *)p; int *result=(int *)result_ptr; if (result) *result=-1;
  if (!e || !owner(e) || !e->assoc_initialized) return;
  if (cnet_sctp_assoc_stop(&e->assoc)!=CNET_SCTP_ASSOC_OK) return;
  if (cnet_sctp_assoc_destroy(&e->assoc)!=CNET_SCTP_ASSOC_OK) return;
  e->assoc_initialized=0;
  sctp_cookie_mac_retire(&e->cookie_mac);
  if (result) *result=0;
}
static void app_data(turbo_dc_peer_t *peer, const uint8_t *data, size_t len, void *p) {
  endpoint *e=(endpoint *)p; uint8_t out[PCAP]; size_t out_n=0; cnet_sctp_assoc_status st;
  static const uint8_t payload[]={'p','e','e','r','-','d','t','l','s','-','c','1','1'};
  if (!e || peer!=e->peer || !owner(e) || !data || !len || !e->assoc_initialized) { fail(e,-5); return; }
  st=cnet_sctp_assoc_input(&e->assoc,++e->now,data,len,out,sizeof(out),&out_n);
  if (st!=CNET_SCTP_ASSOC_OK) { fail(e,(int)st); return; }
  if (out_n && dtls_test_write_application_data(peer,out,out_n)!=0) { fail(e,-6); return; }
  /* Rotate immediately after the server creates/encrypts INIT-ACK. Its Cookie
   * was signed with the previous key; COOKIE-ECHO must still validate while
   * that explicitly retained epoch is live. This executes on the server Peer
   * owner, not from the test-driving thread. */
  if (!e->client && !e->rotated_cookie_key && len >= 13u && data[12] == 1u) {
    uint8_t replacement[SCTP_COOKIE_KEY_BYTES] = {0};
    uint8_t blocked_replacement[SCTP_COOKIE_KEY_BYTES] = {0};
    int rotate_status = -1;
    if (salts_crypto_random(replacement, sizeof(replacement)) == 0) {
      rotate_status = sctp_cookie_mac_rotate(&e->cookie_mac,
          replacement, sizeof(replacement));
    }
    wipe_key(replacement, sizeof(replacement));
    if (rotate_status != 0 ||
        salts_crypto_random(blocked_replacement, sizeof(blocked_replacement)) != 0) {
      wipe_key(blocked_replacement, sizeof(blocked_replacement));
      fail(e, -14);
      return;
    }
    e->rotated_cookie_key = 1;
    e->rotation_while_previous_retained_rejected =
        sctp_cookie_mac_rotate(&e->cookie_mac, blocked_replacement,
                                   sizeof(blocked_replacement)) == -1;
    wipe_key(blocked_replacement, sizeof(blocked_replacement));
    if (!e->rotation_while_previous_retained_rejected ||
        e->cookie_mac.previous_active != 1u) {
      fail(e, -15);
      return;
    }
  }
  if (!e->client && e->assoc.state==CNET_SCTP_ASSOC_ESTABLISHED) {
    cnet_sctp_data_message meta={0}; uint8_t got[64]; size_t got_n=0;
    st=cnet_sctp_assoc_take_message(&e->assoc,&meta,got,sizeof(got),&got_n);
    if (st==CNET_SCTP_ASSOC_OK) {
      if (meta.stream_id!=0u || meta.ppid!=51u || got_n!=sizeof(payload) || memcmp(got,payload,sizeof(payload))!=0) { fail(e,-7); return; }
      atomic_store_explicit(&e->received,1,memory_order_release);
    } else if (st!=CNET_SCTP_ASSOC_EMPTY) { fail(e,(int)st); return; }
  }
  if (e->client && e->assoc.state==CNET_SCTP_ASSOC_ESTABLISHED && !e->data_sent) {
    st=cnet_sctp_assoc_send_message(&e->assoc,++e->now,0u,51u,0,payload,sizeof(payload),out,sizeof(out),&out_n);
    if (st!=CNET_SCTP_ASSOC_OK || !out_n || dtls_test_write_application_data(peer,out,out_n)!=0) { fail(e,st==CNET_SCTP_ASSOC_OK?-8:(int)st); return; }
    e->data_sent=1;
  }
  if (e->client && e->data_sent && e->assoc.data.in_flight==0u)
    atomic_store_explicit(&e->acked,1,memory_order_release);
}
static void state_cb(turbo_dc_peer_t *peer,turbo_dc_state_t old,turbo_dc_state_t state,void *p) {
  endpoint *e=(endpoint *)p; uint8_t packet[PCAP]; size_t n=0; cnet_sctp_assoc_status st; (void)old;
  if (!e || peer!=e->peer || !owner(e)) { fail(e,-9); return; }
  if (!e->client || state!=TURBO_DC_STATE_CONNECTED || e->started) return;
  e->started=1; e->mark_deadline_probe=1;
  st=cnet_sctp_assoc_start(&e->assoc,++e->now,packet,sizeof(packet),&n);
  if (st!=CNET_SCTP_ASSOC_OK || !n || dtls_test_write_application_data(peer,packet,n)!=0) fail(e,st==CNET_SCTP_ASSOC_OK?-10:(int)st);
}

typedef struct deadline_advance_result {
  cnet_sctp_assoc_status deadline_status;
  cnet_sctp_assoc_status advance_status;
  uint64_t deadline;
  int has_deadline;
  size_t packet_size;
} deadline_advance_result;

static void advance_assoc_deadline(void *p, void *result_ptr) {
  endpoint *e = (endpoint *)p;
  deadline_advance_result *result = (deadline_advance_result *)result_ptr;
  uint8_t packet[PCAP];
  if (!e || !result || !owner(e)) { fail(e, -16); return; }
  memset(result, 0, sizeof(*result));
  result->deadline_status = cnet_sctp_assoc_next_deadline(
      &e->assoc, &result->deadline, &result->has_deadline);
  if (result->deadline_status != CNET_SCTP_ASSOC_OK ||
      !result->has_deadline) {
    fail(e, -17);
    return;
  }
  e->now = result->deadline;
  result->advance_status = cnet_sctp_assoc_advance(
      &e->assoc, e->now, packet, sizeof(packet), &result->packet_size);
  if (result->advance_status != CNET_SCTP_ASSOC_OK ||
      result->packet_size == 0u ||
      dtls_test_write_application_data(e->peer, packet,
                                       result->packet_size) != 0) {
    fail(e, -18);
    return;
  }
  e->deadline_advanced = 1;
}

typedef struct cancel_drain_probe {
  endpoint endpoint;
  sync_mutex_t mutex;
  sync_cond_t changed;
  int owner_entered;
  int release_owner;
  int owner_returned;
  int destroy_started;
  int destroy_returned;
  int destroy_hook_called;
  int dtls_flow_alive_at_destroy;
  uint64_t deadline;
} cancel_drain_probe;

static void hold_owner_with_pending_deadline(void *p, void *result_ptr) {
  cancel_drain_probe *probe = (cancel_drain_probe *)p;
  endpoint *e;
  uint8_t packet[PCAP];
  size_t packet_size = 0u;
  int has_deadline = 0;
  int *result = (int *)result_ptr;
  if (result) *result = -1;
  assert(probe != NULL);
  e = &probe->endpoint;
  assert(owner(e));
  assert(cnet_sctp_assoc_start(&e->assoc, ++e->now, packet,
                               sizeof(packet), &packet_size) ==
         CNET_SCTP_ASSOC_OK);
  assert(packet_size != 0u);
  assert(cnet_sctp_assoc_next_deadline(&e->assoc, &probe->deadline,
                                       &has_deadline) ==
         CNET_SCTP_ASSOC_OK);
  assert(has_deadline && probe->deadline == 101u);

  sync_mutex_lock(&probe->mutex);
  probe->owner_entered = 1;
  sync_cond_broadcast(&probe->changed);
  while (!probe->release_owner)
    sync_cond_wait(&probe->changed, &probe->mutex);
  sync_mutex_unlock(&probe->mutex);
  if (result) *result = 0;
}

static void cancel_drain_owner_thread(void *p) {
  cancel_drain_probe *probe = (cancel_drain_probe *)p;
  int result = -1;
  assert(probe != NULL);
  assert(dc_peer_acquire(probe->endpoint.peer) == 0);
  assert(dc_peer_post_owner_sync(probe->endpoint.peer,
                                 hold_owner_with_pending_deadline,
                                 probe, &result) == 0);
  assert(result == 0);
  dc_peer_release(probe->endpoint.peer);
  sync_mutex_lock(&probe->mutex);
  probe->owner_returned = 1;
  sync_cond_broadcast(&probe->changed);
  sync_mutex_unlock(&probe->mutex);
}

static void cancel_drain_destroy_thread(void *p) {
  cancel_drain_probe *probe = (cancel_drain_probe *)p;
  turbo_dc_peer_t *peer;
  assert(probe != NULL);
  peer = probe->endpoint.peer;
  sync_mutex_lock(&probe->mutex);
  probe->destroy_started = 1;
  sync_cond_broadcast(&probe->changed);
  sync_mutex_unlock(&probe->mutex);
  turbo_dc_peer_destroy(peer);
  sync_mutex_lock(&probe->mutex);
  probe->destroy_returned = 1;
  sync_cond_broadcast(&probe->changed);
  sync_mutex_unlock(&probe->mutex);
}

static void destroy_pending_assoc_on_owner(turbo_dc_peer_t *peer,
                                           void *user_data) {
  cancel_drain_probe *probe = (cancel_drain_probe *)user_data;
  endpoint *e;
  uint64_t deadline = 0u;
  int has_deadline = 0;
  assert(probe != NULL);
  e = &probe->endpoint;
  assert(peer == e->peer);
  assert(turbo_dc_peer_is_on_owner(peer));
  sync_mutex_lock(&peer->operation_mutex);
  assert(peer->destroying);
  assert(peer->active_operations == 0u);
  assert(peer->transport_data_callbacks == 0u);
  sync_mutex_unlock(&peer->operation_mutex);
  assert(e->assoc_initialized);
  assert(e->assoc.state == CNET_SCTP_ASSOC_COOKIE_WAIT);
  assert(e->assoc.retransmits == 0u);
  assert(cnet_sctp_assoc_next_deadline(&e->assoc, &deadline,
                                       &has_deadline) ==
         CNET_SCTP_ASSOC_OK);
  assert(has_deadline && deadline == probe->deadline);
  assert(peer->dtls.flow != NULL);
  probe->dtls_flow_alive_at_destroy = 1;
  assert(cnet_sctp_assoc_stop(&e->assoc) == CNET_SCTP_ASSOC_OK);
  assert(cnet_sctp_assoc_drained(&e->assoc));
  assert(cnet_sctp_assoc_destroy(&e->assoc) == CNET_SCTP_ASSOC_OK);
  e->assoc_initialized = 0;
  sctp_cookie_mac_retire(&e->cookie_mac);
  sync_mutex_lock(&probe->mutex);
  ++probe->destroy_hook_called;
  sync_cond_broadcast(&probe->changed);
  sync_mutex_unlock(&probe->mutex);
}

static void install_pending_destroy_hook(void *p, void *result_ptr) {
  cancel_drain_probe *probe = (cancel_drain_probe *)p;
  int *result = (int *)result_ptr;
  if (result) *result = -1;
  assert(probe != NULL && probe->endpoint.peer != NULL);
  assert(owner(&probe->endpoint));
  probe->endpoint.peer->test_c11_sctp_destroy =
      destroy_pending_assoc_on_owner;
  probe->endpoint.peer->test_c11_sctp_destroy_user_data = probe;
  if (result) *result = 0;
}

static void test_pending_deadline_cancel_drains_on_peer_owner(void) {
  cancel_drain_probe probe = {0};
  endpoint *e = &probe.endpoint;
  turbo_dc_config_t config = {0};
  turbo_dc_context_t *ctx;
  sync_thread_t owner_thread = NULL;
  sync_thread_t destroy_thread = NULL;
  unsigned attempt;
  int init_result = -1;
  int saw_destroying = 0;
  uint8_t late_packet[PCAP] = {0};
  size_t late_packet_size = 77u;

  config.transport = TURBO_DC_TRANSPORT_ICE;
  config.disable_sctp = 1;
  sync_mutex_init(&probe.mutex);
  sync_cond_init(&probe.changed);
  assert(probe.mutex != NULL && probe.changed != NULL);
  ctx = turbo_dc_context_create(&config);
  assert(ctx != NULL);
  e->local_port = 5000u;
  e->remote_port = 5001u;
  e->client = 1;
  atomic_init(&e->failure, 0);
  atomic_init(&e->received, 0);
  atomic_init(&e->acked, 0);
  e->peer = turbo_dc_peer_create(ctx, NULL, 0u, e);
  assert(e->peer != NULL);
  assert(dc_peer_post_owner_sync(e->peer, init_assoc, e, &init_result) == 0);
  assert(init_result == 0);
  init_result = -1;
  assert(dc_peer_post_owner_sync(e->peer, install_pending_destroy_hook,
                                 &probe, &init_result) == 0);
  assert(init_result == 0);

  assert(sync_thread_create(&owner_thread, cancel_drain_owner_thread,
                             &probe) == 0);
  sync_mutex_lock(&probe.mutex);
  while (!probe.owner_entered)
    sync_cond_wait(&probe.changed, &probe.mutex);
  sync_mutex_unlock(&probe.mutex);

  assert(sync_thread_create(&destroy_thread, cancel_drain_destroy_thread,
                             &probe) == 0);
  sync_mutex_lock(&probe.mutex);
  while (!probe.destroy_started)
    sync_cond_wait(&probe.changed, &probe.mutex);
  sync_mutex_unlock(&probe.mutex);

  /* The Owner command is deliberately held, so observing `destroying` does
   * not schedule the race with a sleep and the Peer cannot be freed here. */
  for (attempt = 0u; attempt < 5000u; ++attempt) {
    int destroying;
    uint32_t active_operations;
    sync_mutex_lock(&e->peer->operation_mutex);
    destroying = e->peer->destroying;
    active_operations = e->peer->active_operations;
    sync_mutex_unlock(&e->peer->operation_mutex);
    if (destroying) {
      assert(active_operations == 1u);
      saw_destroying = 1;
      break;
    }
    sleep_ms(1u);
  }
  assert(saw_destroying);
  assert(cnet_sctp_assoc_advance(&e->assoc, probe.deadline, late_packet,
                                 sizeof(late_packet), &late_packet_size) ==
         CNET_SCTP_ASSOC_OWNER);
  assert(late_packet_size == 0u);
  assert(e->assoc.retransmits == 0u);
  sync_mutex_lock(&probe.mutex);
  assert(!probe.owner_returned);
  assert(!probe.destroy_hook_called);
  assert(!probe.destroy_returned);
  probe.release_owner = 1;
  sync_cond_broadcast(&probe.changed);
  sync_mutex_unlock(&probe.mutex);

  assert(sync_thread_join(&owner_thread) == 0);
  assert(sync_thread_join(&destroy_thread) == 0);
  assert(probe.owner_returned);
  assert(probe.destroy_returned);
  assert(probe.destroy_hook_called == 1);
  assert(probe.dtls_flow_alive_at_destroy);
  assert(!e->assoc_initialized);
  assert(e->assoc.magic == 0u);
  assert(e->cookie_mac.active == 0u);
  assert(e->cookie_mac.previous_active == 0u);
  late_packet_size = 77u;
  assert(cnet_sctp_assoc_advance(&e->assoc, UINT64_MAX, late_packet,
                                 sizeof(late_packet), &late_packet_size) ==
         CNET_SCTP_ASSOC_INVALID);
  assert(late_packet_size == 0u);

  turbo_dc_context_destroy(ctx);
  sync_cond_destroy(&probe.changed);
  sync_mutex_destroy(&probe.mutex);
}
static void test_real_peer_dtls_c11_roundtrip(void) {
  packet_queue q={0}; endpoint a={0}, b={0}; turbo_dc_config_t ca={0}, cb={0};
  turbo_dc_context_t *ctx_a,*ctx_b; turbo_dc_peer_t *peer_a,*peer_b;
  char hash_a[32]={0},hash_b[32]={0},fp_a[128]={0},fp_b[128]={0};
  int init_result=-1, cleanup_result=-1; unsigned idle=0; datagram d;
  int dropped_deadline_probe=0;
  size_t fragmented_client_hellos=0;
  deadline_advance_result deadline_result={0};
  sync_mutex_init(&q.mutex); a.queue=b.queue=&q;
  a.local_port=5000u;a.remote_port=5001u;a.client=1;
  b.local_port=5001u;b.remote_port=5000u;b.client=0;
  atomic_init(&a.failure,0);atomic_init(&a.received,0);atomic_init(&a.acked,0);
  atomic_init(&b.failure,0);atomic_init(&b.received,0);atomic_init(&b.acked,0);
  ca.transport=cb.transport=TURBO_DC_TRANSPORT_ICE; ca.disable_sctp=cb.disable_sctp=1;
  ctx_a=turbo_dc_context_create(&ca);ctx_b=turbo_dc_context_create(&cb);assert(ctx_a&&ctx_b);
  {
    char short_hash[2] = {'X','X'};
    char short_fingerprint[8] = {'X','X','X','X','X','X','X','X'};
    assert(turbo_dc_context_get_local_fingerprint(ctx_a, short_hash,
        sizeof(short_hash), short_fingerprint, sizeof(short_fingerprint)) == -3);
    assert(short_hash[0] == '\0' && short_fingerprint[0] == '\0');
  }
  assert(turbo_dc_context_get_local_fingerprint(ctx_a,hash_a,sizeof(hash_a),fp_a,sizeof(fp_a))==0);
  assert(turbo_dc_context_get_local_fingerprint(ctx_b,hash_b,sizeof(hash_b),fp_b,sizeof(fp_b))==0);
  peer_a=turbo_dc_peer_create(ctx_a,NULL,0u,&a);peer_b=turbo_dc_peer_create(ctx_b,NULL,0u,&b);assert(peer_a&&peer_b);
  a.peer=peer_a;a.remote=peer_b;b.peer=peer_b;b.remote=peer_a;
  assert(turbo_dc_peer_set_dtls_role(peer_a,0)==0);assert(turbo_dc_peer_set_dtls_role(peer_b,1)==0);
  assert(turbo_dc_peer_set_remote_fingerprint(peer_a,hash_b,fp_b)==0);
  assert(turbo_dc_peer_set_remote_fingerprint(peer_b,hash_a,fp_a)==0);
  assert(dc_peer_set_test_dtls_application_handler(peer_a,app_data,&a)==0);
  assert(dc_peer_set_test_dtls_application_handler(peer_b,app_data,&b)==0);
  assert(turbo_dc_peer_set_external_transport(peer_a,&a,send_datagram)==0);
  assert(turbo_dc_peer_set_external_transport(peer_b,&b,send_datagram)==0);
  assert(dc_peer_post_owner_sync(peer_a,init_assoc,&a,&init_result)==0 && init_result==0);
  init_result=-1;assert(dc_peer_post_owner_sync(peer_b,init_assoc,&b,&init_result)==0 && init_result==0);
  /* Each Association owns an independent GmSSL cookie key. */
  assert(a.cookie_mac.active == 1u && b.cookie_mac.active == 1u);
  assert(memcmp(a.cookie_mac.key, b.cookie_mac.key,
                sizeof(a.cookie_mac.key)) != 0);
  turbo_dc_peer_on_state(peer_a,state_cb);turbo_dc_peer_on_state(peer_b,state_cb);
  assert(turbo_dc_peer_connect(peer_a)==0);
  for (unsigned i=0;i<5000u;i++) {
    if (atomic_load_explicit(&a.received,memory_order_acquire) ||
        atomic_load_explicit(&a.acked,memory_order_acquire)) {
      if (atomic_load_explicit(&b.received,memory_order_acquire) &&
          atomic_load_explicit(&a.acked,memory_order_acquire)) break;
    }
    if (atomic_load_explicit(&a.failure,memory_order_acquire) ||
        atomic_load_explicit(&b.failure,memory_order_acquire) || queue_failed(&q)) break;
    if (pop_packet(&q,&d)) {
      idle=0;
      if (d.deadline_probe) {
        uint64_t foreign_deadline=UINT64_C(0x1111111111111111);
        int foreign_has_deadline=23;
        uint8_t foreign_packet[PCAP]={0};
        size_t foreign_packet_size=99u;
        assert(!dropped_deadline_probe);
        dropped_deadline_probe=1;
        /* The private Association has no hidden scheduler: a foreign thread
         * cannot query or advance T1, and rejected advance zeroes only its
         * explicit output count without mutating the retained INIT ticket. */
        assert(cnet_sctp_assoc_next_deadline(&a.assoc, &foreign_deadline,
                                             &foreign_has_deadline) ==
               CNET_SCTP_ASSOC_OWNER);
        assert(foreign_deadline == UINT64_C(0x1111111111111111));
        assert(foreign_has_deadline == 23);
        assert(cnet_sctp_assoc_advance(&a.assoc, UINT64_MAX, foreign_packet,
                                       sizeof(foreign_packet),
                                       &foreign_packet_size) ==
               CNET_SCTP_ASSOC_OWNER);
        assert(foreign_packet_size == 0u);
        assert(a.assoc.retransmits == 0u);
        assert(dc_peer_post_owner_sync(peer_a, advance_assoc_deadline,
                                       &a, &deadline_result) == 0);
        assert(deadline_result.deadline_status == CNET_SCTP_ASSOC_OK);
        assert(deadline_result.advance_status == CNET_SCTP_ASSOC_OK);
        assert(deadline_result.has_deadline);
        assert(deadline_result.deadline == 101u);
        assert(deadline_result.packet_size != 0u);
        assert(a.assoc.retransmits == 1u);
        continue;
      }
      if (d.dst == peer_b && d.len > 27u && d.bytes[0] == 22u && d.bytes[13] == 1u) {
        const size_t body = d.len - 25u;
        const size_t first = body / 2u;
        assert(d.bytes[19] == 0u && d.bytes[20] == 0u && d.bytes[21] == 0u);
        feed_client_hello_fragment(&d, first, body - first, 0);
        feed_client_hello_fragment(&d, first, body - first, 0);
        feed_client_hello_fragment(&d, first, body - first, 1);
        feed_client_hello_fragment(&d, 0, first, 0);
        ++fragmented_client_hellos;
      } else {
        turbo_dc_peer_feed_transport_data(d.dst,d.bytes,d.len);
      }
    } else {
      if (++idle>1000u) break;
      sleep_ms(1);
    }
  }
  assert(!atomic_load_explicit(&a.failure,memory_order_acquire));
  assert(!atomic_load_explicit(&b.failure,memory_order_acquire));
  assert(!queue_failed(&q));
  assert(fragmented_client_hellos >= 2u);
  assert(atomic_load_explicit(&b.received,memory_order_acquire));
  assert(atomic_load_explicit(&a.acked,memory_order_acquire));
  assert(dropped_deadline_probe);
  assert(a.deadline_advanced);
  assert(b.rotated_cookie_key);
  assert(b.rotation_while_previous_retained_rejected);
  assert(b.cookie_mac.previous_active == 1u);
  assert(dc_peer_post_owner_sync(peer_a,cleanup_assoc,&a,&cleanup_result)==0 && cleanup_result==0);
  cleanup_result=-1;assert(dc_peer_post_owner_sync(peer_b,cleanup_assoc,&b,&cleanup_result)==0 && cleanup_result==0);
  /* The MAC provider is wiped only after Association stop/destroy completes. */
  assert(a.cookie_mac.active == 0u && b.cookie_mac.active == 0u);
  assert(a.cookie_mac.previous_active == 0u && b.cookie_mac.previous_active == 0u);
  assert(memcmp(a.cookie_mac.key, (uint8_t[32]){0}, sizeof(a.cookie_mac.key)) == 0);
  assert(memcmp(b.cookie_mac.key, (uint8_t[32]){0}, sizeof(b.cookie_mac.key)) == 0);
  assert(memcmp(b.cookie_mac.previous_key, (uint8_t[32]){0}, sizeof(b.cookie_mac.previous_key)) == 0);
  turbo_dc_peer_destroy(peer_a);turbo_dc_peer_destroy(peer_b);
  turbo_dc_context_destroy(ctx_a);turbo_dc_context_destroy(ctx_b);
  sync_mutex_destroy(&q.mutex);
}
int main(void) {
  /* This target links the installed Salts logger DSO, which is not itself
   * TSan-instrumented. Its async producer/consumer synchronization therefore
   * is invisible to TSan and can look like a race in the logger's copied
   * message buffer. Keep routine handshake DEBUG/INFO traffic out of this
   * lifecycle test; failures remain visible at ERROR level. Set this before
   * creating either Peer or its transport thread. */
  assert(tlog_set_level_ex(tlog_get_default(), SALTS_LOG_LEVEL_ERROR) == 0);
  test_real_peer_dtls_c11_roundtrip();
  test_pending_deadline_cancel_drains_on_peer_owner();
  puts("Real TurboMedia Peer DTLS <-> private C11 SCTP bridge PASS");
  return 0;
}
