#ifndef TURBO_MEDIA_IVR_PROMPT_TEXT_H
#define TURBO_MEDIA_IVR_PROMPT_TEXT_H

#include <stddef.h>
#include <string.h>

#define IVR_TEXT_PREFIX "text:"
#define IVR_TEXT_MAX_BYTES 192u

/* Plain, already verbalized English only. Raw amounts, phone numbers and
   markup need application-specific normalization before reaching the model. */
static inline int ivr_prompt_text_valid(const char *text, size_t length) {
    int has_word = 0;
    if (!text || length == 0 || length > IVR_TEXT_MAX_BYTES) return 0;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) has_word = 1;
        else if (!c || !strchr(" .,!?'-", c)) return 0;
    }
    return has_word;
}

#endif
