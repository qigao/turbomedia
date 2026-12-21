#ifndef TURBO_SDP_INTERNAL_H
#define TURBO_SDP_INTERNAL_H

#include "turbo_sdp.h"

/* Protocol-specific attributes stay outside the public SDP structures. The
 * reader is invoked for each a= line (borrowing the attribute text without a=
 * or its line ending; a negative media index denotes a session-level attribute
 * and a non-negative index identifies the current media section) and returns 0
 * to continue or non-zero to abort parsing. The writer is invoked only for
 * active media sections (media >= 0 with port != 0) immediately after the c=
 * line; it is not called for session-level attributes or rejected (port == 0)
 * media sections. It appends full lines, including CRLF, and returns the bytes
 * written (>= 0 and < capacity) or -1 on error. */
typedef int (*sdp_read_attribute)(void *context, int media, const char *value, size_t size);
typedef int (*sdp_write_attributes)(void *context, int media, char *buffer, size_t capacity);

int sdp_parse_attributes(const char *text, size_t size, sdp_session_t *sdp,
                         sdp_read_attribute read, void *context);
int sdp_generate_attributes(const sdp_session_t *sdp, char *buffer, size_t size,
                            sdp_write_attributes write, void *context);

#endif
