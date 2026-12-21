#ifndef TURBO_MEDIA_PS_LIVE_H
#define TURBO_MEDIA_PS_LIVE_H

#include <stddef.h>
#include <stdint.h>

#define TM_PS_CLOCK_MASK UINT64_C(0x1ffffffff)

enum {
    TM_PS_H264_IDR = 1, TM_PS_H264_SPS = 2, TM_PS_H264_PPS = 4,
    TM_PS_H264_VCL = 8, TM_PS_H264_STARTS_WITH_AUD = 16
};

typedef int (*tm_ps_write_cb)(void* context, const uint8_t* data, size_t bytes, int last);

typedef struct tm_ps_video {
    size_t bytes;
    uint64_t pts;
    uint64_t dts;
    unsigned nal_flags;
    int has_pts;
    int has_program_map;
    int has_h264_map;
} tm_ps_video_t;

/* A synchronous MPEG-2 PS subset for one H.264 Annex B unit per pack.
 * PTS/DTS are pre-wrapped 90 kHz ticks. Chunks borrow storage through the
 * writer; last marks the last nonempty chunk. Negative writer errors pass
 * through and stop the current pack at once. */
int tm_ps_live_write_h264(const uint8_t* annexb, size_t bytes, uint64_t pts, uint64_t dts,
                          unsigned nal_flags, tm_ps_write_cb write, void* context);

/* Inspect Annex B NAL types, including the presence of an IDR and SPS/PPS.
 * Returns zero for invalid Annex B framing, without decoding NAL contents. */
unsigned tm_ps_live_h264_flags(const uint8_t* annexb, size_t bytes);

/* Input is one complete pack. Copy the bounded video PES payload to annexb.
 * The caller must discard scratch bytes on error. A valid pack with no video
 * returns zero with out->bytes zero. Other video codecs return -ENOTSUP. */
int tm_ps_live_read_h264(const uint8_t* pack, size_t bytes, uint8_t* annexb,
                         size_t capacity, tm_ps_video_t* out);

#endif
