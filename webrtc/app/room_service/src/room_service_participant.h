#ifndef TURBO_MEDIA_ROOM_SERVICE_PARTICIPANT_H
#define TURBO_MEDIA_ROOM_SERVICE_PARTICIPANT_H

#include "turbo_room_service.h"

/* Match the nonzero call generation under the same lock as the mutation. */
int room_service_remove_participant_for_call(
    turbo_room_service_t *service, const char *room_id, const char *participant_id,
    uint64_t call_generation);
int room_service_set_session_state_for_call(
    turbo_room_service_t *service, const char *room_id, const char *participant_id,
    uint64_t call_generation, turbo_participant_session_state_t session_state);

#endif
