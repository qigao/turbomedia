#ifndef TURBO_MEDIA_SOURCE_INTERNAL_H
#define TURBO_MEDIA_SOURCE_INTERNAL_H
#include "turbo_media_source.h"

/* Zero is a detached source; admitted sources have a registry generation. */
uint32_t turbo_media_source_generation(const turbo_media_source_t *source);
int turbo_media_key_valid(const turbo_media_source_key_t *key);

/* Owner-only access to generation-scoped primary RTP clock state. */
int turbo_media_source_record_sender_report(turbo_media_source_t *source,
    int track_id, uint32_t ssrc, uint64_t ntp, uint32_t rtp_timestamp);
int turbo_media_source_rtp_metadata(turbo_media_source_t *source,
    int track_id, uint8_t payload_type, uint32_t ssrc, uint32_t timestamp,
    turbo_media_track_info_t *info, uint64_t *sender_ntp, int *has_sender_ntp);
#endif
