#ifndef TURBO_SIP_GATEWAY_VIDEO_RELAY_H
#define TURBO_SIP_GATEWAY_VIDEO_RELAY_H

#include "turbo_sdp.h"
#include <threads/threads.h>
#include <stdint.h>

enum {
    GATEWAY_VIDEO_PACKET_BYTES = 1400,
    GATEWAY_VIDEO_FRAME_PACKETS = 64,
    GATEWAY_VIDEO_REORDER_WINDOW = 16
};

extern const sdp_codec_t gateway_h264_codec;
const sdp_codec_t *gateway_video_codec(const sdp_media_t *media);

typedef struct gateway_video_packet {
    uint16_t size;
    uint8_t wire[GATEWAY_VIDEO_PACKET_BYTES];
} gateway_video_packet;

typedef struct gateway_video_frame {
    unsigned count;
    int has_idr;
    uint64_t ready_at;
    gateway_video_packet packets[GATEWAY_VIDEO_FRAME_PACKETS];
} gateway_video_frame;

typedef struct gateway_video_reorder_slot {
    int occupied;
    uint16_t sequence;
    uint32_t timestamp;
    uint8_t marker;
    uint64_t received_at;
    gateway_video_packet packet;
} gateway_video_reorder_slot;

/* One producer and one consumer. A fresh queued IDR takes priority over
 * newer non-IDR frames. A frame taken by the consumer remains immutable
 * until release. Destroy after both have stopped. */
typedef struct gateway_video_queue {
    sync_mutex_t mutex;
    gateway_video_frame frames[3];
    gateway_video_reorder_slot reorder[GATEWAY_VIDEO_REORDER_WINDOW];
    unsigned reorder_count;
    uint32_t ssrc;
    uint32_t timestamp;
    uint16_t next_sequence;
    int building;
    int ready;
    int sending;
    int have_source;
    int pending;
    int incomplete;
    unsigned fragment;
    unsigned drops;
} gateway_video_queue;

void gateway_video_queue_init(gateway_video_queue *queue);
void gateway_video_queue_destroy(gateway_video_queue *queue);
void gateway_video_queue_push(gateway_video_queue *queue, const uint8_t *packet, size_t bytes,
                              uint8_t payload_type);
const gateway_video_frame *gateway_video_queue_take(gateway_video_queue *queue);
void gateway_video_queue_release(gateway_video_queue *queue);

#endif
