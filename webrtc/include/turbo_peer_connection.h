/**
 * @file turbo_peer_connection.h
 * @brief High-level WebRTC Peer Connection API
 *
 * simple facade that orchestrates ICE, DataChannels, Media, and SDP.
 */

#ifndef TURBO_PEER_CONNECTION_H
#define TURBO_PEER_CONNECTION_H

#include "turbo_media_engine.h"
#include "turbo_datachannel.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct turbo_peer_connection_s turbo_peer_connection_t;

typedef enum {
    TURBO_PEER_STATE_NEW,
    TURBO_PEER_STATE_CONNECTING,
    TURBO_PEER_STATE_CONNECTED,
    TURBO_PEER_STATE_DISCONNECTED,
    TURBO_PEER_STATE_FAILED,
    TURBO_PEER_STATE_CLOSED
} turbo_peer_state_t;

/* Notifications borrow the peer and its media registry until return.
 * They may configure published tracks, but cannot synchronously change the
 * track registry, run SDP/ICE signaling transactions, or retire borrowed
 * objects. The external control owner performs those operations after return. */
typedef struct {
    void (*on_state_change)(turbo_peer_connection_t *pc, turbo_peer_state_t state, void *user_data);
    void (*on_track)(turbo_peer_connection_t *pc, turbo_media_track_t *track, void *user_data);
    void (*on_datachannel)(turbo_peer_connection_t *pc, turbo_dc_channel_t *channel, void *user_data);
    
    /* SDP/Signaling callbacks */
    void (*on_ice_candidate)(turbo_peer_connection_t *pc, const char *candidate, void *user_data);
} turbo_peer_callbacks_t;

typedef struct {
    /* ICE Configuration */
    const char **stun_servers;
    int stun_server_count;
    const char **turn_servers; /* format: "turn:user:pass@host:port" */
    int turn_server_count;
    int allow_loopback;
    int disable_datachannel;
    
    /* Options */
    void *user_data;
} turbo_peer_config_t;

/**
 * Create a new PeerConnection
 */
TURBO_MEDIA_API turbo_peer_connection_t *turbo_peer_connection_create(
    const turbo_peer_config_t *config,
    const turbo_peer_callbacks_t *callbacks
);


/**
 * Destroy PeerConnection on the external control owner.
 * Returns 0 after destruction (or NULL), -1 if called on the DataChannel
 * owner, from a synchronous notification borrowing this peer, or during
 * an existing media/peer retirement. Rejected retirement
 * leaves peer ownership with the caller. A successful retirement drains ICE
 * callbacks and accepted sends before destroying the Media/DataChannel
 * objects they can borrow. The caller must serialize external control work.
 */
TURBO_MEDIA_API int turbo_peer_connection_destroy(turbo_peer_connection_t *pc);

/**
 * Add a media track
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_peer_connection_add_track(
    turbo_peer_connection_t *pc,
    turbo_rtc_media_track_type_t type,
    turbo_media_direction_t direction
);

/**
 * Add a media track with explicit codec and media parameters.
 */
TURBO_MEDIA_API turbo_media_track_t *turbo_peer_connection_add_track_ex(
    turbo_peer_connection_t *pc,
    const turbo_media_track_config_t *config
);

/**
 * Add a DataChannel
 */
TURBO_MEDIA_API turbo_dc_channel_t *turbo_peer_connection_create_datachannel(
    turbo_peer_connection_t *pc,
    const char *label,
    const turbo_dc_channel_config_t *config
);

/**
 * Create SDP Offer
 * @param sdp_out Buffer to store SDP
 * @param max_len Size of buffer
 * @return 0 on success
 */
TURBO_MEDIA_API int turbo_peer_connection_create_offer(
    turbo_peer_connection_t *pc,
    char *sdp_out,
    size_t max_len
);

/**
 * Start a new ICE generation while retaining gathered local candidates.
 *
 * Call turbo_peer_connection_create_offer() after this succeeds and signal
 * that offer to the remote peer. The existing DTLS/SRTP session is retained
 * and is rebound to the newly selected ICE pair.
 *
 * @return 0 on success, negative on invalid state or allocation failure
 */
