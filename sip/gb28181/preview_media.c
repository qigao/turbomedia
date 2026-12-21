#include "preview_media.h"
#include "ps_live.h"
#include "turbo_rtp_packet.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { PS_OVERHEAD_BYTES = 64 * 1024, AVC_AUD_BYTES = 6, MIN_RTP_BYTES = 64 };

struct gb28181_preview_tx {
    gb28181_preview_send_cb send;
    void* context;
    size_t au_capacity;
    size_t payload_capacity;
    size_t payload_bytes;
    uint32_t ssrc;
    uint32_t timestamp;
    uint16_t sequence;
    uint8_t pt;
    int synchronized;
    uint8_t wire[GB28181_PREVIEW_MAX_RTP_BYTES];
};

struct gb28181_preview_rx {
    gb28181_preview_frame_cb receive;
    void* context;
    size_t au_capacity;
    size_t ps_capacity;
    size_t ps_bytes;
    uint32_t ssrc;
    uint32_t timestamp;
    uint16_t next_sequence;
    uint8_t pt;
    int have_sequence;
    int synchronized;
    int h264_map;
    uint8_t storage[];
};

static int valid_format(const gb28181_live_sdp_t* sdp, size_t max_au)
{
    return sdp && sdp->ssrc && sdp->payload_type >= 96 && sdp->payload_type <= 127 &&
           max_au > 0 && max_au <= GB28181_PREVIEW_MAX_AU_BYTES;
}

static int recovery_keyframe(unsigned flags)
{
    const unsigned required = TM_PS_H264_IDR | TM_PS_H264_SPS | TM_PS_H264_PPS;
    return (flags & required) == required;
}

gb28181_preview_tx_t* gb28181_preview_tx_create(const gb28181_live_sdp_t* sdp,
                                               size_t max_au, size_t mtu, uint16_t sequence,
                                               gb28181_preview_send_cb send, void* context)
{
    if (!valid_format(sdp, max_au) || !send || mtu < MIN_RTP_BYTES ||
        mtu > GB28181_PREVIEW_MAX_RTP_BYTES) return NULL;
    gb28181_preview_tx_t* tx = calloc(1, sizeof(*tx));
    if (!tx) return NULL;
    tx->send = send;
    tx->context = context;
    tx->au_capacity = max_au;
    tx->payload_capacity = mtu - RTP_HEADER_SIZE;
    tx->sequence = sequence;
    tx->ssrc = sdp->ssrc;
    tx->pt = sdp->payload_type;
    return tx;
}

void gb28181_preview_tx_destroy(gb28181_preview_tx_t* tx)
{
    free(tx);
}

void gb28181_preview_tx_reset(gb28181_preview_tx_t* tx)
{
    if (!tx) return;
    tx->payload_bytes = 0;
    tx->synchronized = 0;
}

static int send_packet(gb28181_preview_tx_t* tx, int last)
{
    rtp_packet_t packet;
    int bytes = rtp_packet_build(&packet, tx->pt, tx->sequence, tx->timestamp, tx->ssrc, last,
        tx->wire + RTP_HEADER_SIZE, tx->payload_bytes, tx->wire, sizeof(tx->wire));
    tx->payload_bytes = 0;
    if (bytes < 0) return -EIO;
    /* A packet handed to the transport consumes its sequence, including
     * rejection. This preserves the discontinuity on the receiving leg. */
    ++tx->sequence;
    int result = tx->send(tx->context, tx->wire, (size_t)bytes);
    return result > 0 ? -EIO : result;
}

static int packetize(void* context, const uint8_t* data, size_t bytes, int last)
{
    gb28181_preview_tx_t* tx = context;
    while (bytes) {
        size_t available = tx->payload_capacity - tx->payload_bytes;
        size_t count = bytes < available ? bytes : available;
        memcpy(tx->wire + RTP_HEADER_SIZE + tx->payload_bytes, data, count);
        tx->payload_bytes += count;
        bytes -= count;
        data += count;
        if (tx->payload_bytes == tx->payload_capacity || (last && !bytes)) {
            int result = send_packet(tx, last && !bytes);
            if (result) return result;
        }
    }
    return 0;
}

int gb28181_preview_tx_frame(gb28181_preview_tx_t* tx, const gb28181_preview_frame_t* frame)
{
    if (!tx || !frame || !frame->annexb || !frame->bytes) return -EINVAL;
    if (frame->bytes > tx->au_capacity) {
        tx->synchronized = 0;
        return -E2BIG;
    }
    unsigned flags = tm_ps_live_h264_flags(frame->annexb, frame->bytes);
    if (!(flags & TM_PS_H264_VCL)) {
        tx->synchronized = 0;
        return -EBADMSG;
    }
    if (!tx->synchronized && !recovery_keyframe(flags)) return -EAGAIN;
    tx->timestamp = (uint32_t)frame->pts;
    int result = tm_ps_live_write_h264(frame->annexb, frame->bytes, frame->pts & TM_PS_CLOCK_MASK,
        frame->dts & TM_PS_CLOCK_MASK, flags, packetize, tx);
    tx->payload_bytes = 0;
    tx->synchronized = result == 0;
    return result;
}

