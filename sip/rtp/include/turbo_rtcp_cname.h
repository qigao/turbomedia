#ifndef TURBO_RTCP_CNAME_H
#define TURBO_RTCP_CNAME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RTCP SDES CNAME is a counted byte string, not a NUL-terminated wire
 * string. The codec is shared by RTP/RTCP protocol adapters. */
int rtcp_sdes_cname_size(const char *cname, size_t cname_len, size_t *packet_len);
int rtcp_sdes_write_cname(uint8_t *packet, size_t capacity, uint32_t ssrc,
                         const char *cname, size_t cname_len);

/* Validate one SDES packet and return the first nonempty CNAME matching
 * match_ssrc (NULL selects the first CNAME). The returned bytes borrow
 * packet. Subsequent compound packets are outside this packet's length.
 * Malformed or absent CNAME returns -1 without publishing a partial view.
 * Passing NULL for all three outputs validates every chunk and item without
 * requiring a CNAME or a matching SSRC. Partial output sets are invalid. */
int rtcp_sdes_find_cname(const uint8_t *packet, size_t packet_len,
    const uint32_t *match_ssrc, uint32_t *ssrc, const char **cname, size_t *cname_len);

#ifdef __cplusplus
}
#endif

#endif
