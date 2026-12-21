#ifndef TURBO_MEDIA_CALLER_H
#define TURBO_MEDIA_CALLER_H

#include <stdbool.h>
#include <stddef.h>

/* Local extensions are allowed. Preserve leading zeroes and the optional
 * international prefix. No suffix matching or implicit country code. */
enum { TURBO_CALLER_DIGITS = 15, TURBO_CALLER_BYTES = TURBO_CALLER_DIGITS + 2 };

static inline bool turbo_caller_number_valid(const char *text, size_t size) {
    if (!text || !size || size >= TURBO_CALLER_BYTES) return false;
    size_t start = text[0] == '+';
    if (size == start || size - start > TURBO_CALLER_DIGITS) return false;
    for (size_t i = start; i < size; ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}
#endif
