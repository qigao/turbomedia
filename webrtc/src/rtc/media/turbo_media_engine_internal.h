#ifndef TURBO_MEDIA_ENGINE_INTERNAL_H
#define TURBO_MEDIA_ENGINE_INTERNAL_H

#include "turbo_media_engine.h"
#include "salts_ice_owner.h"

/* Bind before exposing the context; PeerConnection destroys the media
 * context before the borrowed ICE owner. Standalone media has no path. */
void turbo_media_bind_ice_owner(turbo_media_context_t *ctx, turbo_ice_owner_t *owner);

/* Reuse the one transport handler; disabling drains admitted RTP/RTCP
 * callbacks. Only the external media/control owner changes registration. */
int turbo_media_set_ingress_enabled(turbo_media_context_t *ctx, int enabled);

/* Owner-only negotiation preparation: the track is not visible in ctx until
 * commit. The caller reserves capacity for the whole batch before preparing.
 * Commit does not allocate or invoke application callbacks. */
turbo_media_track_t *turbo_media_prepare_track(turbo_media_context_t *ctx,
    const turbo_media_track_config_t *config);
void turbo_media_commit_prepared_track(turbo_media_track_t *track);
void turbo_media_discard_prepared_track(turbo_media_track_t *track);

/* Notification belongs to the track lifetime, not a borrowed pointer history. */
int turbo_media_mark_remote_track_notified(turbo_media_track_t *track);

#endif
