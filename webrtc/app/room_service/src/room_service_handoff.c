#include "room_service_handoff.h"
#include "room_service_queue.h"

#include <core/fmt.h>
#include <string.h>

room_handoff_expiry_t room_handoff_expiry(const room_handoff_t *h, uint64_t now) {
    if (h->state < HANDOFF_QUEUED) return HANDOFF_CURRENT;
    /* A lost customer or queue timeout ends the call even if the ringing
       lease also elapsed. Only an expired offer by itself leaves it queued. */
    if (now - h->last_seen[0] >= HANDOFF_HEARTBEAT_MS ||
        (h->state <= HANDOFF_OFFERED && now - h->queued_at >= HANDOFF_QUEUE_MS) ||
        ((h->state == HANDOFF_CONNECTING || h->rejoining) && now - h->accepted_at >= HANDOFF_CONNECT_MS) ||
        (h->state == HANDOFF_ACTIVE && now - h->last_seen[1] >= HANDOFF_HEARTBEAT_MS))
        return HANDOFF_CALL_EXPIRED;
    if (h->state == HANDOFF_OFFERED && now - h->offered_at >= HANDOFF_OFFER_MS)
        return HANDOFF_OFFER_EXPIRED;
    return HANDOFF_CURRENT;
}

int room_handoff_enqueue(room_handoff_t *h, room_service_app_server_t *server,
                         const char *queue, int priority, const char *participant, uint64_t now) {
    if (turbo_media_generate_id(h->customer_entry) != 0) return -1;
    const turbo_call_center_queue_entry_config_t entry = {
        queue, TURBO_CALL_CENTER_QUEUE_CALLER, h->customer_entry, participant, priority
    };
    if (turbo_room_service_enqueue_call_center_queue_entry(
            room_service_app_server_get_service(server), &entry) != 0) return -1;
    /* ACD validated the identifier. Pin its value across offer rollback,
       queue compaction and asynchronous media cleanup. */
    memcpy(h->queue, queue, strlen(queue) + 1u);
    h->state = HANDOFF_QUEUED;
    h->queued_at = h->last_seen[0] = now;
    return 0;
}

