#ifndef TURBO_MEDIA_GB28181_REGISTRY_H
#define TURBO_MEDIA_GB28181_REGISTRY_H

#include "gb28181.h"

enum {
    GB28181_MAX_DEVICES = 32,
    GB28181_MAX_CHANNELS = 64
};

typedef struct gb28181_registry gb28181_registry_t;

/* All operations are serialized by one SIP owner. Timestamps use one monotonic
 * clock. The host authenticates REGISTER and supplies a nonzero peer route
 * unique to its admission. The registry owns its records and holds no I/O. */
gb28181_registry_t* gb28181_registry_create(uint32_t keepalive_timeout_ms);
void gb28181_registry_destroy(gb28181_registry_t* registry);
int gb28181_registry_register(gb28181_registry_t* registry, const char* id, uint64_t route,
                              unsigned expires_seconds, uint64_t now_ms);

/* Use in the SIP agent's REGISTER callback after the host has authenticated
 * the requested binding, including ordering of REGISTER updates. Pass NULL
 * as authenticated_id to reply 403. The host can instead issue its challenge
 * before calling here. A 200 commits the binding before transport delivery,
 * so a retransmitted response reports the same binding after send failure. */
int gb28181_registry_reply_register(gb28181_registry_t* registry,
                                    const struct sip_message_t* request,
                                    struct sip_uas_transaction_t* transaction,
                                    const char* authenticated_id, uint64_t route,
                                    uint64_t now_ms, void* context);
int gb28181_registry_keepalive(gb28181_registry_t* registry, uint64_t route,
                               const gb28181_manscdp_t* message, uint64_t now_ms);

/* Schedule correlation before sending the Catalog query. Start a new query to
 * discard an incomplete one after its timeout or transport failure. Each page
 * shares the query SN and SumNum. Publish the directory only after every item
 * arrives. A successful page may still leave the directory pending. Use fresh
 * serials in increasing uint32_t order, allowing wrap, for each bound device. */
int gb28181_registry_query(gb28181_registry_t* registry, const char* id, uint32_t serial,
                           uint32_t timeout_ms, uint64_t now_ms);
int gb28181_registry_catalog(gb28181_registry_t* registry, uint64_t route,
                             const gb28181_manscdp_t* message, uint64_t now_ms);

/* Handle an admitted device MESSAGE on the registry owner. Successful pages
 * and heartbeats receive 200. Messages for expired or different routes and
 * late or invalid pages receive a final SIP rejection. */
int gb28181_registry_reply_message(gb28181_registry_t* registry,
                                   const struct sip_message_t* request,
                                   struct sip_uas_transaction_t* transaction,
                                   uint64_t route, uint64_t now_ms, void* context);

/* Return the current route for a registered device or an online channel in its
 * last complete catalog. The caller supplies the parent device ID explicitly. */
int gb28181_registry_lookup(gb28181_registry_t* registry, const char* id, const char* channel_id,
                            uint64_t now_ms, uint64_t* route);

#endif
