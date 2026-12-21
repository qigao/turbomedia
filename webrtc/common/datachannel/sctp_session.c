/**
 * sctp_session.c - SCTP session management wrapper
 *
 * Wraps usrsctp for WebRTC DataChannel usage.
 * Handles SCTP initialization, socket configuration, and association management.
 */

#include "turbo_datachannel_internal.h"
#include <core/platform.h>
#include <core/clock.h>
#include <stdatomic.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include "core/tlog.h"

/* ============================================================================
 * Global SCTP State (thread-safe)
 * ============================================================================ */

static atomic_int g_context_count = 0;
static sync_once_t g_sctp_once = SALTS_ONCE_INIT;
static int g_sctp_init_result = -1;
/* The library is process-global, including its timer tick counter.
 * Serialize timer advancement with native socket creation and retirement,
 * connect, input, send and reset. Native callbacks can acquire the identity
 * and peer operation locks to enqueue records. Release those locks before
 * entering this critical section. */
static atomic_int g_sctp_timer_ready = 0;
static sync_mutex_t g_sctp_clock_mutex;
static uint64_t g_sctp_timer_ms;

/* AF_CONN addresses and ulp_info are opaque identities, never Peer pointers.
 * Register each socket exactly once with a non-reused token. The registry
 * lock covers lookup and acquisition of the existing Peer lease together,
 * and is never held across usrsctp or DataChannel owner calls. */
static sync_mutex_t g_sctp_identity_mutex;
static hash_map_t g_sctp_identities;
static uintptr_t g_sctp_last_identity;

static void *sctp_identity_register(turbo_dc_peer_t *peer) {
    sync_mutex_lock(&g_sctp_identity_mutex);
    void *identity = NULL;
    if (g_sctp_last_identity != UINTPTR_MAX) {
        const uintptr_t token = ++g_sctp_last_identity;
        if (hash_map_put(&g_sctp_identities, &token, &peer) == STL_OK)
            identity = (void *)token;
    }
    sync_mutex_unlock(&g_sctp_identity_mutex);
    return identity;
}

static turbo_dc_peer_t *sctp_identity_acquire(void *identity) {
    if (!identity) return NULL;
    const uintptr_t token = (uintptr_t)identity;
    sync_mutex_lock(&g_sctp_identity_mutex);
    turbo_dc_peer_t **entry = hash_map_get(&g_sctp_identities, &token);
    turbo_dc_peer_t *peer = entry ? *entry : NULL;
    if (peer && dc_peer_acquire(peer) != 0) peer = NULL;
    sync_mutex_unlock(&g_sctp_identity_mutex);
    return peer;
}

static void sctp_identity_revoke(void *identity) {
    const uintptr_t token = (uintptr_t)identity;
    sync_mutex_lock(&g_sctp_identity_mutex);
    hash_map_remove(&g_sctp_identities, &token, NULL);
    sync_mutex_unlock(&g_sctp_identity_mutex);
}

/* Native callbacks must not execute DTLS or application code while
 * usrsctp may hold association locks, even on the receiving peer's owner.
 * All producers use one bounded handoff and release their lease at enqueue. */
typedef struct sctp_callback_record_s {
    struct sctp_callback_record_s *next;
    void *identity;
    void *data;
    size_t length;
    struct sctp_rcvinfo rcv;
    int flags;
    int inbound;
} sctp_callback_record_t;

static void sctp_callback_free(sctp_callback_record_t *record) {
    if (record->inbound) free(record->data);
    free(record);
}

static void sctp_callback_discard(sctp_callback_record_t *head) {
    while (head) {
        sctp_callback_record_t *next = head->next;
        sctp_callback_free(head);
        head = next;
    }
}

/* operation_mutex held; the detached list belongs exclusively to caller. */
static sctp_callback_record_t *sctp_callback_detach_locked(turbo_dc_peer_t *peer) {
    sctp_callback_record_t *head = peer->sctp.callback_head;
    peer->sctp.callback_head = NULL;
    peer->sctp.callback_tail = NULL;
    peer->sctp.callback_count = 0;
    return head;
}

/* Inbound data ownership transfers on entry, including rejection. Outbound
 * native bytes are borrowed until the callback returns and must be copied
 * before deferred delivery, regardless of the producer thread. */
