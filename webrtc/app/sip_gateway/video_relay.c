#include "video_relay.h"
#include "turbo_rtp_packet.h"

#include <core/clock.h>
#include <core/vstr.h>
#include <string.h>

enum { VIDEO_MAX_AGE_MS = 200 };

const sdp_codec_t gateway_h264_codec = {
    .payload_type = 102, .name = "H264", .clock_rate = 90000,
    .fmtp = "packetization-mode=1;profile-level-id=42e01f"
};

static int h264_profile_supported(const char *fmtp)
{
    int mode = 0;
    int profile = 0;
    int asymmetry = 0;
    while (*fmtp) {
        const char *end = strchr(fmtp, ';');
        vstr item = vstr_trim(vstr_from_buf(fmtp, end ? (size_t)(end - fmtp) : strlen(fmtp)), " \t");
        if (!item.len) return 0;
        const char *equals = memchr(item.data, '=', item.len);
        if (!equals)
            return 0;
        const size_t name_size = (size_t)(equals - item.data);
        vstr name = vstr_trim(vstr_from_buf(item.data, name_size), " \t");
        vstr value = vstr_trim(vstr_from_buf(equals + 1, item.len - name_size - 1u), " \t");
        if (vstr_ieq(name, vstr_from_cstr("packetization-mode"))) {
            if (mode || !vstr_eq(value, vstr_from_cstr("1"))) return 0;
            mode = 1;
        } else if (vstr_ieq(name, vstr_from_cstr("profile-level-id"))) {
            if (profile || !vstr_ieq(value, vstr_from_cstr("42e01f"))) return 0;
            profile = 1;
        } else if (vstr_ieq(name, vstr_from_cstr("level-asymmetry-allowed"))) {
            if (asymmetry || (!vstr_eq(value, vstr_from_cstr("0")) &&
                              !vstr_eq(value, vstr_from_cstr("1")))) return 0;
            asymmetry = 1;
        } else {
            return 0;
        }
        if (!end) break;
        fmtp = end + 1;
    }
    return mode && profile;
}

const sdp_codec_t *gateway_video_codec(const sdp_media_t *media)
{
    if (!media || media->type != SDP_MEDIA_VIDEO || !media->port ||
        media->direction != SDP_DIRECTION_SENDRECV)
        return NULL;
    /* PeerConnection selects the first H.264 payload. Validate that same
     * payload and let the endpoint constrain its SDP codec preferences. */
    for (int i = 0; i < media->codec_count; ++i) {
        const sdp_codec_t *codec = &media->codecs[i];
        if (vstr_ieq(vstr_from_cstr(codec->name), vstr_from_cstr(gateway_h264_codec.name)))
            return codec->clock_rate == gateway_h264_codec.clock_rate &&
                   codec->payload_type >= 96 && codec->payload_type <= 127 &&
                   h264_profile_supported(codec->fmtp) ? codec : NULL;
    }
    return NULL;
}

void gateway_video_queue_init(gateway_video_queue *queue)
{
    sync_mutex_init(&queue->mutex);
    queue->ready = -1;
    queue->sending = -1;
}

void gateway_video_queue_destroy(gateway_video_queue *queue)
{
    sync_mutex_destroy(&queue->mutex);
}

static int stap_valid(gateway_video_frame *frame, const uint8_t *payload, size_t bytes)
{
    if (bytes < 3u) return 0;
    while (bytes >= 3u) {
        const size_t size = (size_t)payload[0] << 8 | payload[1];
        const unsigned type = payload[2] & 31u;
        if (!size || size > bytes - 2u || (payload[2] & 0x80u) || type == 0 || type > 23u)
            return 0;
        frame->has_idr |= type == 5u;
        payload += 2u + size;
        bytes -= 2u + size;
    }
    return bytes == 0;
}

