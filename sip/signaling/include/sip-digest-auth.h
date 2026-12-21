#ifndef TURBO_SIP_DIGEST_AUTH_H
#define TURBO_SIP_DIGEST_AUTH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct sip_message_t;

typedef enum sip_register_auth_algorithm {
    SIP_REGISTER_AUTH_SHA256,
    SIP_REGISTER_AUTH_MD5
} sip_register_auth_algorithm_t;

typedef struct sip_register_auth {
    const char* username;
    const char* realm;
    const char* nonce;
    const char* password;
    sip_register_auth_algorithm_t algorithm;
    int qop_auth;
} sip_register_auth_t;

/* Verify Authorization against the exact configured challenge and the SIP
 * REGISTER target. Return -ENOENT for absent Authorization, -EAGAIN for a
 * different nonce, and -EACCES for invalid credentials or algorithm/qop.
 * A successful qop=auth check returns the authenticated nonce count.
 * The registrar owns nonce expiry, replay exclusion and binding admission. */
int sip_register_verify_digest(const struct sip_message_t* request, const sip_register_auth_t* auth,
                               uint32_t* nonce_count);

#ifdef __cplusplus
}
#endif
#endif