static int sctp_callback_enqueue(turbo_dc_peer_t *peer, void *identity,
    void *data, size_t length, const struct sctp_rcvinfo *rcv, int flags) {
    const int inbound = rcv != NULL;
    sync_mutex_lock(&peer->operation_mutex);
    if (!peer->destroying && peer->sctp.address == identity &&
        !peer->sctp.callback_delivery_failed) {
        /* Reserve capacity before allocating/copying. Only admitted records
         * count toward the bounded queue; no detached backlog is hidden
         * from a producer while the owner executes a callback. */
        if (length <= UINT16_MAX &&
            peer->sctp.callback_count < SCTP_CALLBACK_CAPACITY) {
            sctp_callback_record_t *record =
                calloc(1, sizeof(*record) + (inbound ? 0u : length));
            if (record) {
                record->identity = identity;
                record->length = length;
                record->inbound = inbound;
                if (inbound) {
                    record->data = data;
                    record->rcv = *rcv;
                    record->flags = flags;
                } else {
                    record->data = record + 1;
                    memcpy(record->data, data, length);
                }
                if (peer->sctp.callback_tail)
                    peer->sctp.callback_tail->next = record;
                else
                    peer->sctp.callback_head = record;
                peer->sctp.callback_tail = record;
                ++peer->sctp.callback_count;
                sync_mutex_unlock(&peer->operation_mutex);
                return 0;
            }
        }
        /* Native receive callbacks transfer ownership but cannot return
         * an admission error. Latch the failure until socket retirement.
         * No later callback may enter a stream with a missing record. */
        if (inbound) peer->sctp.callback_delivery_failed = 1;
    }
    sync_mutex_unlock(&peer->operation_mutex);
    if (inbound) free(data);
    return -1;
}

static void sctp_global_init_once(void) {
    if (hash_map_init_bytes(&g_sctp_identities, sizeof(uintptr_t),
            CMETA_ALIGNOF(uintptr_t), sizeof(turbo_dc_peer_t *),
            CMETA_ALIGNOF(turbo_dc_peer_t *), SIZE_MAX,
            hash_bytes, hash_key_equal, NULL) != STL_OK)
        return;
    sync_mutex_init(&g_sctp_identity_mutex);
    sync_mutex_init(&g_sctp_clock_mutex);
    usrsctp_init_nothreads(0, sctp_outbound_packet_cb, NULL);
    usrsctp_sysctl_set_sctp_ecn_enable(0);
    usrsctp_sysctl_set_sctp_nr_outgoing_streams_default(SCTP_MAX_STREAMS);
    g_sctp_init_result = 0;
    g_sctp_timer_ms = monotonic_ms();
    atomic_store_explicit(&g_sctp_timer_ready, 1, memory_order_release);
}

/* Keep the lock held through the native operation so it installs timers
 * against the current tick. Account for time owed to all associations.
 * Native SCTP compares wrapping 32-bit ticks using signed differences. */
static void sctp_lock_current_clock(void) {
    sync_mutex_lock(&g_sctp_clock_mutex);
    const uint64_t now = monotonic_ms();
    while (now > g_sctp_timer_ms) {
        const uint64_t elapsed = now - g_sctp_timer_ms;
        const uint32_t step = elapsed > INT32_MAX ? INT32_MAX : (uint32_t)elapsed;
        g_sctp_timer_ms += step;
        usrsctp_handle_timers(step);
    }
}

void sctp_global_handle_timers(void) {
    if (!atomic_load_explicit(&g_sctp_timer_ready, memory_order_acquire))
        return;
    sctp_lock_current_clock();
    sync_mutex_unlock(&g_sctp_clock_mutex);
}

static const char *sctp_assoc_state_name(uint16_t state) {
    switch (state) {
        case SCTP_COMM_UP:
            return "COMM_UP";
        case SCTP_COMM_LOST:
            return "COMM_LOST";
        case SCTP_RESTART:
            return "RESTART";
        case SCTP_SHUTDOWN_COMP:
            return "SHUTDOWN_COMP";
        case SCTP_CANT_STR_ASSOC:
            return "CANT_START_ASSOC";
        default:
            return "UNKNOWN";
    }
}

int sctp_global_init(void) {
    atomic_fetch_add_explicit(&g_context_count, 1, memory_order_relaxed);
    sync_once(&g_sctp_once, sctp_global_init_once);
    if (g_sctp_init_result != 0) {
        atomic_fetch_sub_explicit(&g_context_count, 1, memory_order_relaxed);
        return -1;
    }
    return 0;
}

void sctp_global_cleanup(void) {
    atomic_fetch_sub_explicit(&g_context_count, 1, memory_order_relaxed);
    /*
     * Note: We intentionally do NOT call usrsctp_finish() here.
     *
     * usrsctp is process-global and calling finish() causes issues:
     * 1. Race condition: another thread may be initializing simultaneously
     * 2. Re-initialization issues: usrsctp may not work after finish/re-init
     * 3. Pending callbacks: finish() blocks until all callbacks complete
     *
     * Most WebRTC implementations leave usrsctp running for process lifetime.
     * Memory is reclaimed on process exit.
     */
}

/* ============================================================================
 * SCTP Callbacks (called by usrsctp)
 * ============================================================================ */

