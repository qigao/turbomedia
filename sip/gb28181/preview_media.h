#ifndef TURBO_MEDIA_GB28181_PREVIEW_MEDIA_H
#define TURBO_MEDIA_GB28181_PREVIEW_MEDIA_H

#include "gb28181.h"

typedef struct gb28181_preview_tx gb28181_preview_tx_t;
typedef struct gb28181_preview_rx gb28181_preview_rx_t;

enum { GB28181_PREVIEW_MAX_AU_BYTES = 2 * 1024 * 1024, GB28181_PREVIEW_MAX_RTP_BYTES = 1472 };

typedef struct gb28181_preview_frame {
    const uint8_t* annexb;
    size_t bytes;
    uint64_t pts;
    uint64_t dts;
    int keyframe;
} gb28181_preview_frame_t;

typedef int (*gb28181_preview_send_cb)(void* context, const uint8_t* packet, size_t bytes);
typedef int (*gb28181_preview_frame_cb)(void* context, const gb28181_preview_frame_t* frame);

/* One owner per direction. Call after SDP negotiation with the selected
 * payload type and SSRC. The transport admits its peer before input. The
 * callbacks borrow their data through return and cannot reenter this object.
 * A callback returns zero for synchronous consumption or a negative error.
 * No buffers or work remain with the callbacks after destroy. */
gb28181_preview_tx_t* gb28181_preview_tx_create(const gb28181_live_sdp_t* sdp,
                                               size_t max_au_bytes, size_t mtu, uint16_t first_sequence,
                                               gb28181_preview_send_cb send, void* context);
void gb28181_preview_tx_destroy(gb28181_preview_tx_t* tx);
/* Send one H.264 Annex B access unit. PTS and DTS use 90 kHz ticks. A new or
 * interrupted sender requires an IDR with in-band SPS/PPS (-EAGAIN otherwise).
 * A partially sent frame cannot be replayed; start again at a fresh IDR. */
int gb28181_preview_tx_frame(gb28181_preview_tx_t* tx, const gb28181_preview_frame_t* frame);
/* Clear synchronization so subsequent frames require a fresh IDR with in-band SPS/PPS. */
void gb28181_preview_tx_reset(gb28181_preview_tx_t* tx);

/* max_au_bytes reserves six extra output bytes for an Annex B delimiter. */
gb28181_preview_rx_t* gb28181_preview_rx_create(const gb28181_live_sdp_t* sdp, size_t max_au_bytes,
                                               gb28181_preview_frame_cb receive, void* context);
void gb28181_preview_rx_destroy(gb28181_preview_rx_t* rx);

/* Accept one full RTP datagram and return frames delivered (0, 1 or 2), or a
 * negative error. End of a pack is the marker or the next contiguous pack
 * start. Discard damaged packs on sequence gaps and resume on an IDR with
 * in-band SPS/PPS. Late/duplicate datagrams are ignored; no reorder queue.
 * Output time is 33-bit PS PTS/DTS or, if absent, the 32-bit RTP timestamp. */
int gb28181_preview_rx_input(gb28181_preview_rx_t* rx, const uint8_t* packet, size_t bytes);

#endif
