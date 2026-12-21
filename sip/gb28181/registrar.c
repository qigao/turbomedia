#include "registrar.h"
#include "sip-digest-auth.h"
#include "sip-message.h"
#include "sip-uas.h"
#include "wire.h"

#include <core/fmt.h>
#include <crypto/symmetric.h>
#include <errno.h>
#include <stdlib.h>

enum {
    REALM_BYTES = 64,
    PASSWORD_BYTES = 256,
    CALL_ID_BYTES = 128,
    NONCE_RANDOM_BYTES = 16,
    PENDING_NONCE_SLOTS = 4
};

struct pending_nonce {
    char nonce[NONCE_RANDOM_BYTES * 2 + 1];
    uint64_t route;
    uint64_t deadline;
    uint64_t issued_seq;
    int used;
};

struct registrar_account {
    char id[GB28181_ID_LENGTH + 1];
    tstr password;
    gb28181_digest_profile_t profile;
    char nonce[NONCE_RANDOM_BYTES * 2 + 1];
    uint64_t nonce_route;
    uint64_t nonce_deadline;
    uint32_t nonce_count;
    int nonce_used;
    struct pending_nonce pending[PENDING_NONCE_SLOTS];
    uint64_t next_issue_seq;
    char call_id[CALL_ID_BYTES];
    uint32_t cseq;
};

struct gb28181_registrar {
    gb28181_registry_t* registry;
    char realm[REALM_BYTES];
    uint32_t nonce_lifetime;
    uint64_t now;
    struct registrar_account accounts[GB28181_MAX_DEVICES];
    size_t count;
};

static int valid_realm(const char* value)
{
    if (!value || !*value || strlen(value) >= REALM_BYTES) return 0;
    for (const char* p = value; *p; ++p) {
        if (!((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= 'a' && *p <= 'z') || *p == '.' || *p == '-' || *p == '_')) return 0;
    }
    return 1;
}

gb28181_registrar_t* gb28181_registrar_create(gb28181_registry_t* registry, const char* realm,
                                              uint32_t lifetime, const gb28181_account_t* accounts,
                                              size_t count)
{
    if (!registry || !valid_realm(realm) || !lifetime || !accounts ||
        !count || count > GB28181_MAX_DEVICES) return NULL;
    gb28181_registrar_t* registrar = calloc(1, sizeof(*registrar));
    if (!registrar) return NULL;
    registrar->registry = registry;
    memcpy(registrar->realm, realm, strlen(realm) + 1);
    registrar->nonce_lifetime = lifetime;
    for (size_t i = 0; i < count; ++i) {
        const gb28181_account_t* source = &accounts[i];
        if (!gb28181_fixed_id(source->device_id) || !source->password || !source->password[0] ||
            strlen(source->password) >= PASSWORD_BYTES ||
            (source->digest != GB28181_DIGEST_SHA256_AUTH && source->digest != GB28181_DIGEST_MD5_AUTH &&
             source->digest != GB28181_DIGEST_MD5_LEGACY)) {
            gb28181_registrar_destroy(registrar);
            return NULL;
        }
        for (size_t j = 0; j < i; ++j) {
            if (!strcmp(source->device_id, registrar->accounts[j].id)) {
                gb28181_registrar_destroy(registrar);
                return NULL;
            }
        }
        struct registrar_account* account = &registrar->accounts[i];
        account->password = tstr_from_v(vstr_from_cstr(source->password));
        if (!account->password) {
            gb28181_registrar_destroy(registrar);
            return NULL;
        }
        memcpy(account->id, source->device_id, sizeof(account->id));
        account->profile = source->digest;
        ++registrar->count;
    }
    return registrar;
}

void gb28181_registrar_destroy(gb28181_registrar_t* registrar)
{
    if (!registrar) return;
    for (size_t i = 0; i < registrar->count; ++i) {
        tstr password = registrar->accounts[i].password;
        salts_crypto_clear(password, tstr_len(password));
        tstr_free(password);
    }
    free(registrar);
}

static struct registrar_account* find_account(gb28181_registrar_t* registrar, vstr device_id)
{
    for (size_t i = 0; i < registrar->count; ++i) {
        struct registrar_account* account = &registrar->accounts[i];
        if (vstr_eq(device_id, vstr_from_cstr(account->id))) return account;
    }
    return NULL;
}