int sctp_outbound_packet_cb(void *addr, void *data, size_t length,
                            uint8_t tos, uint8_t set_df) {
    (void)tos;
    (void)set_df;
    if (!data || length == 0 || length > UINT16_MAX) return -1;
    turbo_dc_peer_t *peer = sctp_identity_acquire(addr);
    if (!peer) return -1;

    const int result = sctp_callback_enqueue(peer, addr, data, length, NULL, 0);
    dc_peer_release(peer);
    return result;
}

typedef enum sctp_reassembly_result_e {
    SCTP_REASSEMBLY_PENDING = 0,
    SCTP_REASSEMBLY_READY = 1,
    SCTP_REASSEMBLY_REJECTED = -1
} sctp_reassembly_result_t;

static void sctp_reassembly_clear_slot(sctp_reassembly_slot_t *slot) {
    if (!slot) return;
    free(slot->data);
    memset(slot, 0, sizeof(*slot));
}

static void sctp_reassembly_clear_all_locked(turbo_dc_peer_t *peer) {
    size_t i;
    for (i = 0; i < SCTP_REASSEMBLY_SLOTS; ++i)
        sctp_reassembly_clear_slot(&peer->sctp.reassembly[i]);
    peer->sctp.reassembly_blocked = 0;
}

static void sctp_reassembly_clear_all(turbo_dc_peer_t *peer) {
    if (!peer || !peer->operation_sync_initialized) return;
    sync_mutex_lock(&peer->operation_mutex);
    sctp_reassembly_clear_all_locked(peer);
    sync_mutex_unlock(&peer->operation_mutex);
}

static void sctp_reassembly_clear_identity(turbo_dc_peer_t *peer,
                                           sctp_assoc_t association_id,
                                           uint16_t stream_id,
                                           uint16_t stream_sequence) {
    size_t i;
    sync_mutex_lock(&peer->operation_mutex);
    for (i = 0; i < SCTP_REASSEMBLY_SLOTS; ++i) {
        sctp_reassembly_slot_t *slot = &peer->sctp.reassembly[i];
        if (slot->used && slot->association_id == association_id &&
            slot->stream_id == stream_id &&
            slot->stream_sequence == stream_sequence)
            sctp_reassembly_clear_slot(slot);
    }
    sync_mutex_unlock(&peer->operation_mutex);
}

static void sctp_reassembly_clear_stream(turbo_dc_peer_t *peer,
                                         sctp_assoc_t association_id,
                                         uint16_t stream_id) {
    size_t i;
    sync_mutex_lock(&peer->operation_mutex);
    for (i = 0; i < SCTP_REASSEMBLY_SLOTS; ++i) {
        sctp_reassembly_slot_t *slot = &peer->sctp.reassembly[i];
        if (slot->used && slot->association_id == association_id &&
            slot->stream_id == stream_id)
            sctp_reassembly_clear_slot(slot);
    }
    sync_mutex_unlock(&peer->operation_mutex);
}

