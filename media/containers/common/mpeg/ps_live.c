#include "ps_live.h"
#include "turbo_mpeg_proto.h"
#include "turbo_mpeg_util.h"

#include <errno.h>
#include <string.h>

enum {
    PACK_PREFIX_BYTES = 14, LENGTH_PREFIX_BYTES = 6, PES_OPTION_BYTES = 3,
    PES_TIMESTAMP_BYTES = 5, VIDEO_STREAM = PES_SID_VIDEO,
    PACK_START = 0xba, SYSTEM_HEADER = 0xbb, STREAM_MAP = 0xbc, PROGRAM_END = 0xb9,
    PADDING_STREAM = 0xbe, MUX_RATE = 50000
};

static uint16_t read16(const uint8_t* data)
{
    return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static uint32_t read32(const uint8_t* data)
{
    return ((uint32_t)read16(data) << 16) | read16(data + 2);
}

static uint32_t ps_crc32(const uint8_t* data, size_t bytes)
{
    /* ISO/IEC 13818-1 CRC-32, no reflection or final XOR. */
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= (uint32_t)data[i] << 24;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc & UINT32_C(0x80000000)) ? UINT32_C(0x04c11db7) : 0);
    }
    return crc;
}

unsigned tm_ps_live_h264_flags(const uint8_t* data, size_t bytes)
{
    if (!data || bytes < 4) return 0;
    unsigned flags = 0;
    size_t zeros = 0;
    int first = 1;
    for (size_t i = 0; i < bytes; ++i) {
        if (!data[i]) {
            ++zeros;
            continue;
        }
        if (data[i] == 1 && zeros >= 2) {
            if (++i == bytes || (data[i] & 0x80)) return 0;
            unsigned type = data[i] & 0x1f;
            if (!type || type >= 24) return 0;
            if (type >= 1 && type <= 5) flags |= TM_PS_H264_VCL;
            if (type == 5) flags |= TM_PS_H264_IDR;
            if (type == 7) flags |= TM_PS_H264_SPS;
            if (type == 8) flags |= TM_PS_H264_PPS;
            if (type == 9 && first) flags |= TM_PS_H264_STARTS_WITH_AUD;
            first = 0;
        } else if (first) return 0;
        zeros = 0;
    }
    return flags;
}

static void write_pack(uint8_t header[PACK_PREFIX_BYTES], uint64_t scr)
{
    nbo_w32(header, 0x00000100 | PACK_START);
    header[4] = (uint8_t)(0x44 | ((scr >> 27) & 0x38) | ((scr >> 28) & 3));
    header[5] = (uint8_t)(scr >> 20);
    header[6] = (uint8_t)(0x04 | ((scr >> 12) & 0xf8) | ((scr >> 13) & 3));
    header[7] = (uint8_t)(scr >> 5);
    header[8] = (uint8_t)(0x04 | ((scr & 31) << 3));
    header[9] = 1; /* SCR extension is zero. */
    header[10] = (uint8_t)(MUX_RATE >> 14);
    header[11] = (uint8_t)(MUX_RATE >> 6);
    header[12] = (uint8_t)((MUX_RATE << 2) | 3);
    header[13] = 0xf8; /* No stuffing bytes. */
}

static void write_program_headers(uint8_t header[35])
{
    static const uint8_t system[] = {
        0, 0, 1, SYSTEM_HEADER, 0, 9, (uint8_t)(0x80 | (MUX_RATE >> 15)),
        (uint8_t)(MUX_RATE >> 7), (uint8_t)((MUX_RATE << 1) | 1),
        0, 0x21, 0x7f, VIDEO_STREAM, 0xe8, 0
    };
    static const uint8_t map[] = {
        0, 0, 1, STREAM_MAP, 0, 14, 0xe0, 0xff, 0, 0, 0, 4,
        PSI_STREAM_H264, VIDEO_STREAM, 0, 0
    };
    memcpy(header, system, sizeof(system));
    memcpy(header + sizeof(system), map, sizeof(map));
    nbo_w32(header + sizeof(system) + sizeof(map), ps_crc32(map, sizeof(map)));
}

