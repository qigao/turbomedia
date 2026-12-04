#ifndef TURBO_SDP_INTERNAL_H
#define TURBO_SDP_INTERNAL_H

#include "turbo_sdp.h"

/* Protocol-specific attributes stay outside the public SDP structures. The
 * reader borrows the attribute without a= or its line ending. A negative
 * media index denotes a session attribute. The writer appends full lines,
 * including CRLF, and returns the bytes written or -1. */
typedef int (*sdp_read_attribute)(void *context, int media, const char *value, size_t size);
typedef int (*sdp_write_attributes)(void *context, int media, char *buffer, size_t capacity);

int sdp_parse_attributes(const char *text, size_t size, sdp_session_t *sdp,
                         sdp_read_attribute read, void *context);
int sdp_generate_attributes(const sdp_session_t *sdp, char *buffer, size_t size,
                            sdp_write_attributes write, void *context);

#endif