static sctp_reassembly_result_t sctp_reassemble_message(
    turbo_dc_peer_t *peer, const struct sctp_rcvinfo *rcv, int flags,
    const uint8_t *bytes, size_t length, uint8_t **assembled,
    size_t *assembled_length, const char **detail) {
    sctp_reassembly_slot_t *slot = NULL;
    sctp_reassembly_slot_t *free_slot = NULL;
    const uint32_t ppid = ntohl(rcv->rcv_ppid);
    const uint8_t unordered =
        (rcv->rcv_flags & SCTP_UNORDERED) != 0u ? 1u : 0u;
    size_t i;

    *assembled = NULL;
    *assembled_length = 0u;
    *detail = NULL;
    sync_mutex_lock(&peer->operation_mutex);
    if (peer->sctp.reassembly_blocked) {
        sync_mutex_unlock(&peer->operation_mutex);
        *detail = "SCTP receive reassembly is blocked until association reset";
        return SCTP_REASSEMBLY_REJECTED;
    }

    for (i = 0; i < SCTP_REASSEMBLY_SLOTS; ++i) {
        sctp_reassembly_slot_t *candidate = &peer->sctp.reassembly[i];
        if (!candidate->used) {
            if (!free_slot) free_slot = candidate;
            continue;
        }
        if (candidate->association_id == rcv->rcv_assoc_id &&
            candidate->stream_id == rcv->rcv_sid &&
            candidate->stream_sequence == rcv->rcv_ssn &&
            candidate->unordered == unordered) {
            slot = candidate;
            break;
        }
    }

    if (!bytes || length == 0u || length > SCTP_REASSEMBLY_MESSAGE_MAX) {
        if (slot) {
            free(slot->data);
            slot->data = NULL;
            slot->length = 0u;
            slot->discarding = 1u;
            if (flags & MSG_EOR) sctp_reassembly_clear_slot(slot);
        } else if ((flags & MSG_EOR) == 0) {
            if (!free_slot) {
                sctp_reassembly_clear_all_locked(peer);
                peer->sctp.reassembly_blocked = 1;
            } else {
                free_slot->stream_id = rcv->rcv_sid;
                free_slot->stream_sequence = rcv->rcv_ssn;
                free_slot->ppid = ppid;
                free_slot->association_id = rcv->rcv_assoc_id;
                free_slot->unordered = unordered;
                free_slot->discarding = 1u;
                free_slot->used = 1u;
            }
        }
        sync_mutex_unlock(&peer->operation_mutex);
        *detail = "invalid or oversized SCTP receive fragment";
        return SCTP_REASSEMBLY_REJECTED;
    }

    if (slot && slot->ppid != ppid) {
        sctp_reassembly_clear_slot(slot);
        if ((flags & MSG_EOR) == 0)
            peer->sctp.reassembly_blocked = 1;
        sync_mutex_unlock(&peer->operation_mutex);
        *detail = "SCTP fragment metadata changed before EOR";
        return SCTP_REASSEMBLY_REJECTED;
    }
    if (slot && slot->discarding) {
        if (flags & MSG_EOR) sctp_reassembly_clear_slot(slot);
        sync_mutex_unlock(&peer->operation_mutex);
        *detail = "discarding rejected SCTP partial delivery until EOR";
        return SCTP_REASSEMBLY_REJECTED;
    }
    if (!slot && (flags & MSG_EOR)) {
        sync_mutex_unlock(&peer->operation_mutex);
        *assembled_length = length;
        return SCTP_REASSEMBLY_READY;
    }
    if (!slot) {
        if (!free_slot) {
            sctp_reassembly_clear_all_locked(peer);
            peer->sctp.reassembly_blocked = 1;
            sync_mutex_unlock(&peer->operation_mutex);
            *detail = "too many simultaneous SCTP partial deliveries";
            return SCTP_REASSEMBLY_REJECTED;
        }
        free_slot->data = (uint8_t *)malloc(SCTP_REASSEMBLY_MESSAGE_MAX);
        free_slot->length = 0u;
        free_slot->stream_id = rcv->rcv_sid;
        free_slot->stream_sequence = rcv->rcv_ssn;
        free_slot->ppid = ppid;
        free_slot->association_id = rcv->rcv_assoc_id;
        free_slot->unordered = unordered;
        free_slot->used = 1u;
        slot = free_slot;
        if (!slot->data) {
            slot->discarding = 1u;
            sync_mutex_unlock(&peer->operation_mutex);
            *detail = "SCTP receive reassembly allocation failed";
            return SCTP_REASSEMBLY_REJECTED;
        }
    }
    if (length > SCTP_REASSEMBLY_MESSAGE_MAX - slot->length) {
        free(slot->data);
        slot->data = NULL;
        slot->length = 0u;
        slot->discarding = 1u;
        if (flags & MSG_EOR) sctp_reassembly_clear_slot(slot);
        sync_mutex_unlock(&peer->operation_mutex);
        *detail = "SCTP message exceeds the 24 KiB receive limit";
        return SCTP_REASSEMBLY_REJECTED;
    }

    memcpy(slot->data + slot->length, bytes, length);
    slot->length += length;
    if ((flags & MSG_EOR) == 0) {
        sync_mutex_unlock(&peer->operation_mutex);
        return SCTP_REASSEMBLY_PENDING;
    }

    *assembled = slot->data;
    *assembled_length = slot->length;
    slot->data = NULL;
    memset(slot, 0, sizeof(*slot));
    sync_mutex_unlock(&peer->operation_mutex);
    return SCTP_REASSEMBLY_READY;
}

static void sctp_handle_partial_delivery_event(
    turbo_dc_peer_t *peer, const void *data, size_t datalen) {
    struct sctp_pdapi_event event;
    if (datalen < sizeof(event)) return;
    memcpy(&event, data, sizeof(event));
    if (event.pdapi_length < sizeof(event) ||
        event.pdapi_length > datalen ||
        event.pdapi_indication != SCTP_PARTIAL_DELIVERY_ABORTED)
        return;
    sctp_reassembly_clear_identity(
        peer, event.pdapi_assoc_id, (uint16_t)event.pdapi_stream,
        (uint16_t)event.pdapi_seq);
    dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                      "SCTP partial delivery aborted");
}

