#ifndef TURBO_MEDIA_ENGINE_INTERNAL_H
#define TURBO_MEDIA_ENGINE_INTERNAL_H

#include "turbo_media_engine.h"
#include "salts_ice_owner.h"

/* Bind before exposing the context; PeerConnection destroys the media
 * context before the borrowed ICE owner. Standalone media has no path. */
void turbo_media_bind_ice_owner(turbo_media_context_t *ctx, turbo_ice_owner_t *owner);

#endif
