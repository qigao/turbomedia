#ifndef TURBO_MEDIA_GB28181_WIRE_H
#define TURBO_MEDIA_GB28181_WIRE_H

#include "gb28181.h"
#include "registry.h"
#include <string.h>

int gb28181_channel_valid(const gb28181_channel_t* channel);
int gb28181_registry_reply_register_status(gb28181_registry_t* registry,
                                           const struct sip_message_t* request,
                                           struct sip_uas_transaction_t* tx,
                                           const char* authenticated_id, uint64_t route,
                                           uint64_t now, void* context, int* sip_code);

static inline int gb28181_decimal(vstr text, uint32_t maximum, uint32_t* result)
{
    uint32_t n = 0;
    if (!text.data || !text.len) return 0;
    for (size_t i = 0; i < text.len; ++i) {
        unsigned digit = (unsigned)((unsigned char)text.data[i] - '0');
        if (digit > 9 || digit > maximum || n > (maximum - digit) / 10u) return 0;
        n = n * 10u + digit;
    }
    *result = n;
    return 1;
}

/* Parse the selected unicast IPv4 SDP profile. */
static inline int gb28181_ipv4(vstr text, uint8_t address[4])
{
    if (!text.data || !text.len || text.len >= 16 || text.data[text.len - 1] == '.') return 0;
    for (unsigned i = 0; i < 4; ++i) {
        const char* dot = memchr(text.data, '.', text.len);
        if ((dot != NULL) != (i < 3)) return 0;
        size_t len = dot ? (size_t)(dot - text.data) : text.len;
        vstr part = vstr_from_buf(text.data, len);
        uint32_t octet;
        if ((part.len > 1 && part.data[0] == '0') ||
            !gb28181_decimal(part, 255, &octet) ||
            (!i && (!octet || octet >= 224))) return 0;
        address[i] = (uint8_t)octet;
        if (dot) text = vstr_sub(text, len + 1, SIZE_MAX);
    }
    return 1;
}

static inline int gb28181_id(vstr view)
{
    if (!view.data || view.len != GB28181_ID_LENGTH) return 0;
    for (size_t i = 0; i < view.len; ++i)
        if (view.data[i] < '0' || view.data[i] > '9') return 0;
    return 1;
}

static inline int gb28181_fixed_id(const char* id)
{
    return id && gb28181_id(vstr_from_buf(id, GB28181_ID_LENGTH)) && !id[GB28181_ID_LENGTH];
}

#endif