static void sctp_handle_stream_reset_event(
    turbo_dc_peer_t *peer, const void *data, size_t datalen) {
    struct sctp_stream_reset_event event;
    size_t count;
    size_t i;
    if (datalen < sizeof(event)) return;
    memcpy(&event, data, sizeof(event));
    if (event.strreset_length < sizeof(event) ||
        event.strreset_length > datalen ||
        (event.strreset_length - sizeof(event)) % sizeof(uint16_t) != 0u ||
        (event.strreset_flags &
         (SCTP_STREAM_RESET_DENIED | SCTP_STREAM_RESET_FAILED)) != 0u ||
        (event.strreset_flags & SCTP_STREAM_RESET_INCOMING_SSN) == 0u)
        return;
    count = (event.strreset_length - sizeof(event)) / sizeof(uint16_t);
    if (count == 0u) {
        /* RFC 6525 section 6.1.1: an empty list identifies every stream. */
        sctp_reassembly_clear_all(peer);
        dc_channel_handle_all_streams_reset(
            peer,
            (event.strreset_flags & SCTP_STREAM_RESET_OUTGOING_SSN) == 0u);
        return;
    }
    for (i = 0; i < count; ++i) {
        uint16_t stream_id;
        memcpy(&stream_id,
               (const uint8_t *)data + sizeof(event) + i * sizeof(stream_id),
               sizeof(stream_id));
        sctp_reassembly_clear_stream(peer, event.strreset_assoc_id, stream_id);
        /* RFC 8831 section 6.7: answer a peer's incoming reset with an
         * outgoing reset. If both directions already completed, only retire
         * the application channel. */
        dc_channel_handle_stream_reset(
            peer, stream_id,
            (event.strreset_flags & SCTP_STREAM_RESET_OUTGOING_SSN) == 0u);
    }
}

/* One terminal SCTP failure path, whether the native association failed
 * or a callback cannot be delivered. Revoke the identity and retire the
 * socket before publishing FAILED: native timers can no longer acquire
 * new peer leases, and queued records are cancelled on the owner. */
static void sctp_fail_association_owner(turbo_dc_peer_t *peer,
    turbo_dc_error_code_t code, const char *detail) {
    sctp_session_cleanup(peer);
    sctp_session_close(peer);
    dc_fail_peer(peer, code, detail);
}

static void sctp_receive_owner(turbo_dc_peer_t *peer, void *data, size_t datalen,
                               struct sctp_rcvinfo rcv, int flags) {
    uint8_t *assembled = NULL;
    const uint8_t *message_data;
    size_t message_length;
    size_t logical_length;
    const char *reassembly_detail = NULL;
    uint16_t stream_id;
    uint32_t ppid;
    int is_binary = 0;
    sctp_reassembly_result_t reassembly;

    if (flags & MSG_NOTIFICATION) {
        union sctp_notification notif_storage;
        union sctp_notification *notif;

        memset(&notif_storage, 0, sizeof(notif_storage));
        memcpy(&notif_storage, data,
               datalen < sizeof(notif_storage) ? datalen : sizeof(notif_storage));
        notif = &notif_storage;
        if (notif->sn_header.sn_type == SCTP_ASSOC_CHANGE &&
            datalen >= sizeof(struct sctp_assoc_change)) {
            const struct sctp_assoc_change *assoc = &notif->sn_assoc_change;
            TLOG_INFOF("SCTP assoc change state={} out={} in={} error={}",
                      sctp_assoc_state_name(assoc->sac_state),
                      assoc->sac_outbound_streams,
                      assoc->sac_inbound_streams,
                      assoc->sac_error);
            /* The native association notification is the only SCTP state
             * publication path. Never promote COOKIE_ECHOED from a status
             * query ahead of this ordered callback stream. */
            if (assoc->sac_state == SCTP_COMM_UP) {
                dc_notify_state(peer, TURBO_DC_STATE_CONNECTED);
            } else if (assoc->sac_state == SCTP_RESTART) {
                sctp_reassembly_clear_all(peer);
            } else if (assoc->sac_state == SCTP_SHUTDOWN_COMP) {
                turbo_dc_peer_close(peer);
            } else if (assoc->sac_state == SCTP_COMM_LOST ||
                       assoc->sac_state == SCTP_CANT_STR_ASSOC) {
                sctp_fail_association_owner(peer, TURBO_DC_ERROR_SCTP_CONNECT,
                    assoc->sac_state == SCTP_CANT_STR_ASSOC
                        ? "SCTP association establishment failed"
                        : "SCTP association lost");
            }
        } else if (notif->sn_header.sn_type ==
                   SCTP_PARTIAL_DELIVERY_EVENT) {
            sctp_handle_partial_delivery_event(peer, data, datalen);
        } else if (notif->sn_header.sn_type == SCTP_STREAM_RESET_EVENT) {
            sctp_handle_stream_reset_event(peer, data, datalen);
        } else if (notif->sn_header.sn_type == SCTP_SENDER_DRY_EVENT) {
            dc_channel_clear_all_buffered_amount(peer);
        }

        free(data);
        return;
    }

    reassembly = sctp_reassemble_message(
        peer, &rcv, flags, (const uint8_t *)data, datalen,
        &assembled, &message_length, &reassembly_detail);
    if (reassembly == SCTP_REASSEMBLY_PENDING) {
        free(data);
        return;
    }
    if (reassembly == SCTP_REASSEMBLY_REJECTED) {
        int blocked;
        sync_mutex_lock(&peer->operation_mutex);
        blocked = peer->sctp.reassembly_blocked;
        sync_mutex_unlock(&peer->operation_mutex);
        if (blocked)
            dc_fail_peer(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                         reassembly_detail);
        else
            dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                              reassembly_detail);
        free(data);
        return;
    }

    message_data = assembled ? assembled : (const uint8_t *)data;
    stream_id = rcv.rcv_sid;
    ppid = ntohl(rcv.rcv_ppid);
    logical_length = message_length;
    if (ppid == SCTP_PPID_DCEP) {
        dcep_handle_message(peer, stream_id, message_data, message_length);
        free(assembled);
        free(data);
        return;
    }

    if (ppid == SCTP_PPID_STRING || ppid == SCTP_PPID_BINARY) {
        if (message_length == 0u) {
            dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                              "nonempty PPID carried zero octets");
            free(assembled);
            free(data);
            return;
        }
        is_binary = ppid == SCTP_PPID_BINARY;
    } else if (ppid == SCTP_PPID_STRING_EMPTY ||
               ppid == SCTP_PPID_BINARY_EMPTY) {
        if (message_length != 1u || message_data[0] != 0u) {
            dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                              "empty PPID requires one zero octet");
            free(assembled);
            free(data);
            return;
        }
        logical_length = 0u;
        is_binary = ppid == SCTP_PPID_BINARY_EMPTY;
    } else {
        /* PPID 52/54 fragmentation and unknown PPIDs are not WebRTC user
         * messages. SCTP DATA reassembly owns fragmentation below this layer. */
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                          "unsupported WebRTC PPID");
        free(assembled);
        free(data);
        return;
    }

    {
        turbo_dc_channel_t *channel = dc_channel_admit(peer, stream_id);
        if (channel) {
            turbo_dc_message_cb callback = NULL;
            void *callback_data;
            sync_mutex_lock(&peer->operation_mutex);
            if (!channel->closing && channel->is_open && !peer->destroying)
                callback = channel->on_message;
            callback_data = channel->user_data;
            sync_mutex_unlock(&peer->operation_mutex);
            if (callback)
                callback(channel, message_data, logical_length, is_binary,
                         callback_data);
            dc_channel_release(channel);
        }
    }

    free(assembled);
    free(data);
}

