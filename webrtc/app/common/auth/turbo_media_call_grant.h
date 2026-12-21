#ifndef TURBO_MEDIA_CALL_GRANT_H
#define TURBO_MEDIA_CALL_GRANT_H

#include <stddef.h>
#include <string.h>
#include <core/error_codes.h>
#include <core/platform.h>

#define TURBO_MEDIA_CALL_SWITCH_COMMAND "switch_call_media"
#define TURBO_MEDIA_CALL_SWITCH_SCOPE "sfu.control.call_media.switch"
/* The signed subject covers the operation and all six grant identities.
   Each field is a dot followed by a 32 digit grant ID, in TX/RX pairs. */
/* 2 and 3 formerly connected private publishers directly. Never accept those actions. */
enum { CALL_SWITCH_CONSULT = 1, CALL_SWITCH_PARK = 4, CALL_SWITCH_REJOIN = 5 };
#define TURBO_MEDIA_CALL_BIND_COMMAND "bind_call_media"
#define TURBO_MEDIA_CALL_REVOKE_COMMAND "revoke_call_media"
#define TURBO_MEDIA_CALL_BIND_SCOPE "sfu.control.call_media.bind"
#define TURBO_MEDIA_CALL_REVOKE_SCOPE "sfu.control.call_media.revoke"
#define TURBO_MEDIA_CALL_GRANT_ID_SIZE 33
#define TURBO_MEDIA_CALL_CONTROL_TTL_SECONDS 15

static inline int turbo_media_generate_id(char output[TURBO_MEDIA_CALL_GRANT_ID_SIZE]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[(TURBO_MEDIA_CALL_GRANT_ID_SIZE - 1) / 2];
    if (secure_random(bytes, sizeof(bytes)) != SALTS_OK) return -1;
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        output[i * 2] = hex[bytes[i] >> 4];
        output[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    output[sizeof(bytes) * 2] = '\0';
    return 0;
}

static inline int turbo_media_interaction_id_valid(const char *id, size_t length) {
    return id && length == TURBO_MEDIA_CALL_GRANT_ID_SIZE - 1 &&
           strspn(id, "0123456789abcdef") == length;
}

static inline int turbo_media_path_id_valid(const char *value, size_t capacity) {
    return value && value[0] && strlen(value) < capacity &&
           value[strspn(value, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                               "0123456789-_.~")] == '\0';
}

static inline const char *turbo_media_call_command_scope(const char *type) {
    if (strcmp(type, TURBO_MEDIA_CALL_SWITCH_COMMAND) == 0) return TURBO_MEDIA_CALL_SWITCH_SCOPE;
    if (strcmp(type, TURBO_MEDIA_CALL_BIND_COMMAND) == 0) {
        return TURBO_MEDIA_CALL_BIND_SCOPE;
    }
    if (strcmp(type, TURBO_MEDIA_CALL_REVOKE_COMMAND) == 0) {
        return TURBO_MEDIA_CALL_REVOKE_SCOPE;
    }
    return NULL;
}

#endif
