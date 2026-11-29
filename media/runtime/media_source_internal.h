#ifndef TURBO_MEDIA_SOURCE_INTERNAL_H
#define TURBO_MEDIA_SOURCE_INTERNAL_H
#include "turbo_media_source.h"

/* Zero is a detached source; admitted sources have a registry generation. */
uint32_t turbo_media_source_generation(const turbo_media_source_t *source);
int turbo_media_key_valid(const turbo_media_source_key_t *key);
#endif
