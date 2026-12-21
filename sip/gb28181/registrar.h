#ifndef TURBO_MEDIA_GB28181_REGISTRAR_H
#define TURBO_MEDIA_GB28181_REGISTRAR_H

#include "registry.h"

typedef struct gb28181_registrar gb28181_registrar_t;

typedef enum gb28181_digest_profile {
    GB28181_DIGEST_SHA256_AUTH,
    GB28181_DIGEST_MD5_AUTH,
    GB28181_DIGEST_MD5_LEGACY
} gb28181_digest_profile_t;

typedef struct gb28181_account {
    const char* device_id;
    const char* password;
    gb28181_digest_profile_t digest;
} gb28181_account_t;

/* Copies the configured accounts and realm. The registry is borrowed.
 * Run on the registry owner with the same monotonic clock. Digests are
 * scoped to the admitted peer route and expire after nonce_lifetime_ms.
 * MD5 requires explicit profile selection for each configured device. */
gb28181_registrar_t* gb28181_registrar_create(gb28181_registry_t* registry, const char* realm,
                                              uint32_t nonce_lifetime_ms,
                                              const gb28181_account_t* accounts, size_t count);
void gb28181_registrar_destroy(gb28181_registrar_t* registrar);

/* Call in onregister after the host has checked the target domain and
 * selected the received peer route. The registrar owns challenge handling
 * and REGISTER order for the configured device IDs. */
int gb28181_registrar_reply(gb28181_registrar_t* registrar, const struct sip_message_t* request,
                            struct sip_uas_transaction_t* transaction, uint64_t route,
                            uint64_t now_ms, void* context);

#endif