static void write_timestamp(uint8_t* out, unsigned prefix, uint64_t ticks)
{
    out[0] = (uint8_t)((prefix << 4) | ((ticks >> 29) & 0x0e) | 1);
    out[1] = (uint8_t)(ticks >> 22);
    out[2] = (uint8_t)(((ticks >> 14) & 0xfe) | 1);
    out[3] = (uint8_t)(ticks >> 7);
    out[4] = (uint8_t)((ticks << 1) | 1);
}

int tm_ps_live_write_h264(const uint8_t* annexb, size_t bytes, uint64_t pts, uint64_t dts,
                          unsigned flags, tm_ps_write_cb write, void* context)
{
    if (!annexb || !bytes || !write || pts > TM_PS_CLOCK_MASK || dts > TM_PS_CLOCK_MASK ||
        !(flags & TM_PS_H264_VCL)) return -EINVAL;
    uint8_t pack[PACK_PREFIX_BYTES];
    write_pack(pack, dts);
    int result = write(context, pack, sizeof(pack), 0);
    if (!result && (flags & TM_PS_H264_IDR)) {
        uint8_t headers[35];
        write_program_headers(headers);
        result = write(context, headers, sizeof(headers), 0);
    }
    static const uint8_t aud[] = {0, 0, 0, 1, 0x09, 0xf0};
    int first = 1;
    while (!result && bytes) {
        uint8_t header[LENGTH_PREFIX_BYTES + PES_OPTION_BYTES + 2 * PES_TIMESTAMP_BYTES];
        unsigned clock_bytes = first ? (pts == dts ? PES_TIMESTAMP_BYTES : 2 * PES_TIMESTAMP_BYTES) : 0;
        unsigned aud_bytes = first && !(flags & TM_PS_H264_STARTS_WITH_AUD) ? sizeof(aud) : 0;
        size_t payload = UINT16_MAX - PES_OPTION_BYTES - clock_bytes - aud_bytes;
        if (payload > bytes) payload = bytes;
        nbo_w32(header, 0x000001e0);
        nbo_w16(header + 4, (uint16_t)(PES_OPTION_BYTES + clock_bytes + aud_bytes + payload));
        header[6] = (uint8_t)(0x80 | (first ? 0x04 : 0));
        header[7] = !clock_bytes ? 0 : (clock_bytes == PES_TIMESTAMP_BYTES ? 0x80 : 0xc0);
        header[8] = (uint8_t)clock_bytes;
        if (clock_bytes)
            write_timestamp(header + 9, clock_bytes == PES_TIMESTAMP_BYTES ? 2 : 3, pts);
        if (clock_bytes == 2 * PES_TIMESTAMP_BYTES)
            write_timestamp(header + 14, 1, dts);
        result = write(context, header, LENGTH_PREFIX_BYTES + PES_OPTION_BYTES + clock_bytes, 0);
        if (!result && aud_bytes) result = write(context, aud, aud_bytes, 0);
        if (!result) result = write(context, annexb, payload, payload == bytes);
        annexb += payload;
        bytes -= payload;
        first = 0;
    }
    return result;
}

static int read_map(const uint8_t* packet, size_t bytes, int* h264)
{
    if (bytes < 16 || bytes > 1024 || !(packet[6] & 0x80) || !(packet[7] & 1) ||
        read32(packet + bytes - 4) != ps_crc32(packet, bytes - 4)) return -EBADMSG;
    size_t end = bytes - 4;
    size_t program_info = read16(packet + 8);
    if (program_info > end - 12) return -EBADMSG;
    size_t pos = 10 + program_info;
    size_t map_length = read16(packet + pos);
    pos += 2;
    if (map_length != end - pos) return -EBADMSG;
    while (pos < end) {
        if (end - pos < 4) return -EBADMSG;
        size_t info = read16(packet + pos + 2);
        if (info > end - pos - 4) return -EBADMSG;
        if (packet[pos + 1] == VIDEO_STREAM) {
            if (*h264) return -EBADMSG;
            if (packet[pos] != PSI_STREAM_H264) return -ENOTSUP;
            *h264 = 1;
        }
        pos += 4 + info;
    }
    return 0;
}

