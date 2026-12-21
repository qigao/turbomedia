#ifndef TURBO_MEDIA_ROOM_SERVICE_PROMPT_H
#define TURBO_MEDIA_ROOM_SERVICE_PROMPT_H

#include <string.h>

enum { ROOM_WAV_ID_LENGTH = 63, ROOM_WAV_RESOURCE_SIZE = sizeof("prompt:") + ROOM_WAV_ID_LENGTH };

/* VoiceXML supplies a borrowed, length-delimited name. Configuration may
   validate the same grammar without requesting a copy of the Worker resource. */
static inline const char *room_prompt_wav(const char *path, size_t size, char *out, size_t capacity) {
    static const char prefix[] = "prompt:";
    static const char suffix[] = ".wav";
    static const char permitted[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    if (size < sizeof(suffix) || size > ROOM_WAV_ID_LENGTH + sizeof(suffix) - 1u) {
        return "Worker prompt requires a WAV filename";
    }
    const size_t id_length = size - (sizeof(suffix) - 1u);
    if (memcmp(path + id_length, suffix, sizeof(suffix) - 1u) != 0) {
        return "Worker prompt requires a WAV filename";
    }
    for (size_t i = 0; i < id_length; ++i) {
        if (!memchr(permitted, path[i], sizeof(permitted) - 1u)) {
            return "Worker prompt requires a local asset name";
        }
    }
    if (out) {
        if (capacity < sizeof(prefix) + id_length) return "Worker prompt resource too long";
        memcpy(out, prefix, sizeof(prefix) - 1u);
        memcpy(out + sizeof(prefix) - 1u, path, id_length);
        out[sizeof(prefix) - 1u + id_length] = '\0';
    }
    return NULL;
}

#endif
