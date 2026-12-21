#include "sdes.h"

#include <core/base64.h>
#include <core/fmt.h>
#include <crypto/symmetric.h>
#include <string.h>

#define SDES_SUITE "AES_CM_128_HMAC_SHA1_80"
#define SDES_METHOD "inline:"

enum { SDES_BASE64_BYTES = TURBO_SIP_SDES_KEY_BYTES / 3 * 4 };

int sip_sdes_read(void *context, int media, const char *value, size_t size)
{
    const char prefix[] = "crypto:";
    if (size < sizeof(prefix) - 1u || memcmp(value, prefix, sizeof(prefix) - 1u) != 0)
        return 0;
    if (!context || media < 0 || media >= SDP_MAX_MEDIA_SECTIONS) return -1;
    sip_sdes_offer *offer = &((sip_sdes_offer *)context)[media];
    vstr fields = vstr_from_buf(value + sizeof(prefix) - 1u, size - (sizeof(prefix) - 1u));
    const vstr space = vstr_from_cstr(" ");
    const vstr tag = vstr_split_next(&fields, space);
    if (!tag.len || tag.len > 9 || tag.data[0] == '0' || offer->count == SIP_SDES_MAX_ATTRIBUTES)
        return -1;
    unsigned number = 0;
    for (size_t i = 0; i < tag.len; ++i) {
        if (tag.data[i] < '0' || tag.data[i] > '9') return -1;
        number = number * 10u + (unsigned)(tag.data[i] - '0');
    }
    for (unsigned i = 0; i < offer->count; ++i)
        if (offer->tags[i] == number) return -1;
    offer->tags[offer->count++] = number;

    const vstr suite = vstr_split_next(&fields, space);
    const size_t method_size = sizeof(SDES_METHOD) - 1u;
    if (offer->selected.tag || !vstr_ieq(suite, vstr_from_cstr(SDES_SUITE)) ||
        fields.len != method_size + SDES_BASE64_BYTES ||
        !vstr_ieq(vstr_from_buf(fields.data, method_size), vstr_from_cstr(SDES_METHOD)))
        return 0;
    const char *encoded = fields.data + method_size;
    /* The generic decoder accepts MIME whitespace. SDES keys are tokens. */
    for (size_t i = 0; i < SDES_BASE64_BYTES; ++i)
        if ((unsigned char)encoded[i] <= ' ') return 0;
    size_t written = 0;
    if (tn_base64_decode_buf_ex(encoded, SDES_BASE64_BYTES, offer->selected.bytes,
            sizeof(offer->selected.bytes), &written) == 0 && written == sizeof(offer->selected.bytes))
        offer->selected.tag = number;
    return 0;
}

int sip_sdes_write(void *context, int media, char *buffer, size_t size)
{
    if (!context || media < 0 || media >= SDP_MAX_MEDIA_SECTIONS) return -1;
    const sip_sdes_key *key = &((const sip_sdes_key *)context)[media];
    char encoded[SDES_BASE64_BYTES + 1];
    int result = -1;
    if (key->tag && tn_base64_encode_buf(key->bytes, sizeof(key->bytes), encoded, sizeof(encoded)) == 0)
        result = fmt(buffer, size, "a=crypto:{} " SDES_SUITE " " SDES_METHOD "{}\r\n", key->tag, encoded);
    salts_crypto_clear(encoded, sizeof(encoded));
    return result;
}
