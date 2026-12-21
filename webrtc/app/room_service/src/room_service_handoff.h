#ifndef TURBO_MEDIA_ROOM_SERVICE_HANDOFF_H
#define TURBO_MEDIA_ROOM_SERVICE_HANDOFF_H

#include "room_service_call_media.h"
#include "turbo_media_call_grant.h"
#include <stdbool.h>

typedef enum {
    HANDOFF_NONE, HANDOFF_DRAINING, HANDOFF_QUEUED, HANDOFF_OFFERED,
    HANDOFF_CONNECTING, HANDOFF_ACTIVE
} room_handoff_state_t;

enum { CUSTOMER_TX, AGENT_TX, CUSTOMER_RX, AGENT_RX, HANDOFF_GRANTS };
enum { HANDOFF_QUEUE_MS = 120000, HANDOFF_OFFER_MS = 10000,
       HANDOFF_CONNECT_MS = 18000, HANDOFF_HEARTBEAT_MS = 15000 };

typedef struct {
    char id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char participant[TURBO_PARTICIPANT_ID_MAX];
    bool bound;
} room_handoff_grant_t;

/* Page ownership only. Availability and wrap-up belong to the ACD. */
typedef struct {
    char agent[TURBO_CALL_CENTER_ENDPOINT_ID_MAX];
    char id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    uint64_t last_seen;
    uint32_t routes;
} room_agent_shift_t;

static inline bool room_shift_expired(const room_agent_shift_t *shift, uint64_t now) {
    return shift->id[0] && now - shift->last_seen >= HANDOFF_HEARTBEAT_MS;
}

typedef enum {
    CONSULT_NONE, CONSULT_OFFERED, CONSULT_CONNECTING, CONSULT_PRIVATE
} room_consult_state_t;

typedef struct {
    room_consult_state_t state;
    char agent[TURBO_CALL_CENTER_ENDPOINT_ID_MAX];
    char offer[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    uint64_t since, last_seen;
    bool published;
    room_handoff_grant_t grants[2]; /* TX, RX */
} room_consult_t;

/* Embedded in a CCXML call. The CCXML owner serializes transitions. The queue
   owns ordering and reservation state, IDs survive queue compaction. */
typedef struct {
    room_handoff_state_t state;
    char queue[TURBO_CALL_CENTER_QUEUE_ID_MAX];
    char customer_entry[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char offer[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char agent[TURBO_CALL_CENTER_ENDPOINT_ID_MAX];
    uint64_t queued_at, offered_at, accepted_at;
    uint64_t last_seen[2];
    bool published[2], ready[2];
    bool rejoining; /* customer parked until fresh muted agent media is confirmed */
    room_handoff_grant_t grants[HANDOFF_GRANTS];
    char customer_offer[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    room_consult_t consult;
} room_handoff_t;

typedef enum {
    HANDOFF_CURRENT, HANDOFF_OFFER_EXPIRED, HANDOFF_CALL_EXPIRED
} room_handoff_expiry_t;

/* Evaluate under the call lock before renewing either endpoint's heartbeat. */
room_handoff_expiry_t room_handoff_expiry(const room_handoff_t *h, uint64_t now);
int room_handoff_enqueue(room_handoff_t *h, room_service_app_server_t *server,
                         const char *queue, int priority, const char *participant, uint64_t now);
int room_handoff_offer(room_handoff_t *h, room_service_app_server_t *server,
                       const char *agent, uint64_t now);
int room_handoff_decline(room_handoff_t *h, room_service_app_server_t *server);
int room_handoff_confirm(room_handoff_t *h, room_service_app_server_t *server, bool agent);
int room_handoff_release(room_handoff_t *h, room_service_app_server_t *server);
bool room_consult_expired(const room_consult_t *c, uint64_t now);
int room_consult_finish(room_handoff_t *h, room_service_app_server_t *server, bool transfer);
enum { ROOM_CONSULT_RESUME = 6, ROOM_CONSULT_TRANSFER };
/* Run with the owning call pinned for SFU I/O. */
int room_consult_media(room_handoff_t *h, room_service_app_server_t *server,
                       const char *route, int action);
/* The caller pins the call with sfu_busy until this synchronous operation
   returns. No queue or CCXML lock is needed for network IO. */
int room_handoff_media(room_handoff_t *h, room_service_app_server_t *server,
                       const char *route, bool bind);
#endif