static int video_payload_valid(gateway_video_queue *queue, gateway_video_frame *frame,
                               const rtp_packet_t *packet)
{
    if (!packet->payload_len || (packet->payload[0] & 0x80u)) return 0;
    const unsigned nal = packet->payload[0] & 31u;
    if (nal >= 1u && nal <= 23u) {
        frame->has_idr |= nal == 5u;
        return queue->fragment == 0;
    }
    if (nal == 24u)
        return !queue->fragment && stap_valid(frame, packet->payload + 1, packet->payload_len - 1u);
    if (nal != 28u || packet->payload_len < 3u) return 0;
    const unsigned fu = packet->payload[1];
    const int start = (fu & 0x80u) != 0;
    const int end = (fu & 0x40u) != 0;
    const unsigned type = fu & 31u;
    const unsigned fragment = (packet->payload[0] & 0x60u) | type;
    if (type == 0 || type > 23u || (start && end) || (packet->header.marker && !end) ||
        (start ? queue->fragment != 0 : queue->fragment != fragment))
        return 0;
    frame->has_idr |= start && type == 5u;
    queue->fragment = end ? 0u : fragment;
    return 1;
}

void gateway_video_queue_push(gateway_video_queue *queue, const uint8_t *wire, size_t bytes,
                              uint8_t payload_type)
{
    rtp_packet_t packet;
    if (bytes > GATEWAY_VIDEO_PACKET_BYTES || rtp_packet_parse(&packet, wire, bytes) != 0 ||
        packet.header.payload_type != payload_type)
        return;

    sync_mutex_lock(&queue->mutex);
    const uint16_t sequence = packet.header.sequence;
    const uint16_t delta = (uint16_t)(sequence - queue->next_sequence);
    if (queue->have_source && (packet.header.ssrc != queue->ssrc || delta >= 0x8000u))
        goto done;

    gateway_video_frame *frame = &queue->frames[queue->building];
    if (queue->pending && packet.header.timestamp != queue->timestamp) {
        ++queue->drops;
        frame->count = 0;
        queue->incomplete = 0;
        queue->fragment = 0;
    }
    const uint64_t now = monotonic_ms();
    if (frame->count == 0) {
        frame->ready_at = now;
        frame->has_idr = 0;
    }
    if (!queue->incomplete)
        queue->incomplete = (queue->have_source && delta != 0) ||
                            frame->count == GATEWAY_VIDEO_FRAME_PACKETS ||
                            now - frame->ready_at > VIDEO_MAX_AGE_MS ||
                            !video_payload_valid(queue, frame, &packet);
    queue->have_source = 1;
    queue->ssrc = packet.header.ssrc;
    queue->timestamp = packet.header.timestamp;
    queue->next_sequence = (uint16_t)(sequence + 1u);
    queue->pending = !packet.header.marker;
    if (!queue->incomplete) {
        gateway_video_packet *slot = &frame->packets[frame->count++];
        slot->size = (uint16_t)bytes;
        memcpy(slot->wire, wire, bytes);
    }
    if (!queue->pending) {
        const gateway_video_frame *ready = queue->ready >= 0 ? &queue->frames[queue->ready] : NULL;
        const int keep_idr = ready && ready->has_idr && !frame->has_idr &&
                             now - ready->ready_at <= VIDEO_MAX_AGE_MS;
        if (!queue->incomplete && !keep_idr) {
            if (queue->ready >= 0) ++queue->drops;
            queue->ready = queue->building;
            for (int i = 0; i < 3; ++i) {
                if (i != queue->ready && i != queue->sending) {
                    queue->building = i;
                    break;
                }
            }
        } else {
            ++queue->drops;
        }
        queue->frames[queue->building].count = 0;
        queue->incomplete = 0;
        queue->fragment = 0;
    }
done:
    sync_mutex_unlock(&queue->mutex);
}

const gateway_video_frame *gateway_video_queue_take(gateway_video_queue *queue)
{
    const gateway_video_frame *frame = NULL;
    sync_mutex_lock(&queue->mutex);
    if (queue->sending < 0 && queue->ready >= 0) {
        const int ready = queue->ready;
        queue->ready = -1;
        if (monotonic_ms() - queue->frames[ready].ready_at <= VIDEO_MAX_AGE_MS) {
            queue->sending = ready;
            frame = &queue->frames[ready];
        } else {
            ++queue->drops;
        }
    }
    sync_mutex_unlock(&queue->mutex);
    return frame;
}

void gateway_video_queue_release(gateway_video_queue *queue)
{
    sync_mutex_lock(&queue->mutex);
    queue->sending = -1;
    sync_mutex_unlock(&queue->mutex);
}