gb28181_preview_rx_t* gb28181_preview_rx_create(const gb28181_live_sdp_t* sdp, size_t max_au,
                                               gb28181_preview_frame_cb receive, void* context)
{
    if (!valid_format(sdp, max_au) || !receive) return NULL;
    size_t ps_capacity = max_au + PS_OVERHEAD_BYTES;
    /* max_au is bounded above before both additions. */
    gb28181_preview_rx_t* rx = calloc(1, sizeof(*rx) + ps_capacity + max_au + AVC_AUD_BYTES);
    if (!rx) return NULL;
    rx->receive = receive;
    rx->context = context;
    rx->au_capacity = max_au + AVC_AUD_BYTES;
    rx->ps_capacity = ps_capacity;
    rx->ssrc = sdp->ssrc;
    rx->pt = sdp->payload_type;
    return rx;
}

void gb28181_preview_rx_destroy(gb28181_preview_rx_t* rx)
{
    free(rx);
}

static void discard(gb28181_preview_rx_t* rx)
{
    rx->ps_bytes = 0;
    rx->synchronized = 0;
    /* Keep learned session PSM across packet loss; a new PSM updates it. */
}

static int finish_pack(gb28181_preview_rx_t* rx, int* callback_error)
{
    if (callback_error) *callback_error = 0;
    tm_ps_video_t video;
    uint8_t* annexb = rx->storage + rx->ps_capacity;
    int result = tm_ps_live_read_h264(rx->storage, rx->ps_bytes, annexb, rx->au_capacity, &video);
    rx->ps_bytes = 0;
    if (result) {
        discard(rx);
        return result;
    }
    if (video.has_program_map) {
        rx->h264_map = video.has_h264_map;
        if (!rx->h264_map) rx->synchronized = 0;
    }
    if (!(video.nal_flags & TM_PS_H264_VCL) || !rx->h264_map ||
        (!rx->synchronized && !recovery_keyframe(video.nal_flags))) return 0;
    gb28181_preview_frame_t frame = {
        .annexb = annexb, .bytes = video.bytes,
        .pts = video.has_pts ? video.pts : rx->timestamp,
        .dts = video.has_pts ? video.dts : rx->timestamp,
        .keyframe = (video.nal_flags & TM_PS_H264_IDR) != 0
    };
    result = rx->receive(rx->context, &frame);
    if (result) {
        if (callback_error) *callback_error = 1;
        discard(rx);
        return result < 0 ? result : -EIO;
    }
    rx->synchronized = 1;
    return 1;
}

int gb28181_preview_rx_input(gb28181_preview_rx_t* rx, const uint8_t* data, size_t bytes)
{
    if (!rx || !data || !bytes) return -EINVAL;
    /* IPv4 UDP maximum, even when the receiver accepts a large peer MTU. */
    if (bytes > 65507) return -E2BIG;
    rtp_packet_t packet;
    if (rtp_packet_parse(&packet, data, bytes) || !packet.payload_len) return -EBADMSG;
    if (packet.header.ssrc != rx->ssrc || packet.header.payload_type != rx->pt) return -EINVAL;
    if (rx->have_sequence) {
        uint16_t distance = (uint16_t)(packet.header.sequence - rx->next_sequence);
        if (distance >= UINT16_C(0x8000)) return 0; /* Late or replayed datagram. */
        if (distance) discard(rx);
    }
    rx->next_sequence = (uint16_t)(packet.header.sequence + 1);
    rx->have_sequence = 1;

    static const uint8_t start_code[] = {0, 0, 1, 0xba};
    int starts_pack = packet.payload_len >= sizeof(start_code) &&
                      !memcmp(packet.payload, start_code, sizeof(start_code));
    int delivered = 0;
    if (starts_pack && rx->ps_bytes) {
        int callback_error = 0;
        delivered = finish_pack(rx, &callback_error);
        if (delivered < 0) {
            if (callback_error || delivered != -EBADMSG) return delivered;
            delivered = 0;
        }
    }
    if (starts_pack) rx->timestamp = packet.header.timestamp;
    else if (!rx->ps_bytes) return 0;
    else if (packet.header.timestamp != rx->timestamp) {
        discard(rx);
        return -EBADMSG;
    }
    if (packet.payload_len > rx->ps_capacity - rx->ps_bytes) {
        discard(rx);
        return -E2BIG;
    }
    memcpy(rx->storage + rx->ps_bytes, packet.payload, packet.payload_len);
    rx->ps_bytes += packet.payload_len;
    if (!packet.header.marker) return delivered;
    int result = finish_pack(rx, NULL);
    return result < 0 ? result : delivered + result;
}
