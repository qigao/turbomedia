#ifndef TURBO_MEDIA_ROOM_SERVICE_QUEUE_H
#define TURBO_MEDIA_ROOM_SERVICE_QUEUE_H

#include "turbo_room_service.h"

typedef enum {
    ROOM_CLAIM_QUEUE_LEASE,
    ROOM_CLAIM_CCXML
} room_claim_owner_t;

/* Set once before publishing the service. The app owns the configured
   room ID for the service lifetime. Room-wide capture must never mix calls. */
void room_service_protect_call_room(turbo_room_service_t *service, const char *room_id);
int room_service_call_room_protected(const turbo_room_service_t *service, const char *room_id);

/* Both entries acquire their owner under the queue mutex. CCXML commits or
   rolls back its own pair after the call's media operations have settled. */
int room_service_claim_queue_match(turbo_room_service_t *service, const char *queue_id,
                                   room_claim_owner_t owner,
                                   turbo_call_center_queue_match_summary_t *summary);

/* The CCXML owner holds its call mutex from selection through reservation.
   Queue order is global. Never keep a pointer into the compacting ACD. */
int room_service_peek_queues(turbo_room_service_t *service, const char *const *queues,
                             int count, turbo_call_center_queue_side_t side,
                             turbo_call_center_queue_entry_summary_t *summary);

/* ACD state survives sign-out. Bound new identities added by signed shifts. */
enum { ROOM_SHIFT_IDENTITY_LIMIT = 4096 };

typedef enum {
    ROOM_CONSULT_RESERVE, ROOM_CONSULT_CANCEL, ROOM_CONSULT_COMMIT
} room_consult_action_t;

/* The CCXML owner pins both shifts. No queue entry or additional allocation
   is required. A conflicting state leaves both seats unchanged. */
int room_service_consult_transition(turbo_room_service_t *service, const char *primary,
                                    const char *target, room_consult_action_t action);

/* Desk availability transitions are serialized with queue claims. A positive
   result means the requested transition conflicts with the current state. */
typedef enum {
    ROOM_SHIFT_SIGN_IN, ROOM_SHIFT_PAUSE, ROOM_SHIFT_RESUME,
    ROOM_SHIFT_AFTER_CALL, ROOM_SHIFT_FINISH, ROOM_SHIFT_SIGN_OUT
} room_shift_action_t;

int room_service_shift_transition(turbo_room_service_t *service, const char *agent,
                                  room_shift_action_t action,
                                  turbo_call_center_agent_state_t *result);

#endif