int sctp_inbound_packet_cb(struct socket *sock, union sctp_sockstore addr,
                           void *data, size_t datalen,
                           struct sctp_rcvinfo rcv, int flags, void *ulp_info) {
    (void)sock;
    (void)addr;
    if (!data) return 1;
    turbo_dc_peer_t *peer = sctp_identity_acquire(ulp_info);
    if (!peer) {
        free(data);
        return 1;
    }

    (void)sctp_callback_enqueue(peer, ulp_info, data, datalen, &rcv, flags);
    dc_peer_release(peer);
    return 1;
}

/* Consume at most the initial queue count on this pass. A callback may
 * produce more records; they stay in the same bounded queue. Check the
 * sticky receive failure before admitting each next record, including
 * after an application callback has returned. */
void sctp_owner_drain_callbacks(turbo_dc_peer_t *peer) {
    sync_mutex_lock(&peer->operation_mutex);
    size_t remaining = peer->sctp.callback_count;
    sync_mutex_unlock(&peer->operation_mutex);

    for (;;) {
        sync_mutex_lock(&peer->operation_mutex);
        if (peer->destroying) {
            sync_mutex_unlock(&peer->operation_mutex);
            return;
        }
        if (peer->sctp.callback_delivery_failed) {
            sync_mutex_unlock(&peer->operation_mutex);
            if (dc_peer_acquire(peer) == 0) {
                sctp_fail_association_owner(peer, TURBO_DC_ERROR_SCTP_RECEIVE,
                                         "SCTP callback handoff exhausted");
                dc_peer_release(peer);
            }
            return;
        }
        sctp_callback_record_t *record = peer->sctp.callback_head;
        if (!remaining || !record) {
            sync_mutex_unlock(&peer->operation_mutex);
            return;
        }
        peer->sctp.callback_head = record->next;
        if (!peer->sctp.callback_head) peer->sctp.callback_tail = NULL;
        --peer->sctp.callback_count;
        --remaining;
        sync_mutex_unlock(&peer->operation_mutex);

        if (peer->sctp.address == record->identity && peer->sctp.socket &&
            peer->state != TURBO_DC_STATE_CLOSED &&
            peer->state != TURBO_DC_STATE_DISCONNECTING &&
            peer->state != TURBO_DC_STATE_FAILED &&
            dc_peer_acquire(peer) == 0) {
            if (record->inbound) {
                void *data = record->data;
                record->data = NULL;
                sctp_receive_owner(peer, data, record->length, record->rcv, record->flags);
            } else if (dtls_write_application_data(peer, record->data, record->length) != 0) {
                sctp_fail_association_owner(peer, TURBO_DC_ERROR_SCTP_SEND,
                    "SCTP callback packet rejected by DTLS output");
            }
            dc_peer_release(peer);
        }
        sctp_callback_free(record);
    }
}