static int read_timestamp(const uint8_t* data, unsigned prefix, uint64_t* ticks)
{
    if ((data[0] >> 4) != prefix || !(data[0] & data[2] & data[4] & 1)) return -EBADMSG;
    *ticks = ((uint64_t)(data[0] & 14) << 29) | ((uint64_t)data[1] << 22) |
             ((uint64_t)(data[2] & 0xfe) << 14) | ((uint64_t)data[3] << 7) | (data[4] >> 1);
    return 0;
}

static int read_pes(const uint8_t* packet, size_t length, uint8_t* out, size_t capacity,
                    tm_ps_video_t* video)
{
    if (length < 9 || (packet[6] & 0xf0) != 0x80) return -EBADMSG;
    size_t start = (size_t)packet[8] + 9;
    if (start >= length) return -EBADMSG;
    unsigned timing = packet[7] >> 6;
    if (timing == 1) return -EBADMSG;
    if (timing >= 2) {
        uint64_t pts, dts;
        if (packet[8] < (timing == 3 ? 10u : 5u) || read_timestamp(packet + 9, timing, &pts))
            return -EBADMSG;
        dts = pts;
        if (timing == 3 && read_timestamp(packet + 14, 1, &dts)) return -EBADMSG;
        if (video->has_pts && (video->pts != pts || video->dts != dts)) return -EBADMSG;
        video->pts = pts;
        video->dts = dts;
        video->has_pts = 1;
    }
    size_t payload = length - start;
    if (payload > capacity - video->bytes) return -E2BIG;
    memcpy(out + video->bytes, packet + start, payload);
    video->bytes += payload;
    return 0;
}

int tm_ps_live_read_h264(const uint8_t* pack, size_t bytes, uint8_t* annexb,
                         size_t capacity, tm_ps_video_t* out)
{
    if (!pack || !annexb || !capacity || !out) return -EINVAL;
    if (bytes < PACK_PREFIX_BYTES || read32(pack) != 0x000001ba ||
        (pack[4] & 0xc4) != 0x44 || !(pack[6] & pack[8] & 4) || !(pack[9] & 1) ||
        (pack[12] & 3) != 3) return -EBADMSG;
    size_t pos = PACK_PREFIX_BYTES + (pack[13] & 7);
    if (pos > bytes) return -EBADMSG;
    tm_ps_video_t video = {0};
    while (pos < bytes) {
        const uint8_t* packet = pack + pos;
        size_t remaining = bytes - pos;
        if (remaining < 4 || (read32(packet) >> 8) != 1) return -EBADMSG;
        unsigned stream = packet[3];
        if (stream == PROGRAM_END) {
            if (remaining != 4) return -EBADMSG;
            break;
        }
        if (stream < SYSTEM_HEADER || remaining < LENGTH_PREFIX_BYTES)
            return -EBADMSG;
        size_t length = LENGTH_PREFIX_BYTES + (size_t)read16(packet + 4);
        if (length > remaining || (length == LENGTH_PREFIX_BYTES && stream != PADDING_STREAM))
            return -EBADMSG;
        int result = 0;
        if (stream == VIDEO_STREAM) result = read_pes(packet, length, annexb, capacity, &video);
        else if (stream == STREAM_MAP) {
            if (video.has_program_map || video.bytes) return -EBADMSG;
            video.has_program_map = 1;
            result = read_map(packet, length, &video.has_h264_map);
        } else if (stream >= 0xe0 && stream <= 0xef) return -ENOTSUP;
        if (result) return result;
        pos += length;
    }
    if (video.bytes) {
        if (video.has_program_map && !video.has_h264_map) return -ENOTSUP;
        video.nal_flags = tm_ps_live_h264_flags(annexb, video.bytes);
        if (!video.nal_flags) return -EBADMSG;
    }
    *out = video;
    return 0;
}
