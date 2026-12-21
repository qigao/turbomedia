/* libSRTP owns the packet policy and the provider objects. Build these
 * tables in the RTC library so only its SDK graph selects Salts Crypto. */
#include <crypto/symmetric.h>
#include <srtp2/alloc.h>
#include <srtp2/err.h>
#include <srtp2/cipher_types.h>
#include <srtp2/cipher_test_cases.h>
#include <srtp2/auth_test_cases.h>
#include <limits.h>
#include <string.h>

srtp_debug_module_t srtp_mod_aes_icm = {0, "aes icm salts"};
srtp_debug_module_t srtp_mod_aes_gcm = {0, "aes gcm salts"};
srtp_debug_module_t srtp_mod_hmac = {0, "hmac sha-1 salts"};

typedef struct {
    salts_crypto_aes_ctr_ctx *ctr;
    uint8_t offset[16];
    int key_size;
} srtp_salts_icm_t;

static srtp_err_status_t icm_alloc(srtp_cipher_t **out, int key_len, int tag_len)
{
    srtp_cipher_t *cipher;
    srtp_salts_icm_t *state;
    const srtp_cipher_type_t *type;
    (void)tag_len;
    *out = NULL;
    switch (key_len) {
    case SRTP_AES_ICM_128_KEY_LEN_WSALT: type = &srtp_aes_icm_128; break;
    case SRTP_AES_ICM_192_KEY_LEN_WSALT: type = &srtp_aes_icm_192; break;
    case SRTP_AES_ICM_256_KEY_LEN_WSALT: type = &srtp_aes_icm_256; break;
    default: return srtp_err_status_bad_param;
    }
    cipher = srtp_crypto_alloc(sizeof(*cipher));
    state = srtp_crypto_alloc(sizeof(*state));
    if (!cipher || !state) {
        srtp_crypto_free(state);
        srtp_crypto_free(cipher);
        return srtp_err_status_alloc_fail;
    }
    memset(state, 0, sizeof(*state));
    state->key_size = key_len - SRTP_SALT_LEN;
    cipher->type = type;
    cipher->state = state;
    cipher->key_len = key_len;
    cipher->algorithm = type->id;
    *out = cipher;
    return srtp_err_status_ok;
}

static srtp_err_status_t icm_dealloc(srtp_cipher_t *cipher)
{
    srtp_salts_icm_t *state = cipher->state;
    salts_crypto_aes_ctr_destroy(state->ctr);
    salts_crypto_clear(state, sizeof(*state));
    srtp_crypto_free(cipher->state);
    srtp_crypto_free(cipher);
    return srtp_err_status_ok;
}

static srtp_err_status_t icm_init(void *opaque, const uint8_t *key)
{
    srtp_salts_icm_t *state = opaque;
    salts_crypto_aes_ctr_destroy(state->ctr);
    state->ctr = NULL;
    memcpy(state->offset, key + state->key_size, SRTP_SALT_LEN);
    int rc = salts_crypto_aes_ctr_create(key, state->key_size, state->offset, &state->ctr);
    if (rc == SALTS_CRYPTO_ENOMEM) return srtp_err_status_alloc_fail;
    return rc == SALTS_CRYPTO_OK ? srtp_err_status_ok : srtp_err_status_init_fail;
}

static srtp_err_status_t icm_set_iv(void *opaque, uint8_t *iv,
                                 srtp_cipher_direction_t direction)
{
    srtp_salts_icm_t *state = opaque;
    uint8_t counter[16];
    (void)direction;
    for (size_t i = 0; i < sizeof(counter); ++i)
        counter[i] = state->offset[i] ^ iv[i];
    int rc = salts_crypto_aes_ctr_reset(state->ctr, counter);
    salts_crypto_clear(counter, sizeof(counter));
    return rc == SALTS_CRYPTO_OK ? srtp_err_status_ok : srtp_err_status_cipher_fail;
}

static srtp_err_status_t icm_crypt(void *opaque, uint8_t *buffer,
                                unsigned int *length)
{
    srtp_salts_icm_t *state = opaque;
    return salts_crypto_aes_ctr_update(state->ctr, buffer, *length, buffer, *length)
        == SALTS_CRYPTO_OK ? srtp_err_status_ok : srtp_err_status_cipher_fail;
}

#define ICM_TYPE(bits) \
    const srtp_cipher_type_t srtp_aes_icm_##bits = { \
        icm_alloc, icm_dealloc, icm_init, NULL, icm_crypt, icm_crypt, \
        icm_set_iv, NULL, "AES-" #bits " counter mode using Salts Crypto", \
        &srtp_aes_icm_##bits##_test_case_0, SRTP_AES_ICM_##bits }
ICM_TYPE(128);
ICM_TYPE(192);
ICM_TYPE(256);

typedef struct {
    uint8_t key[32];
    uint8_t iv[12], tag[16];
    uint8_t *aad;
    size_t aad_length, aad_capacity;
    int key_size, tag_length, iv_ready, tag_ready;
    srtp_cipher_direction_t direction;
} srtp_salts_gcm_t;