/* ============================================================================
 * SCTP Socket Configuration
 * ============================================================================ */

static int configure_sctp_socket(const turbo_dc_peer_t *peer, struct socket *sock) {
    struct linger linger_opt = { .l_onoff = 1, .l_linger = 0 };
    if (usrsctp_setsockopt(sock, SOL_SOCKET, SO_LINGER, &linger_opt, sizeof(linger_opt)) != 0) {
        return -1;
    }

    {
        struct sctp_assoc_value stream_rst;
        memset(&stream_rst, 0, sizeof(stream_rst));
        stream_rst.assoc_id = SCTP_ALL_ASSOC;
        stream_rst.assoc_value = 1;
        if (usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_ENABLE_STREAM_RESET,
                               &stream_rst, sizeof(stream_rst)) != 0) {
            return -1;
        }
    }

    uint32_t nodelay = 1;
    if (usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_NODELAY, &nodelay, sizeof(nodelay)) != 0) {
        return -1;
    }

    uint32_t recvrcvinfo = 1;
    if (usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_RECVRCVINFO, &recvrcvinfo,
                           sizeof(recvrcvinfo)) != 0) {
        return -1;
    }

    struct sctp_event event;
    memset(&event, 0, sizeof(event));
    event.se_assoc_id = SCTP_FUTURE_ASSOC;
    event.se_on = 1;

    uint16_t event_types[] = {
        SCTP_ASSOC_CHANGE,
        SCTP_PEER_ADDR_CHANGE,
        SCTP_SEND_FAILED_EVENT,
        SCTP_SENDER_DRY_EVENT,
        SCTP_PARTIAL_DELIVERY_EVENT,
        SCTP_STREAM_RESET_EVENT
    };

    for (size_t i = 0; i < sizeof(event_types) / sizeof(event_types[0]); i++) {
        event.se_type = event_types[i];
        usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_EVENT, &event, sizeof(event));
    }

    {
        struct sctp_paddrparams params;
        memset(&params, 0, sizeof(params));
        params.spp_assoc_id = 0;
        params.spp_flags = SPP_PMTUD_DISABLE;
        const uint16_t max_packet = peer->ctx->dtls_mtu - DTLS_RECORD_OVERHEAD;
        params.spp_pathmtu = peer->ctx->sctp_mtu < max_packet ? peer->ctx->sctp_mtu : max_packet;
        if (usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS,
                               &params, sizeof(params)) != 0) {
            return -1;
        }
    }

    return 0;
}

void sctp_session_input(turbo_dc_peer_t *peer, const void *data, size_t length) {
    if (!peer->sctp.address) return;
    sctp_lock_current_clock();
    usrsctp_conninput(peer->sctp.address, data, length, 0);
    sync_mutex_unlock(&g_sctp_clock_mutex);
}

ssize_t sctp_send_message(turbo_dc_peer_t *peer, const void *data, size_t length,
                          struct sctp_sendv_spa *spa) {
    sctp_lock_current_clock();
    const ssize_t sent = usrsctp_sendv(peer->sctp.socket, data, length, NULL, 0,
                                       spa, sizeof(*spa), SCTP_SENDV_SPA, 0);
    const int send_error = sent < 0 ? errno : 0;
    sync_mutex_unlock(&g_sctp_clock_mutex);
    if (sent < 0) errno = send_error;
    return sent;
}

int sctp_reset_channel_stream(turbo_dc_peer_t *peer, uint16_t stream_id) {
    uint8_t reset_buffer[sizeof(struct sctp_reset_streams) + sizeof(uint16_t)];
    struct sctp_reset_streams *reset_request =
        (struct sctp_reset_streams *)reset_buffer;

    if (!peer || !peer->sctp.socket) {
        return -1;
    }

    memset(reset_buffer, 0, sizeof(reset_buffer));
    reset_request->srs_assoc_id = SCTP_ALL_ASSOC;
    reset_request->srs_flags = SCTP_STREAM_RESET_OUTGOING;
    reset_request->srs_number_streams = 1;
    reset_request->srs_stream_list[0] = stream_id;

    sctp_lock_current_clock();
    const int result = usrsctp_setsockopt(peer->sctp.socket, IPPROTO_SCTP,
                                          SCTP_RESET_STREAMS, reset_buffer,
                                          sizeof(reset_buffer));
    const int reset_error = result < 0 ? errno : 0;
    sync_mutex_unlock(&g_sctp_clock_mutex);
    if (result < 0) errno = reset_error;
    return result;
}