static int generate_nonce(char out[NONCE_RANDOM_BYTES * 2 + 1])
{
    unsigned char random[NONCE_RANDOM_BYTES];
    if (salts_crypto_random(random, sizeof(random)) != SALTS_CRYPTO_OK) return -EIO;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); ++i) {
        out[i * 2] = hex[random[i] >> 4];
        out[i * 2 + 1] = hex[random[i] & 15u];
    }
    out[NONCE_RANDOM_BYTES * 2] = 0;
    return 0;
}

/* Issue or reuse a bounded per-account pending challenge without disturbing the
 * active authenticated nonce state or another route's in-flight challenge. */
static struct pending_nonce* obtain_pending_nonce(struct registrar_account* account,
                                                  uint64_t route, uint64_t now,
                                                  uint32_t lifetime, int force_fresh)
{
    if (lifetime > UINT64_MAX - now) return NULL;
    struct pending_nonce* same_route = NULL;
    struct pending_nonce* reusable = NULL;
    struct pending_nonce* oldest = NULL;
    for (size_t i = 0; i < PENDING_NONCE_SLOTS; ++i) {
        struct pending_nonce* slot = &account->pending[i];
        int active = slot->nonce[0] && !slot->used && now < slot->deadline;
        if (active && slot->route == route) {
            if (!force_fresh) return slot;
            same_route = slot;
        }
        if (!active) {
            if (!reusable) reusable = slot;
        } else if (!oldest || slot->issued_seq < oldest->issued_seq) {
            oldest = slot;
        }
    }
    struct pending_nonce* target = same_route ? same_route : (reusable ? reusable : oldest);
    if (!target) return NULL;
    char nonce[NONCE_RANDOM_BYTES * 2 + 1];
    if (generate_nonce(nonce)) return NULL;
    memcpy(target->nonce, nonce, sizeof(target->nonce));
    target->route = route;
    target->deadline = now + lifetime;
    target->issued_seq = ++account->next_issue_seq;
    target->used = 0;
    return target;
}

static int challenge_with_nonce(const gb28181_registrar_t* registrar,
                                gb28181_digest_profile_t profile, const char* nonce,
                                struct sip_uas_transaction_t* tx, int stale, void* context)
{
    char header[256];
    const char* algorithm = profile == GB28181_DIGEST_SHA256_AUTH ? "SHA-256" : "MD5";
    int length = fmt(header, sizeof(header), "Digest realm=\"{}\", nonce=\"{}\", algorithm={}{}{}",
        registrar->realm, nonce, algorithm,
        profile == GB28181_DIGEST_MD5_LEGACY ? "" : ", qop=\"auth\"",
        stale ? ", stale=true" : "");
    if (length <= 0 || (size_t)length >= sizeof(header))
        return sip_uas_reply(tx, 500, NULL, 0, context);
    int result = sip_uas_add_header(tx, "WWW-Authenticate", header);
    return result ? sip_uas_reply(tx, 500, NULL, 0, context)
                  : sip_uas_reply(tx, 401, NULL, 0, context);
}

static int challenge_pending(const gb28181_registrar_t* registrar,
                             struct registrar_account* account, uint64_t route, uint64_t now,
                             struct sip_uas_transaction_t* tx, int stale, int force_fresh,
                             void* context)
{
    struct pending_nonce* slot = obtain_pending_nonce(account, route, now,
                                                      registrar->nonce_lifetime, force_fresh);
    if (!slot) return sip_uas_reply(tx, 500, NULL, 0, context);
    return challenge_with_nonce(registrar, account->profile, slot->nonce, tx, stale, context);
}