static srtp_err_status_t gcm_alloc(srtp_cipher_t **out, int key_len, int tag_len)
{
    srtp_cipher_t *cipher;
    srtp_salts_gcm_t *state;
    const srtp_cipher_type_t *type;
    *out = NULL;
    if (tag_len != 8 && tag_len != 16) return srtp_err_status_bad_param;
    switch (key_len) {
    case SRTP_AES_GCM_128_KEY_LEN_WSALT: type = &srtp_aes_gcm_128; break;
    case SRTP_AES_GCM_256_KEY_LEN_WSALT: type = &srtp_aes_gcm_256; break;
    default: return srtp_err_status_bad_param;
    }
    cipher = srtp_crypto_alloc(sizeof(*cipher));
    state = srtp_crypto_alloc(sizeof(*state));
    if (!cipher || !state) {
        srtp_crypto_free(state);
        srtp_crypto_free(cipher);
        return srtp_err_status_alloc_fail;
    }
    memset(state, 0, sizeof(*state));
    state->key_size = key_len == SRTP_AES_GCM_128_KEY_LEN_WSALT ? 16 : 32;
    state->tag_length = tag_len;
    cipher->type = type;
    cipher->state = state;
    cipher->key_len = key_len;
    cipher->algorithm = type->id;
    *out = cipher;
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_dealloc(srtp_cipher_t *cipher)
{
    srtp_salts_gcm_t *state = cipher->state;
    if (state->aad) {
        salts_crypto_clear(state->aad, state->aad_capacity);
        srtp_crypto_free(state->aad);
    }
    salts_crypto_clear(state, sizeof(*state));
    srtp_crypto_free(state);
    srtp_crypto_free(cipher);
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_init(void *opaque, const uint8_t *key)
{
    srtp_salts_gcm_t *state = opaque;
    state->iv_ready = state->tag_ready = 0;
    state->aad_length = 0;
    memcpy(state->key, key, state->key_size);
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_set_iv(void *opaque, uint8_t *iv,
                                 srtp_cipher_direction_t direction)
{
    srtp_salts_gcm_t *state = opaque;
    if (direction != srtp_direction_encrypt && direction != srtp_direction_decrypt)
        return srtp_err_status_bad_param;
    memcpy(state->iv, iv, sizeof(state->iv));
    state->direction = direction;
    state->aad_length = 0;
    state->tag_ready = 0;
    state->iv_ready = 1;
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_set_aad(void *opaque, const uint8_t *aad,
                                  uint32_t length)
{
    srtp_salts_gcm_t *state = opaque;
    size_t needed;
    if (!state->iv_ready || state->tag_ready || (!aad && length) ||
        length > (size_t)INT_MAX - state->aad_length)
        return srtp_err_status_bad_param;
    needed = state->aad_length + length;
    if (needed > state->aad_capacity) {
        uint8_t *storage = srtp_crypto_alloc(needed);
        if (!storage) return srtp_err_status_alloc_fail;
        if (state->aad_length) memcpy(storage, state->aad, state->aad_length);
        if (state->aad) {
            salts_crypto_clear(state->aad, state->aad_capacity);
            srtp_crypto_free(state->aad);
        }
        state->aad = storage;
        state->aad_capacity = needed;
    }
    if (length) memcpy(state->aad + state->aad_length, aad, length);
    state->aad_length = needed;
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_encrypt(void *opaque, uint8_t *buffer,
                                   unsigned int *length)
{
    srtp_salts_gcm_t *state = opaque;
    if (!state->iv_ready || state->tag_ready ||
        state->direction != srtp_direction_encrypt)
        return srtp_err_status_bad_param;
    if (salts_crypto_aes_gcm_encrypt(state->key, state->key_size, state->iv, sizeof(state->iv),
                                     state->aad, state->aad_length, buffer, *length, buffer,
                                     *length, state->tag, state->tag_length) != SALTS_CRYPTO_OK) {
        state->iv_ready = 0;
        return srtp_err_status_cipher_fail;
    }
    state->tag_ready = 1;
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_get_tag(void *opaque, uint8_t *tag, uint32_t *length)
{
    srtp_salts_gcm_t *state = opaque;
    /* Authentication-only SRTCP calls get_tag without encrypting a payload. */
    if (!state->tag_ready) {
        unsigned int empty = 0;
        srtp_err_status_t status = gcm_encrypt(state, NULL, &empty);
        if (status != srtp_err_status_ok) return status;
    }
    memcpy(tag, state->tag, state->tag_length);
    *length = state->tag_length;
    return srtp_err_status_ok;
}

static srtp_err_status_t gcm_decrypt(void *opaque, uint8_t *buffer,
                                   unsigned int *length)
{
    srtp_salts_gcm_t *state = opaque;
    size_t payload;
    int result;
    if (!state->iv_ready || state->direction != srtp_direction_decrypt ||
        *length < (unsigned int)state->tag_length)
        return srtp_err_status_bad_param;
    payload = *length - state->tag_length;
    result = salts_crypto_aes_gcm_decrypt(state->key, state->key_size, state->iv, sizeof(state->iv),
                                          state->aad, state->aad_length, buffer, payload,
                                          buffer + payload, state->tag_length, buffer, payload);
    state->iv_ready = 0;
    if (result == SALTS_CRYPTO_EVERIFY) return srtp_err_status_auth_fail;
    if (result != SALTS_CRYPTO_OK) return srtp_err_status_cipher_fail;
    *length = (unsigned int)payload;
    return srtp_err_status_ok;
}

#define GCM_TYPE(bits) \
    const srtp_cipher_type_t srtp_aes_gcm_##bits = { \
        gcm_alloc, gcm_dealloc, gcm_init, gcm_set_aad, gcm_encrypt, gcm_decrypt, \
        gcm_set_iv, gcm_get_tag, "AES-" #bits " GCM using Salts Crypto", \
        &srtp_aes_gcm_##bits##_test_case_0, SRTP_AES_GCM_##bits }
GCM_TYPE(128);
GCM_TYPE(256);

typedef struct {
    salts_crypto_hmac_ctx *ctx;
} srtp_salts_hmac_t;

static srtp_err_status_t mac_alloc(srtp_auth_t **out, int key_len, int tag_len)
{
    srtp_auth_t *auth;
    *out = NULL;
    if (key_len < 0 || tag_len < 0 || tag_len > 20)
        return srtp_err_status_bad_param;
    auth = srtp_crypto_alloc(sizeof(*auth));
    if (!auth) return srtp_err_status_alloc_fail;
    auth->state = srtp_crypto_alloc(sizeof(srtp_salts_hmac_t));
    if (!auth->state) {
        srtp_crypto_free(auth);
        return srtp_err_status_alloc_fail;
    }
    memset(auth->state, 0, sizeof(srtp_salts_hmac_t));
    auth->type = &srtp_hmac;
    auth->key_len = key_len;
    auth->out_len = tag_len;
    auth->prefix_len = 0;
    *out = auth;
    return srtp_err_status_ok;
}

static srtp_err_status_t mac_dealloc(srtp_auth_t *auth)
{
    srtp_salts_hmac_t *state = auth->state;
    salts_crypto_hmac_destroy(state->ctx);
    salts_crypto_clear(state, sizeof(*state));
    srtp_crypto_free(auth->state);
    salts_crypto_clear(auth, sizeof(*auth));
    srtp_crypto_free(auth);
    return srtp_err_status_ok;
}

static srtp_err_status_t mac_start(void *opaque)
{
    srtp_salts_hmac_t *state = opaque;
    return salts_crypto_hmac_reset(state->ctx) == SALTS_CRYPTO_OK
        ? srtp_err_status_ok : srtp_err_status_init_fail;
}

static srtp_err_status_t mac_init(void *opaque, const uint8_t *key, int length)
{
    srtp_salts_hmac_t *state = opaque;
    salts_crypto_hmac_destroy(state->ctx);
    state->ctx = NULL;
    if (length < 0) return srtp_err_status_init_fail;
    int rc = salts_crypto_hmac_create(SALTS_CRYPTO_SHA1, key, (size_t)length, &state->ctx);
    if (rc == SALTS_CRYPTO_ENOMEM) return srtp_err_status_alloc_fail;
    return rc == SALTS_CRYPTO_OK ? srtp_err_status_ok : srtp_err_status_init_fail;
}

static srtp_err_status_t mac_update(void *opaque, const uint8_t *message, int length)
{
    srtp_salts_hmac_t *state = opaque;
    if (length < 0 || salts_crypto_hmac_update(state->ctx, message, (size_t)length) != SALTS_CRYPTO_OK)
        return srtp_err_status_auth_fail;
    return srtp_err_status_ok;
}

static srtp_err_status_t mac_compute(void *opaque, const uint8_t *message,
                                   int length, int tag_len, uint8_t *tag)
{
    srtp_salts_hmac_t *state = opaque;
    uint8_t digest[20];
    size_t digest_len = 0;
    int result;
    if (tag_len < 0 || tag_len > 20 || (!tag && tag_len))
        return srtp_err_status_bad_param;
    if (mac_update(state, message, length) != srtp_err_status_ok)
        return srtp_err_status_auth_fail;
    result = salts_crypto_hmac_final(state->ctx, digest, sizeof(digest), &digest_len);
    if (result == SALTS_CRYPTO_OK && digest_len == sizeof(digest) && tag_len)
        memcpy(tag, digest, tag_len);
    salts_crypto_clear(digest, sizeof(digest));
    return result == SALTS_CRYPTO_OK && digest_len == sizeof(digest)
        ? srtp_err_status_ok : srtp_err_status_auth_fail;
}

const srtp_auth_type_t srtp_hmac = {
    mac_alloc, mac_dealloc, mac_init, mac_compute, mac_update, mac_start,
    "HMAC-SHA1 using Salts Crypto", &srtp_hmac_test_case_0, SRTP_HMAC_SHA1
};
