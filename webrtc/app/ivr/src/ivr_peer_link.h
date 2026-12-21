#ifndef TURBO_MEDIA_IVR_PEER_LINK_H
#define TURBO_MEDIA_IVR_PEER_LINK_H

#include "ivr_media_state.h"
#include "turbo_peer_connection.h"

/* One PeerConnection attempt. Both transport owners hold their callback
 * lock across the decision and commit, then deliver the notification outside
 * the lock. Only starting another attempt can reopen a terminal link. */
static inline int ivr_peer_link_live(ivr_media_link_state_t link) {
    return link == IVR_MEDIA_LINK_CONNECTING || link == IVR_MEDIA_LINK_CONNECTED;
}

static inline int ivr_peer_link_update(ivr_media_link_state_t *link, turbo_peer_state_t peer,
                                       int *error) {
    if (!ivr_peer_link_live(*link)) return 0;
    switch (peer) {
    case TURBO_PEER_STATE_CONNECTED:
        if (*link == IVR_MEDIA_LINK_CONNECTED) return 0;
        *link = IVR_MEDIA_LINK_CONNECTED;
        *error = IVR_MEDIA_ERROR_NONE;
        return 1;
    case TURBO_PEER_STATE_FAILED:
        *link = IVR_MEDIA_LINK_FAILED;
        *error = IVR_MEDIA_ERROR_PEER_FAILED;
        return 1;
    case TURBO_PEER_STATE_DISCONNECTED:
        *link = IVR_MEDIA_LINK_DISCONNECTED;
        *error = IVR_MEDIA_ERROR_NONE;
        return 1;
    case TURBO_PEER_STATE_CLOSED:
        *link = IVR_MEDIA_LINK_CLOSED;
        *error = IVR_MEDIA_ERROR_STOPPED;
        return 1;
    default:
        return 0;
    }
}

static inline int ivr_peer_link_expire(ivr_media_link_state_t *link, uint64_t started,
                                       uint64_t now, uint64_t timeout) {
    if (*link != IVR_MEDIA_LINK_CONNECTING || now - started < timeout) return 0;
    *link = IVR_MEDIA_LINK_FAILED;
    return 1;
}

#endif
