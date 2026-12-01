#include "turbo_rtcp_cname.h"
#include "rtp-util.h"

#include <string.h>

static size_t align4(size_t n) {
    return (n + 3u) & ~(size_t)3u;
}

int rtcp_sdes_cname_size(const char *cname, size_t cname_len, size_t *packet_len) {
    if (!cname || !cname_len || cname_len > UINT8_MAX || !packet_len) return -1;
    *packet_len = align4(4u + 4u + 2u + cname_len + 1u);
    return 0;
}

int rtcp_sdes_write_cname(uint8_t *packet, size_t capacity, uint32_t ssrc,
                         const char *cname, size_t cname_len) {
    size_t len;
    if (!packet || rtcp_sdes_cname_size(cname, cname_len, &len) != 0 ||
        capacity < len) return -1;
    memset(packet, 0, len);
    packet[0] = 0x81u; /* V=2, P=0, one chunk */
    packet[1] = RTCP_SDES;
    nbo_w16(packet + 2, (uint16_t)(len / 4u - 1u));
    nbo_w32(packet + 4, ssrc);
    packet[8] = RTCP_SDES_CNAME;
    packet[9] = (uint8_t)cname_len;
    memcpy(packet + 10, cname, cname_len);
    return (int)len;
}

int rtcp_sdes_find_cname(const uint8_t *packet, size_t packet_len,
    const uint32_t *match_ssrc, uint32_t *ssrc, const char **cname, size_t *cname_len) {
    const int validate_only = !ssrc && !cname && !cname_len;
    if (!packet || (!validate_only && (!ssrc || !cname || !cname_len)) ||
        packet_len < 4u || packet[0] >> 6u != 2u || packet[1] != RTCP_SDES)
        return -1;
    const size_t declared = ((size_t)nbo_r16(packet + 2) + 1u) * 4u;
    const unsigned chunks = packet[0] & 0x1fu;
    if (declared > packet_len) return -1;
    size_t end = declared;
    if (packet[0] & 0x20u) {
        const size_t padding = packet[declared - 1u];
        if (!padding || padding > declared - 4u) return -1;
        end -= padding;
    }
    size_t offset = 4u;
    uint32_t selected_ssrc = 0;
    const char *selected = NULL;
    size_t selected_len = 0;
    for (unsigned chunk = 0; chunk < chunks; ++chunk) {
        if (end - offset < 4u) return -1;
        const uint32_t chunk_ssrc = nbo_r32(packet + offset);
        offset += 4u;
        for (;;) {
            if (offset >= end) return -1;
            const uint8_t type = packet[offset++];
            if (type == RTCP_SDES_END) {
                const size_t next = align4(offset);
                if (next > end) return -1;
                while (offset < next) {
                    if (packet[offset++] != 0u) return -1;
                }
                break;
            }
            if (offset >= end) return -1;
            const size_t len = packet[offset++];
            if (len > end - offset) return -1;
            if (!validate_only && !selected && type == RTCP_SDES_CNAME && len &&
                (!match_ssrc || chunk_ssrc == *match_ssrc)) {
                selected_ssrc = chunk_ssrc;
                selected = (const char *)(packet + offset);
                selected_len = len;
            }
            offset += len;
        }
    }
    if (offset != end) return -1;
    if (validate_only) return 0;
    if (!selected) return -1;
    *ssrc = selected_ssrc;
    *cname = selected;
    *cname_len = selected_len;
    return 0;
}
