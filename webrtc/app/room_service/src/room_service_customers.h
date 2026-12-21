#ifndef ROOM_SERVICE_CUSTOMERS_H
#define ROOM_SERVICE_CUSTOMERS_H

#include "room_service/server.h"
#include "turbo_media_call_grant.h"
#include <json_parser.h>
#include <threads/threads.h>
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
#include <file/fs.h>
int room_customer_test_fsync(file_t journal);
#endif

typedef struct room_customer_store room_customer_store;
enum { ROOM_CUSTOMER_CDR_LIMIT = 8192 };

/* Stored inline with the interaction, including across a transfer. Zero
   revision means absent. Keep the worst-case escaped row below 768 bytes. */
enum { ROOM_TICKET_TITLE_BYTES = 72 };
typedef struct {
    char title[ROOM_TICKET_TITLE_BYTES + 1];
    uint32_t revision;
    bool resolved;
} room_ticket;

/* Owned by one admitted call under ccxml_mutex. The directory is immutable
 * until all calls have ended. Never retain the incoming phone number. */
typedef struct {
    const json_value_t *profile;
    room_ticket ticket;
    const char *channel, *match;
    char id[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
    char agent[TURBO_CALL_CENTER_ENDPOINT_ID_MAX];
    uint64_t started_at, started_ms, queued_ms, answered_ms, stopped_ms;
    const char *outcome;
    size_t record_number; /* One-based journal position after submission. */
} room_interaction;

room_customer_store *room_customers_open(const room_service_app_config_t *config);
/* Stop admission first. Join before freeing the store. On join failure
 * the caller retains ownership and can repeat close. */
int room_customers_close(room_customer_store **store);
/* A NULL store creates the same call identity without reserving a journal row. */
int room_customer_begin(room_customer_store *store, room_interaction *call,
                        const char *sip_number, const char *rtc_id);
void room_customer_cancel(room_customer_store *store, room_interaction *call);
/* Called under ccxml_mutex. The first call transfers an owned row to the
 * writer. Poll with the same interaction until durable (0) or failed (-1).
 * A positive result pins this call slot, including during shutdown. */
int room_customer_finish(room_customer_store *store, room_interaction *call);
/* Under the call lock. Invalid payload -1, stale revision 1, applied 0. */
int room_ticket_update(room_ticket *ticket, const json_value_t *input);
/* For a present ticket only. Caller releases with json_serialize_free. */
char *room_ticket_json(const room_ticket *ticket);

/* Totals cover only the immutable, durable prefix of this room's journal.
   Connected is independent of the terminal outcome (e.g. timeout). */
typedef struct {
    size_t calls, sip, connected, answered, abandoned, ivr, timeout, failed, shutdown;
    size_t tickets_open, tickets_resolved;
    uint64_t queue_ms, talk_ms;
} room_customer_totals;

int room_customers_totals(room_customer_store *store, room_customer_totals *out);
/* Free the returned UTF-8 JSON with json_serialize_free. */
char *room_customer_summary(room_customer_store *store, const room_interaction *call);
#endif
