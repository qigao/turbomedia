#ifndef TURBO_MEDIA_ENGINE_INTERNAL_H
#define TURBO_MEDIA_ENGINE_INTERNAL_H

#include "turbo_media_engine.h"
#include "salts_ice_owner.h"

/* Bind before exposing the context; PeerConnection destroys the media
 * context before the borrowed ICE owner. Standalone media has no path. */
void turbo_media_bind_ice_owner(turbo_media_context_t *ctx, turbo_ice_owner_t *owner);

/* The public destroy and enclosing PeerConnection use the same exclusive
 * retirement transaction. The latter drains its own callbacks between begin
 * and finish, while the media context is still alive and admission closed.
 * A successful begin must be followed by exactly one finish. */
int turbo_media_begin_destroy(turbo_media_context_t *ctx);
void turbo_media_finish_destroy(turbo_media_context_t *ctx);

/* DTLS owner installs SRTP and activates receive tracks in one lifetime lease. */
int turbo_media_activate_receive_tracks(turbo_media_context_t *ctx);

/* Owner-only negotiation preparation: the track is not visible in ctx until
 * commit. The caller reserves capacity for the whole batch before preparing.
 * Commit does not allocate or invoke application callbacks. */
turbo_media_track_t *turbo_media_prepare_track(turbo_media_context_t *ctx,
    const turbo_media_track_config_t *config);
void turbo_media_discard_prepared_track(turbo_media_track_t *track);

/* Called inside the DataChannel owner's SDP commit. Apply metadata,
 * publish the detached track, and claim notification without nested
 * dispatch, allocation or application callbacks. */
int turbo_media_publish_remote_track(turbo_media_track_t *track, uint8_t payload_type,
    int transport_cc_ext_id, uint32_t remote_ssrc, int prepared, int notify);

#endif