int gb28181_registrar_reply(gb28181_registrar_t* registrar, const struct sip_message_t* request,
                            struct sip_uas_transaction_t* tx, uint64_t route, uint64_t now,
                            void* context)
{
    if (!registrar || !request || !tx || !route || now < registrar->now ||
        request->mode != SIP_MESSAGE_REQUEST || !sip_message_isregister(request)) return -EINVAL;
    registrar->now = now;
    if (!request->callid.len || request->callid.len >= CALL_ID_BYTES ||
        !request->cseq.id || request->cseq.id > INT32_MAX)
        return sip_uas_reply(tx, 400, NULL, 0, context);
    vstr from, to;
    if (sip_uri_username(&request->from.uri, &from) || sip_uri_username(&request->to.uri, &to) ||
        !gb28181_id(from) || !vstr_eq(from, to))
        return sip_uas_reply(tx, 403, NULL, 0, context);

    int authorized_attempt = sip_message_get_header_by_name(request, "Authorization") != NULL;
    struct registrar_account* account = find_account(registrar, from);
    if (!account) {
        if (authorized_attempt) return sip_uas_reply(tx, 403, NULL, 0, context);
        char dummy[NONCE_RANDOM_BYTES * 2 + 1];
        if (generate_nonce(dummy)) return sip_uas_reply(tx, 500, NULL, 0, context);
        return challenge_with_nonce(registrar, GB28181_DIGEST_SHA256_AUTH, dummy, tx, 0, context);
    }

    if (!authorized_attempt)
        return challenge_pending(registrar, account, route, now, tx, 0, 0, context);

    int qop = account->profile != GB28181_DIGEST_MD5_LEGACY;
    sip_register_auth_t expected = {
        .username = account->id, .realm = registrar->realm, .password = account->password,
        .qop_auth = qop,
        .algorithm = account->profile == GB28181_DIGEST_SHA256_AUTH
                           ? SIP_REGISTER_AUTH_SHA256 : SIP_REGISTER_AUTH_MD5
    };
    int matched = 0;
    int tried_verify = 0;
    struct pending_nonce* matched_pending = NULL;
    uint32_t count = 0;

    if (account->nonce[0] && account->nonce_route == route) {
        expected.nonce = account->nonce;
        tried_verify = 1;
        int result = sip_register_verify_digest(request, &expected, &count);
        if (!result) {
            if (vstr_eq(vstr_from_cstr(account->call_id), request->callid) &&
                request->cseq.id <= account->cseq)
                return sip_uas_reply(tx, 403, NULL, 0, context);
            if (now >= account->nonce_deadline || (!qop && account->nonce_used) ||
                (qop && account->nonce_count == UINT32_MAX))
                return challenge_pending(registrar, account, route, now, tx, 1, 1, context);
            if (qop && count <= account->nonce_count)
                return sip_uas_reply(tx, 403, NULL, 0, context);
            matched = 1;
        } else if (result == -EACCES) {
            return sip_uas_reply(tx, 403, NULL, 0, context);
        } else if (result != -EAGAIN) {
            return sip_uas_reply(tx, 500, NULL, 0, context);
        }
    }

    if (!matched) {
        for (size_t i = 0; i < PENDING_NONCE_SLOTS; ++i) {
            struct pending_nonce* slot = &account->pending[i];
            if (!slot->nonce[0] || slot->used || slot->route != route) continue;
            expected.nonce = slot->nonce;
            tried_verify = 1;
            int result = sip_register_verify_digest(request, &expected, &count);
            if (!result) {
                if (vstr_eq(vstr_from_cstr(account->call_id), request->callid) &&
                    request->cseq.id <= account->cseq)
                    return sip_uas_reply(tx, 403, NULL, 0, context);
                if (now >= slot->deadline)
                    return challenge_pending(registrar, account, route, now, tx, 1, 1, context);
                matched = 1;
                matched_pending = slot;
                break;
            }
            if (result == -EACCES) return sip_uas_reply(tx, 403, NULL, 0, context);
            if (result != -EAGAIN) return sip_uas_reply(tx, 500, NULL, 0, context);
        }
    }

    if (!matched) {
        if (!tried_verify) {
            expected.nonce = "";
            int result = sip_register_verify_digest(request, &expected, &count);
            if (result == -EACCES) return sip_uas_reply(tx, 403, NULL, 0, context);
            if (result != -EAGAIN) return sip_uas_reply(tx, 500, NULL, 0, context);
        }
        return challenge_pending(registrar, account, route, now, tx, 1, 0, context);
    }

    int sip_code = 0;
    int reply_result = gb28181_registry_reply_register_status(
        registrar->registry, request, tx, account->id, route, now, context, &sip_code);
    if (reply_result == 0 && sip_code == 200) {
        if (matched_pending) {
            memcpy(account->nonce, matched_pending->nonce, sizeof(account->nonce));
            account->nonce_route = matched_pending->route;
            account->nonce_deadline = matched_pending->deadline;
            *matched_pending = (struct pending_nonce){0};
        }
        account->nonce_count = count;
        account->nonce_used = 1;
        memcpy(account->call_id, request->callid.data, request->callid.len);
        account->call_id[request->callid.len] = 0;
        account->cseq = request->cseq.id;
    }
    return reply_result;
}