int room_handoff_offer(room_handoff_t *h, room_service_app_server_t *server,
                       const char *agent, uint64_t now) {
    turbo_room_service_t *service = room_service_app_server_get_service(server);
    const char *queue = h->queue;
    char offer[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    if (turbo_media_generate_id(offer) != 0) return -1;
    const turbo_call_center_queue_entry_config_t entry = {
        queue, TURBO_CALL_CENTER_QUEUE_CALLEE, offer, agent, 0
    };
    if (turbo_room_service_enqueue_call_center_queue_entry(service, &entry) != 0) return -1;
    turbo_call_center_queue_match_summary_t match;
    const int rc = room_service_claim_queue_match(service, queue, ROOM_CLAIM_CCXML, &match);
    if (rc != 0 || !match.matched || strcmp(match.caller.entry_id, h->customer_entry) != 0 ||
        strcmp(match.callee.entry_id, offer) != 0) {
        if (rc == 0 && match.matched && turbo_room_service_rollback_call_center_queue_match(
                service, queue, match.caller.entry_id, match.callee.entry_id) != 0) return -1;
        if (turbo_room_service_remove_call_center_queue_entry(
                service, queue, TURBO_CALL_CENTER_QUEUE_CALLEE, offer) != 0) return -1;
        return -1;
    }
    memcpy(h->offer, offer, sizeof(offer));
    memcpy(h->agent, agent, strlen(agent) + 1u);
    h->offered_at = h->last_seen[1] = now;
    h->state = HANDOFF_OFFERED;
    return 0;
}

int room_handoff_decline(room_handoff_t *h, room_service_app_server_t *server) {
    turbo_room_service_t *service = room_service_app_server_get_service(server);
    const char *queue = h->queue;
    if (turbo_room_service_rollback_call_center_queue_match(
            service, queue, h->customer_entry, h->offer) != 0) return -1;
    h->state = HANDOFF_QUEUED;
    if (turbo_room_service_remove_call_center_queue_entry(
            service, queue, TURBO_CALL_CENTER_QUEUE_CALLEE, h->offer) != 0) return -1;
    h->offer[0] = h->agent[0] = '\0';
    return 0;
}

int room_handoff_confirm(room_handoff_t *h, room_service_app_server_t *server, bool agent) {
    h->ready[agent] = true;
    if (!h->ready[!agent]) return 0;
    if (turbo_room_service_complete_call_center_queue_match(
            room_service_app_server_get_service(server),
            h->queue,
            h->customer_entry, h->offer) != 0) return -1;
    h->state = HANDOFF_ACTIVE;
    return 0;
}

int room_handoff_release(room_handoff_t *h, room_service_app_server_t *server) {
    turbo_room_service_t *service = room_service_app_server_get_service(server);
    if (h->state == HANDOFF_ACTIVE) {
        if (h->consult.state && room_consult_finish(h, server, false)) return -1;
        if (room_service_shift_transition(service, h->agent, ROOM_SHIFT_AFTER_CALL, NULL) != 0)
            return -1;
    } else {
        if ((h->state == HANDOFF_OFFERED || h->state == HANDOFF_CONNECTING) &&
            room_handoff_decline(h, server) != 0) return -1;
        if (h->state == HANDOFF_QUEUED && turbo_room_service_remove_call_center_queue_entry(
                service, h->queue,
                TURBO_CALL_CENTER_QUEUE_CALLER, h->customer_entry) != 0) return -1;
    }
    *h = (room_handoff_t){0};
    return 0;
}

bool room_consult_expired(const room_consult_t *c, uint64_t now) {
    switch (c->state) {
    case CONSULT_OFFERED: return now - c->since >= HANDOFF_OFFER_MS;
    case CONSULT_CONNECTING: return now - c->since >= HANDOFF_CONNECT_MS;
    case CONSULT_PRIVATE: return now - c->last_seen >= HANDOFF_HEARTBEAT_MS;
    default: return false;
    }
}

int room_consult_finish(room_handoff_t *h, room_service_app_server_t *server, bool transfer) {
    room_consult_t *c = &h->consult;
    if (room_service_consult_transition(room_service_app_server_get_service(server),
            h->agent, c->agent, transfer ? ROOM_CONSULT_COMMIT : ROOM_CONSULT_CANCEL)) return -1;
    if (transfer) {
        if (!h->customer_offer[0]) memcpy(h->customer_offer, h->offer, sizeof(h->offer));
        memcpy(h->agent, c->agent, sizeof(h->agent));
        memcpy(h->offer, c->offer, sizeof(h->offer));
        h->grants[AGENT_TX] = c->grants[0];
        h->grants[AGENT_RX] = c->grants[1];
        h->last_seen[1] = c->last_seen;
    }
    *c = (room_consult_t){0};
    return 0;
}

static int update_grant(room_service_app_server_t *server, const char *route,
                        room_handoff_grant_t *grant, bool bind, const char *source) {
    if (bind) {
        if (turbo_media_generate_id(grant->id) != 0) return -1;
        const int n = fmt(grant->participant, sizeof(grant->participant), "rtc-desk-{}", grant->id);
        if (n <= 0 || (size_t)n >= sizeof(grant->participant)) return -1;
    } else if (!grant->bound) return 0;
    const int rc = room_service_update_call_media_grant(server, route,
        room_service_app_server_get_config(server)->ccxml_room_id, grant->participant,
        grant->id, bind, source);
    /* A lost reply can mean a committed bind. Preserve the ID for cleanup. */
    if (bind && rc != ROOM_SERVICE_CALL_MEDIA_REJECTED) grant->bound = true;
    if (rc != 0) return rc;
    grant->bound = bind;
    return 0;
}

static int revoke_pair(room_service_app_server_t *server, const char *route,
                       room_handoff_grant_t *tx, room_handoff_grant_t *rx) {
    if (update_grant(server, route, rx, false, NULL)) return -1;
    return update_grant(server, route, tx, false, NULL);
}

int room_consult_media(room_handoff_t *h, room_service_app_server_t *server,
                       const char *route, int action) {
    room_handoff_grant_t *pair = h->consult.grants;
    if (!action) {
        /* The candidate hears only its own muted probe before private routing. */
        if (update_grant(server, route, pair, true, NULL) ||
            update_grant(server, route, pair + 1, true, pair->id)) {
            if (revoke_pair(server, route, pair, pair + 1)) return -1;
            return ROOM_SERVICE_CALL_MEDIA_REJECTED;
        }
        return 0;
    }
    if (action == CALL_SWITCH_REJOIN) {
        char subject[2 + 4 * TURBO_MEDIA_CALL_GRANT_ID_SIZE];
        const int n = fmt(subject, sizeof(subject), "{}.{}.{}.{}.{}", action,
            h->grants[CUSTOMER_TX].id, h->grants[CUSTOMER_RX].id,
            h->grants[AGENT_TX].id, h->grants[AGENT_RX].id);
        if (n != (int)sizeof(subject) - 1) return -1;
        return room_service_switch_call_media(server, route, h->grants[CUSTOMER_RX].participant, subject);
    }
    if (action == ROOM_CONSULT_RESUME && h->consult.state != CONSULT_PRIVATE)
        return revoke_pair(server, route, pair, pair + 1) ? -1 : 0;

    const int transition = action == CALL_SWITCH_CONSULT ? CALL_SWITCH_CONSULT : CALL_SWITCH_PARK;
    char subject[2 + 6 * TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    const int n = fmt(subject, sizeof(subject), "{}.{}.{}.{}.{}.{}.{}", transition,
        h->grants[CUSTOMER_TX].id, h->grants[CUSTOMER_RX].id,
        h->grants[AGENT_TX].id, h->grants[AGENT_RX].id, pair[0].id, pair[1].id);
    if (n != (int)sizeof(subject) - 1) return -1;
    const int rc = room_service_switch_call_media(server, route, h->grants[CUSTOMER_RX].participant, subject);
    if (transition == CALL_SWITCH_CONSULT) return rc;

    /* Park before retiring both pairs. Never route delayed private RTP to
       the customer. Keep every partially bound grant in the call for teardown. */
    room_handoff_grant_t *tx = &h->grants[AGENT_TX], *rx = &h->grants[AGENT_RX];
    if (rc || revoke_pair(server, route, tx, rx) || revoke_pair(server, route, pair, pair + 1)) return -1;
    if (action == ROOM_CONSULT_TRANSFER) {
        tx = pair;
        rx = pair + 1;
    }
    if (update_grant(server, route, tx, true, NULL) ||
        update_grant(server, route, rx, true, tx->id)) return -1;
    return 0;
}

int room_handoff_media(room_handoff_t *h, room_service_app_server_t *server,
                       const char *route, bool bind) {
    if (!bind && revoke_pair(server, route, h->consult.grants, h->consult.grants + 1)) return -1;
    for (int i = 0; i < HANDOFF_GRANTS; ++i) {
        const int index = bind ? i : HANDOFF_GRANTS - 1 - i;
        const char *source = NULL;
        if (bind && index == CUSTOMER_RX) source = h->grants[AGENT_TX].id;
        if (bind && index == AGENT_RX) source = h->grants[CUSTOMER_TX].id;
        if (update_grant(server, route, &h->grants[index], bind, source)) return -1;
    }
    return 0;
}