int sctp_session_is_sender_dry(turbo_dc_peer_t *peer) {
    struct sctp_status status;
    socklen_t optlen = (socklen_t)sizeof(status);
    int rc;

    if (!peer || !peer->sctp.socket) {
        return 0;
    }
    memset(&status, 0, sizeof(status));
    sctp_lock_current_clock();
    rc = usrsctp_getsockopt(peer->sctp.socket, IPPROTO_SCTP, SCTP_STATUS,
                            &status, &optlen);
    sync_mutex_unlock(&g_sctp_clock_mutex);
    if (rc != 0 || optlen < (socklen_t)sizeof(status)) {
        return 0;
    }
    return status.sstat_state == SCTP_ESTABLISHED &&
           status.sstat_unackdata == 0u;
}

/* ============================================================================
 * SCTP Session API
 * ============================================================================ */

void sctp_session_cleanup(turbo_dc_peer_t *peer) {
    if (!peer) return;
    sctp_reassembly_clear_all(peer);
}

void sctp_session_close(turbo_dc_peer_t *peer) {
    void *identity = peer->sctp.address;
    if (!identity) return;

    /* Revoke before native shutdown/close. A delayed callback may still
     * present this token, but cannot obtain a new Peer lease. Existing
     * admitted callbacks retain their leases until they return. */
    sctp_identity_revoke(identity);
    sync_mutex_lock(&peer->operation_mutex);
    peer->sctp.address = NULL;
    sctp_callback_record_t *discarded = sctp_callback_detach_locked(peer);
    peer->sctp.callback_delivery_failed = 0;
    sync_mutex_unlock(&peer->operation_mutex);
    sctp_callback_discard(discarded);

    /* Shutdown and address removal can schedule native timers. Catch up
     * after revoking the token so due callbacks cannot reach this peer. */
    sctp_lock_current_clock();
    if (peer->sctp.socket) {
        usrsctp_shutdown(peer->sctp.socket, SHUT_RDWR);
        usrsctp_close(peer->sctp.socket);
        peer->sctp.socket = NULL;
    }
    usrsctp_deregister_address(identity);
    sync_mutex_unlock(&g_sctp_clock_mutex);
}

int sctp_session_init(turbo_dc_peer_t *peer) {
    void *identity = sctp_identity_register(peer);
    if (!identity) {
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_SOCKET,
                          "SCTP callback identity registration failed");
        return -1;
    }
    sync_mutex_lock(&peer->operation_mutex);
    peer->sctp.address = identity;
    sync_mutex_unlock(&peer->operation_mutex);

    /* Socket creation starts the native endpoint's cookie-secret timer. */
    sctp_lock_current_clock();
    usrsctp_register_address(identity);
    struct socket *sock = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP,
                                         sctp_inbound_packet_cb, NULL, 0, identity);
    if (!sock) {
        sync_mutex_unlock(&g_sctp_clock_mutex);
        sctp_session_close(peer);
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_SOCKET, NULL);
        return -1;
    }

    peer->sctp.socket = sock;
    usrsctp_set_non_blocking(sock, 1);
    const int configured = configure_sctp_socket(peer, sock);
    sync_mutex_unlock(&g_sctp_clock_mutex);
    if (configured != 0) {
        sctp_session_close(peer);
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_CONFIG, NULL);
        return -1;
    }
    return 0;
}

int sctp_start_association(turbo_dc_peer_t *peer) {
    struct sockaddr_conn local_addr, remote_addr;

    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sconn_family = AF_CONN;
    local_addr.sconn_port = htons(SCTP_ASSOCIATION_PORT);
    local_addr.sconn_addr = peer->sctp.address;
#ifdef HAVE_SCONN_LEN
    local_addr.sconn_len = sizeof(local_addr);
#endif

    memset(&remote_addr, 0, sizeof(remote_addr));
    remote_addr.sconn_family = AF_CONN;
    remote_addr.sconn_port = htons(SCTP_ASSOCIATION_PORT);
    remote_addr.sconn_addr = peer->sctp.address;
#ifdef HAVE_SCONN_LEN
    remote_addr.sconn_len = sizeof(remote_addr);
#endif

    if (usrsctp_bind(peer->sctp.socket, (struct sockaddr *)&local_addr, sizeof(local_addr)) != 0) {
        TLOG_ERRORF("SCTP bind failed errno={}", errno);
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_BIND, NULL);
        return -1;
    }

    sctp_lock_current_clock();
    const int ret = usrsctp_connect(peer->sctp.socket,
                                    (struct sockaddr *)&remote_addr, sizeof(remote_addr));
    const int connect_error = ret < 0 ? errno : 0;
    sync_mutex_unlock(&g_sctp_clock_mutex);
    if (ret < 0 && connect_error != EINPROGRESS) {
        TLOG_ERRORF("SCTP connect failed ret={} errno={}", ret, connect_error);
        dc_set_peer_error(peer, TURBO_DC_ERROR_SCTP_CONNECT, NULL);
        return -1;
    }

    /* COMM_UP is published by the owner when its queued notification is
     * delivered, not by a status probe of this in-progress connect. */
    return 0;
}