TURBO_MEDIA_API int turbo_peer_connection_restart_ice(
    turbo_peer_connection_t *pc
);

/**
 * Create SDP Answer (after setting remote description)
 */
TURBO_MEDIA_API int turbo_peer_connection_create_answer(
    turbo_peer_connection_t *pc,
    char *sdp_out,
    size_t max_len
);

/**
 * Set Remote Description (SDP)
 * @param type "offer" or "answer"
 * @param sdp SDP string
 *
 * Rejection before ICE admission leaves negotiated transport/track parameters
 * intact. If an owner fails after ICE has committed, the peer transitions to
 * FAILED and retires its transport; destroy it rather than retry negotiation.
 * The application serializes SDP/ICE signaling and registry operations on
 * the external control owner. Attempts from the DataChannel owner or a
 * callback borrowing this peer are rejected before changing signaling state.
 * Track callbacks may still configure the published tracks.
 * Network RTP/RTCP delivery is paused and drained through publication and
 * track notification without replacing the registered handler or its context.
 * Packets arriving while delivery is paused are dropped.
 */
TURBO_MEDIA_API int turbo_peer_connection_set_remote_description(
    turbo_peer_connection_t *pc,
    const char *type,
    const char *sdp
);

/**
 * Add remote ICE candidate
 */
TURBO_MEDIA_API int turbo_peer_connection_add_ice_candidate(
    turbo_peer_connection_t *pc,
    const char *candidate
);

enum {
    TURBO_ICE_SDPFRAG_REJECTED = -1,
    TURBO_ICE_SDPFRAG_TERMINAL = -2
};

/**
 * Apply a WHIP/WHEP trickle ICE SDP fragment.
 *
 * The fragment may contain candidates only, or a complete new ICE
 * ufrag/password pair followed by candidates. A changed credential pair starts
 * a remote-initiated ICE restart while retaining the negotiated DTLS/SRTP
 * session.
 *
 * @return 1 if a new ICE generation was applied, 0 for same-generation
 *         admission (including end-of-candidates), REJECTED if admission
 *         failed without committing credentials/candidates, TERMINAL if
 *         the peer is closing or failed after commit. An explicit candidate
 *         ufrag must match the admitted generation. Callers authorize
 *         untagged candidates and whole-credential changes using signaling
 *         generation/ETag. No new checks start before the batch commits.
 */
TURBO_MEDIA_API int turbo_peer_connection_apply_remote_ice_sdpfrag(
    turbo_peer_connection_t *pc,
    const char *sdpfrag,
    size_t sdpfrag_len
);

/**
 * Build the local ICE SDP fragment for the current generation.
 *
 * @return generated byte count, or a negative value on failure
 */
TURBO_MEDIA_API int turbo_peer_connection_create_local_ice_sdpfrag(
    turbo_peer_connection_t *pc,
    char *sdpfrag_out,
    size_t max_len
);

/**
 * Run one PeerConnection control and media progress pass on the external
 * control owner. The ICE and DataChannel transport owners drive their own I/O.
 * This call may wait for synchronous owner operations.
 *
 * Call regularly for handshake admission, SCTP progress, RTCP, TWCC and
 * jitter-buffer playout. Do not independently drive the borrowed media
 * context's timers. Returns 0 after a pass, -1 if control admission is
 * rejected or ICE check scheduling fails. Calls from this peer's runtime
 * owner or borrowed notification are rejected before any progress.
 */
TURBO_MEDIA_API int turbo_peer_connection_poll(turbo_peer_connection_t *pc);

/**
 * Get internal context handles (for advanced usage)
 */
TURBO_MEDIA_API turbo_media_context_t *turbo_peer_connection_get_media_context(turbo_peer_connection_t *pc);
TURBO_MEDIA_API turbo_dc_peer_t *turbo_peer_connection_get_dc_peer(turbo_peer_connection_t *pc);

#ifdef __cplusplus
}
#endif

#endif /* TURBO_PEER_CONNECTION_H */
