#ifndef TURBO_MEDIA_IVR_ROOM_REVOCATION_H
#define TURBO_MEDIA_IVR_ROOM_REVOCATION_H

#include "ivr_whep_transport.h"
#include "ivr_whip_transport.h"

/* RoomService has confirmed that the SFU removed this generation. Retire
 * only its remote resource location. The owner must still destroy the
 * local transport to join callbacks and release the peer. */
void ivr_whep_room_revoked(ivr_whep_transport_t *rx, const ivr_call_ref_t *call);
void ivr_whip_room_revoked(ivr_whip_transport_t *tx, const ivr_call_ref_t *call);

#endif
