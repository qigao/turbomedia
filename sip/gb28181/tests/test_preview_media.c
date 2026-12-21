#include "tinytest.h"
#include "preview_media.h"
#include "preview_udp.h"
#include "turbo_rtp_packet.h"

#include <errno.h>
#include <core/platform.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <limits.h>
#include <string.h>
#include <threads/threads.h>

#ifdef TURBO_MEDIA_GB_RUNTIME_TEST
#include "preview_runtime.h"
#include "rtp-payload.h"
#include <stdatomic.h>
#endif

enum { CAPACITY = 72000, PACKETS = 72, MTU = 1200 };

static const uint8_t keyframe[] = {
    0, 0, 0, 1, 0x09, 0xf0,
    0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x0a, 0xda, 0x79, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00,
    0, 0, 0, 1, 0x68, 0xce, 0x0f, 0xc8,
    0, 0, 0, 1, 0x65, 0x88, 0x84, 0x27
};
static const uint8_t delta[] = {0, 0, 0, 1, 0x09, 0x30, 0, 0, 0, 1, 0x41, 0x9a, 0x20};
static const gb28181_live_sdp_t setup = {.payload_type = 117, .ssrc = 20009483};

static struct {
    gb28181_preview_tx_t* tx;
    gb28181_preview_rx_t* rx;
    gb28181_preview_udp_t* transmitter;
    gb28181_preview_udp_t* receiver;
#ifdef TURBO_MEDIA_GB_RUNTIME_TEST
    turbo_media_server_runtime_t* runtime;
    turbo_media_protocol_session_t* origin;
    turbo_media_protocol_session_t* destination;
    turbo_media_protocol_session_t* observer;
    gb28181_preview_runtime_player_t* player;
    gb28181_preview_runtime_rtp_publisher_t* rtp_publisher;
#endif
    uint8_t annexb[CAPACITY];
    uint8_t output[CAPACITY];
    gb28181_preview_frame_t latest;
    unsigned rendered;
    unsigned packet_count;
    unsigned reject_packet;
    struct {
        uint8_t data[MTU];
        size_t bytes;
    } wire[PACKETS];
} media;

static int save_packet(void* context, const uint8_t* packet, size_t bytes)
{
    (void)context;
    if (media.reject_packet && media.packet_count == media.reject_packet) {
        media.reject_packet = 0;
        return -ENOBUFS;
    }
    if (media.packet_count == PACKETS || bytes > MTU) return -E2BIG;
    memcpy(media.wire[media.packet_count].data, packet, bytes);
    media.wire[media.packet_count++].bytes = bytes;
    return 0;
}

static int save_frame(void* context, const gb28181_preview_frame_t* frame)
{
    (void)context;
    if (frame->bytes > sizeof(media.output)) return -E2BIG;
    memcpy(media.output, frame->annexb, frame->bytes);
    media.latest = *frame;
    media.latest.annexb = media.output;
    ++media.rendered;
    return 0;
}

static int send_au(const uint8_t* data, size_t bytes, uint64_t pts, uint64_t dts)
{
    gb28181_preview_frame_t frame = {.annexb = data, .bytes = bytes, .pts = pts, .dts = dts};
    return gb28181_preview_tx_frame(media.tx, &frame);
}

static int deliver(unsigned index)
{
    return gb28181_preview_rx_input(media.rx, media.wire[index].data, media.wire[index].bytes);
}

static void ignore_udp_rx(void* user, cnet_datagram* socket, const cnet_datagram_peer* peer,
                          const cnet_receive_view* view)
{
    (void)user;
    (void)socket;
    (void)peer;
    (void)view;
}

static void track_udp_tx(void* user, cnet_datagram* socket, const cnet_datagram_peer* peer,
                         size_t bytes, int result, uint64_t tag)
{
    (void)socket;
    (void)peer;
    (void)bytes;
    (void)result;
    (void)tag;
    if (user) ++*(unsigned*)user;
}

static void make_large_frame(size_t size)
{
    memcpy(media.annexb, keyframe, sizeof(keyframe));
    memset(media.annexb + sizeof(keyframe), 0xab, size - sizeof(keyframe));
}

struct ps_buffer {
    uint8_t data[MTU];
    size_t bytes;
    size_t offset;
};

static int read_ps(void* context, uint8_t* out, int capacity)
{
    struct ps_buffer* buffer = context;
    size_t bytes = buffer->bytes - buffer->offset;
    if (!bytes) return AVERROR_EOF;
    if (bytes > (size_t)capacity) bytes = (size_t)capacity;
    memcpy(out, buffer->data + buffer->offset, bytes);
    buffer->offset += bytes;
    return (int)bytes;
}

static int ffmpeg_packet(struct ps_buffer* buffer, AVPacket* out)
{
    AVFormatContext* input = avformat_alloc_context();
    if (!input) return -ENOMEM;
    uint8_t* read_buffer = av_malloc(512);
    AVIOContext* io = read_buffer ? avio_alloc_context(read_buffer, 512, 0, buffer, read_ps, NULL, NULL) : NULL;
    if (!io) {
        av_free(read_buffer);
        avformat_free_context(input);
        return -ENOMEM;
    }
    input->pb = io;
    input->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
    const AVInputFormat* format = av_find_input_format("mpeg");
    int result = format ? avformat_open_input(&input, NULL, format, NULL) : -ENOTSUP;
    if (!result) {
        result = av_read_frame(input, out);
        if (!result && input->streams[out->stream_index]->codecpar->codec_id != AV_CODEC_ID_H264)
            result = -ENOTSUP;
    }
    avformat_close_input(&input);
    av_freep(&io->buffer);
    avio_context_free(&io);
    return result;
}

#include "h264_picture_fixture.h"

static int decode_picture(const uint8_t* annexb, size_t size, int* width, int* height)
{
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec || size > INT_MAX) return -ENOTSUP;
    AVCodecContext* decoder = avcodec_alloc_context3(codec);
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    int result = -ENOMEM;
    if (decoder && frame && packet) {
        decoder->thread_count = 1;
        result = avcodec_open2(decoder, codec, NULL);
        if (!result) result = av_new_packet(packet, (int)size);
        if (!result) {
            memcpy(packet->data, annexb, size);
            result = avcodec_send_packet(decoder, packet);
        }
        if (!result) {
            result = avcodec_receive_frame(decoder, frame);
            if (result == AVERROR(EAGAIN)) {
                result = avcodec_send_packet(decoder, NULL);
                if (!result) result = avcodec_receive_frame(decoder, frame);
            }
        }
        if (!result) {
            *width = frame->width;
            *height = frame->height;
        }
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&decoder);
    return result;
}

#ifdef TURBO_MEDIA_GB_RUNTIME_TEST
static int save_runtime_frame(const turbo_media_frame_t* frame, void* context)
{
    const gb28181_preview_frame_t video = {
        .annexb = frame->data, .bytes = frame->size, .keyframe = frame->is_keyframe,
        .pts = (uint64_t)frame->pts, .dts = (uint64_t)frame->dts
    };
    return save_frame(context, &video);
}

static void end_runtime_observer(int status, void* context)
{
    (void)status;
    (void)context;
}

#endif

spec("GB28181 preview media") {
    before_each() {
        memset(&media, 0, sizeof(media));
        media.tx = gb28181_preview_tx_create(&setup, CAPACITY, MTU, 65534, save_packet, NULL);
        media.rx = gb28181_preview_rx_create(&setup, CAPACITY, save_frame, NULL);
    }
    after_each() {
        if (media.receiver) check_equal(gb28181_preview_udp_close(&media.receiver, 500), 0);
        if (media.transmitter) check_equal(gb28181_preview_udp_close(&media.transmitter, 500), 0);
#ifdef TURBO_MEDIA_GB_RUNTIME_TEST
        gb28181_preview_runtime_close_player(media.player);
        gb28181_preview_runtime_close_rtp_publisher(media.rtp_publisher);
        if (media.observer) turbo_media_server_protocol_session_close(media.observer);
        if (media.destination) turbo_media_server_protocol_session_close(media.destination);
        if (media.origin) turbo_media_server_protocol_session_close(media.origin);
        if (media.runtime) turbo_media_server_runtime_destroy(media.runtime);
#endif
        gb28181_preview_rx_destroy(media.rx);
        gb28181_preview_tx_destroy(media.tx);
    }
    it("wraps RTP sequence and PTS independently over a multi-PES access unit") {
        const size_t size = 66000;
        const uint64_t pts = UINT64_C(0x100000012);
        make_large_frame(size);
        check_equal(send_au(media.annexb, size, pts, pts - 180), 0);
        check_greater(media.packet_count, 3u);
        for (unsigned i = 0; i < media.packet_count; ++i) {
            rtp_packet_t packet;
            check_equal(rtp_packet_parse(&packet, media.wire[i].data, media.wire[i].bytes), 0);
            check_equal(packet.header.sequence, (uint16_t)(65534 + i));
            check_equal(packet.header.timestamp, 18u);
            check_equal(packet.header.ssrc, setup.ssrc);
            check_equal((unsigned)packet.header.payload_type, 117u);
            unsigned final = i + 1 == media.packet_count;
            check_equal((unsigned)packet.header.marker, final);
            check_equal(deliver(i), (int)final);
        }
        check_equal(media.rendered, 1u);
        check_equal(media.latest.pts, pts);
        check_equal(media.latest.dts, pts - 180);
        check_equal(media.latest.keyframe, 1);
        check_equal(media.latest.bytes, size);
        check_equal(media.latest.annexb, media.annexb, size);
    }
    it("emits a program stream independently recognized and demuxed by libavformat") {
        check_equal(send_au(keyframe, sizeof(keyframe), 90000, 86400), 0);
        check_equal(media.packet_count, 1u);
        struct ps_buffer ps = {.bytes = media.wire[0].bytes - RTP_HEADER_SIZE};
        memcpy(ps.data, media.wire[0].data + RTP_HEADER_SIZE, ps.bytes);
        AVPacket* av = av_packet_alloc();
        check_not_null(av);
        int result = ffmpeg_packet(&ps, av);
        int same = av->size == sizeof(keyframe) && !memcmp(av->data, keyframe, sizeof(keyframe));
        int64_t pts = av->pts, dts = av->dts;
        av_packet_free(&av);
        check_equal(result, 0);
        check_true(same);
        check_equal(pts, 90000);
        check_equal(dts, 86400);
    }
    it("delivers a video frame that an independent H.264 decoder can display") {
        AVPacket* encoded = av_packet_alloc();
        check_not_null(encoded);
        int result = encode_picture(encoded);
        if (!result) result = send_au(encoded->data, (size_t)encoded->size, 0, 0);
        av_packet_free(&encoded);
        check_equal(result, 0);
        for (unsigned i = 0; i < media.packet_count; ++i)
            check_equal(deliver(i), i + 1 == media.packet_count ? 1 : 0);
        check_equal(media.rendered, 1u);
        int width = 0, height = 0;
        check_equal(decode_picture(media.latest.annexb, media.latest.bytes, &width, &height), 0);
        check_equal(width, 32);
        check_equal(height, 32);
    }
    it("drops a damaged pack and dependent pictures until the next keyframe") {
        check_equal(send_au(delta, sizeof(delta), 0, 0), -EAGAIN);
        check_equal(send_au(keyframe, sizeof(keyframe), 0, 0), 0);
        check_equal(deliver(0), 1);
        make_large_frame(3000);
        check_equal(send_au(media.annexb, 3000, 3600, 3600), 0);
        check_equal(deliver(1), 0);
        check_equal(deliver(3), 0);
        check_equal(deliver(2), 0);
        check_equal(send_au(delta, sizeof(delta), 7200, 7200), 0);
        check_equal(deliver(4), 0);
        check_equal(send_au(keyframe, sizeof(keyframe), 10800, 10800), 0);
        check_equal(deliver(5), 1);
        check_equal(media.rendered, 2u);
    }
    it("finishes a markerless pack at the next start and rejects wrong SSRC") {
        check_equal(send_au(keyframe, sizeof(keyframe), 0, 0), 0);
        media.wire[0].data[1] &= 0x7f;
        check_equal(deliver(0), 0);
        check_equal(send_au(delta, sizeof(delta), 3600, 3600), 0);
        media.wire[1].data[11] ^= 1;
        check_equal(deliver(1), -EINVAL);
        media.wire[1].data[11] ^= 1;
        check_equal(deliver(1), 2);
        check_equal(media.rendered, 2u);
        check_equal(media.latest.pts, 3600u);
    }
    it("recovers on a valid IDR immediately following a corrupted markerless pack") {
        check_equal(send_au(keyframe, sizeof(keyframe), 0, 0), 0);
        check_equal(deliver(0), 1);
        check_equal(media.rendered, 1u);
        check_equal(send_au(keyframe, sizeof(keyframe), 3600, 3600), 0);
        media.wire[1].data[1] &= 0x7f;
        media.wire[1].data[RTP_HEADER_SIZE + 4] = 0x00;
        check_equal(deliver(1), 0);
        check_equal(send_au(keyframe, sizeof(keyframe), 7200, 7200), 0);
        check_equal(deliver(2), 1);
        check_equal(media.rendered, 2u);
        check_equal(media.latest.pts, 7200u);
    }
    it("rejects oversized units and reports partial-send failure before requiring a fresh IDR") {
        make_large_frame(3000);
        check_equal(send_au(media.annexb, CAPACITY + 1, 0, 0), -E2BIG);
        check_equal(media.packet_count, 0u);
        media.reject_packet = 1;
        check_equal(send_au(media.annexb, 3000, 0, 0), -ENOBUFS);
        check_equal(deliver(0), 0);
        check_equal(send_au(delta, sizeof(delta), 3600, 3600), -EAGAIN);
        check_equal(send_au(keyframe, sizeof(keyframe), 7200, 7200), 0);
        check_equal(deliver(1), 1);
        check_equal(media.rendered, 1u);
    }
    it("binds negotiated RTP/RTCP pairs and carries a preview over localhost UDP") {
        gb28181_preview_udp_config_t config = {
#if defined(_WIN32)
            .backend = NATIVE_IO_BACKEND_IOCP,
#elif defined(__APPLE__)
            .backend = NATIVE_IO_BACKEND_KQUEUE,
#else
            .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
            .address = "127.0.0.1", .max_au_bytes = CAPACITY, .mtu = MTU, .send_capacity = 4,
            .first_sequence = 17, .receiver_ssrc = 18601080, .receive = save_frame
        };
        gb28181_live_sdp_t offer = {.device_id = "34020000002000000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483};
        gb28181_live_sdp_t answer = {.device_id = "34020000001110000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483, .send_only = 1};
        check_equal(gb28181_preview_udp_bind(&config, &media.receiver, &offer.port), 0);
        check_equal(gb28181_preview_udp_bind(&config, &media.transmitter, &answer.port), 0);
        check_not_equal(offer.port, answer.port);
        check_equal(gb28181_preview_udp_start(media.receiver, &offer, &answer), 0);
        check_equal(gb28181_preview_udp_start(media.transmitter, &answer, &offer), 0);
        make_large_frame(3000);
        const gb28181_preview_frame_t frame = {.annexb = media.annexb, .bytes = 3000,
            .pts = 90000, .dts = 90000};
        check_equal(gb28181_preview_udp_send(media.transmitter, &frame), 0);
        check_equal(gb28181_preview_udp_send(media.transmitter, &frame), GB28181_PREVIEW_UDP_BACKPRESSURE);
        uint64_t deadline = monotonic_ms() + 1000;
        do {
            uint64_t now = monotonic_ms();
            check_equal(gb28181_preview_udp_poll(media.transmitter, now), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, now), 0);
            if (!media.rendered) sleep_ms(1);
        } while (!media.rendered && monotonic_ms() < deadline);
        check_equal(media.rendered, 1u);
        check_equal(media.latest.annexb, media.annexb, 3000);
        check_equal(media.latest.pts, 90000u);
    }
    it("resets UDP TX synchronization on -E2BIG and checks invalid frames first") {
        gb28181_preview_udp_config_t config = {
#if defined(_WIN32)
            .backend = NATIVE_IO_BACKEND_IOCP,
#elif defined(__APPLE__)
            .backend = NATIVE_IO_BACKEND_KQUEUE,
#else
            .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
            .address = "127.0.0.1", .max_au_bytes = 4096, .mtu = MTU, .send_capacity = 4,
            .first_sequence = 1, .receiver_ssrc = 18601080, .receive = save_frame
        };
        gb28181_live_sdp_t offer = {.device_id = "34020000002000000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483};
        gb28181_live_sdp_t answer = {.device_id = "34020000001110000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483, .send_only = 1};
        check_equal(gb28181_preview_udp_bind(&config, &media.receiver, &offer.port), 0);
        check_equal(gb28181_preview_udp_bind(&config, &media.transmitter, &answer.port), 0);
        check_equal(gb28181_preview_udp_start(media.receiver, &offer, &answer), 0);
        check_equal(gb28181_preview_udp_start(media.transmitter, &answer, &offer), 0);

        const gb28181_preview_frame_t idr = {.annexb = keyframe, .bytes = sizeof(keyframe),
            .pts = 90000, .dts = 90000};
        check_equal(gb28181_preview_udp_send(media.transmitter, &idr), 0);
        uint64_t deadline = monotonic_ms() + 1000;
        do {
            uint64_t now = monotonic_ms();
            check_equal(gb28181_preview_udp_poll(media.transmitter, now), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, now), 0);
            if (!media.rendered) sleep_ms(1);
        } while (!media.rendered && monotonic_ms() < deadline);
        check_equal(media.rendered, 1u);

        const gb28181_preview_frame_t null_frame = {.annexb = NULL, .bytes = 5000};
        const gb28181_preview_frame_t empty_frame = {.annexb = keyframe, .bytes = 0};
        check_equal(gb28181_preview_udp_send(media.transmitter, &null_frame), -EINVAL);
        check_equal(gb28181_preview_udp_send(media.transmitter, &empty_frame), -EINVAL);

        make_large_frame(4097);
        const gb28181_preview_frame_t oversized = {.annexb = media.annexb, .bytes = 4097,
            .pts = 93600, .dts = 93600};
        check_equal(gb28181_preview_udp_send(media.transmitter, &oversized), -E2BIG);

        const gb28181_preview_frame_t dependent = {.annexb = delta, .bytes = sizeof(delta),
            .pts = 97200, .dts = 97200};
        check_equal(gb28181_preview_udp_send(media.transmitter, &dependent), -EAGAIN);
        check_equal(gb28181_preview_udp_send(media.transmitter, &idr), 0);
    }
    it("survives an oversized UDP datagram (>1472B) without killing the receive leg") {
        gb28181_preview_udp_config_t config = {
#if defined(_WIN32)
            .backend = NATIVE_IO_BACKEND_IOCP,
#elif defined(__APPLE__)
            .backend = NATIVE_IO_BACKEND_KQUEUE,
#else
            .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
            .address = "127.0.0.1", .max_au_bytes = CAPACITY, .mtu = MTU, .send_capacity = 4,
            .first_sequence = 1, .receiver_ssrc = 18601080, .receive = save_frame
        };
        gb28181_live_sdp_t offer = {.device_id = "34020000002000000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483};
        gb28181_live_sdp_t answer = {.device_id = "34020000001110000001", .address = "127.0.0.1",
            .payload_type = 117, .ssrc = 20009483, .send_only = 1};
        check_equal(gb28181_preview_udp_bind(&config, &media.receiver, &offer.port), 0);
        check_equal(gb28181_preview_udp_bind(&config, &media.transmitter, &answer.port), 0);
        check_equal(gb28181_preview_udp_start(media.receiver, &offer, &answer), 0);
        check_equal(gb28181_preview_udp_start(media.transmitter, &answer, &offer), 0);

        unsigned sent = 0;
        cnet_datagram raw_tx = {0};
        cnet_datagram_config raw_cfg = CNET_DATAGRAM_CONFIG_INIT;
        raw_cfg.backend = config.backend;
        raw_cfg.host = "127.0.0.1";
        raw_cfg.port = 0;
        raw_cfg.send_capacity = 2;
        raw_cfg.request_capacity = 3;
        raw_cfg.completion_batch_capacity = 3;
        raw_cfg.max_datagram_bytes = 2048;
        raw_cfg.receive_buffer_bytes = 2048;
        raw_cfg.observer = (cnet_datagram_observer){ignore_udp_rx, track_udp_tx, &sent};
        check_equal(cnet_datagram_init(&raw_tx, &raw_cfg), 0);

        uint8_t oversized[1600];
        memset(oversized, 0x55, sizeof(oversized));
        cnet_datagram_peer target = {
            .family = CNET_DATAGRAM_ADDRESS_IPV4, .port = offer.port, .address = {127, 0, 0, 1}
        };
        check_equal(cnet_datagram_send(&raw_tx, &target, oversized, sizeof(oversized), 0), 0);
        uint64_t flush_until = monotonic_ms() + 30;
        do {
            size_t events = 0;
            check_equal(cnet_datagram_poll(&raw_tx, 0, &events), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, monotonic_ms()), 0);
            sleep_ms(1);
        } while (!sent || monotonic_ms() < flush_until);
        check_equal(cnet_datagram_stop(&raw_tx, 500), 0);
        check_equal(cnet_datagram_destroy(&raw_tx), 0);

        const gb28181_preview_frame_t frame = {.annexb = keyframe, .bytes = sizeof(keyframe),
            .pts = 18000, .dts = 18000};
        check_equal(gb28181_preview_udp_send(media.transmitter, &frame), 0);
        uint64_t deadline = monotonic_ms() + 1000;
        do {
            uint64_t now = monotonic_ms();
            check_equal(gb28181_preview_udp_poll(media.transmitter, now), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, now), 0);
            if (!media.rendered) sleep_ms(1);
        } while (!media.rendered && monotonic_ms() < deadline);
        check_equal(media.rendered, 1u);
        check_equal(media.latest.annexb, keyframe, sizeof(keyframe));
    }
#ifdef TURBO_MEDIA_GB_RUNTIME_TEST
    it("sends a runtime H.264 source through UDP PS and republishes it to a runtime subscriber") {
        const turbo_media_server_config_t runtime = {
            .max_sources = 2, .command_capacity = 4, .max_frame_bytes = CAPACITY,
            .source_config = {.max_tracks = 2, .max_subscribers = 2, .gop_capacity = 4}
        };
        media.runtime = turbo_media_server_runtime_create(&runtime);
        check_not_null(media.runtime);
        turbo_media_source_key_t origin, destination;
        check_equal(turbo_media_source_key_init(&origin, "local", "gb", "origin"), 0);
        check_equal(turbo_media_source_key_init(&destination, "local", "gb", "received"), 0);
        const turbo_media_track_info_t track = {.track_id = 5, .type = TURBO_MEDIA_TRACK_VIDEO,
            .codec_name = "H264", .clock_rate = 90000, .payload_type = 102};
        const turbo_media_protocol_session_config_t source = {
            .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
            .key = origin, .tracks = &track, .track_count = 1
        };
        check_equal(turbo_media_server_protocol_session_open(media.runtime, &source, &media.origin), 0);
        check_equal(gb28181_preview_runtime_open_player(media.runtime, &origin, 5, CAPACITY, &media.player), 0);
        check_equal(gb28181_preview_runtime_open_publisher(media.runtime, &destination, &media.destination), 0);
        turbo_media_track_metadata_t received;
        turbo_media_source_description_t description;
        check_equal(turbo_media_server_runtime_describe_source(media.runtime, &destination, &received, 1,
                    &description), 0);
        check_equal(received.clock_rate, 90000);
        const turbo_media_protocol_session_config_t consumer = {
            .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
            .key = destination, .source_generation = description.generation,
            .delivery = {.enqueue = save_runtime_frame, .terminal = end_runtime_observer}
        };
        check_equal(turbo_media_server_protocol_session_open(media.runtime, &consumer, &media.observer), 0);
        const gb28181_preview_udp_config_t config = {
#if defined(_WIN32)
            .backend = NATIVE_IO_BACKEND_IOCP,
#else
            .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
            .address = "127.0.0.1", .max_au_bytes = CAPACITY, .mtu = MTU, .send_capacity = 4,
            .receiver_ssrc = 18601080, .receive = gb28181_preview_runtime_publish, .context = media.destination
        };
        gb28181_live_sdp_t offer = {.address = "127.0.0.1", .payload_type = 117, .ssrc = 20009483};
        gb28181_live_sdp_t answer = offer;
        answer.send_only = 1;
        check_equal(gb28181_preview_udp_bind(&config, &media.receiver, &offer.port), 0);
        check_equal(gb28181_preview_udp_bind(&config, &media.transmitter, &answer.port), 0);
        check_equal(gb28181_preview_udp_start(media.receiver, &offer, &answer), 0);
        check_equal(gb28181_preview_udp_start(media.transmitter, &answer, &offer), 0);
        uint8_t transient[sizeof(keyframe)];
        memcpy(transient, keyframe, sizeof(keyframe));
        const turbo_media_frame_t frame = {.track_id = 5, .data = transient, .size = sizeof(transient),
            .pts = 7200, .dts = 3600, .is_keyframe = 1};
        check_equal(turbo_media_server_protocol_session_publish(media.origin, &frame), 0);
        memset(transient, 0, sizeof(transient));
        check_equal(gb28181_preview_runtime_send(media.player, media.transmitter), 0);
        uint64_t deadline = monotonic_ms() + 1000;
        do {
            uint64_t now = monotonic_ms();
            check_equal(gb28181_preview_udp_poll(media.transmitter, now), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, now), 0);
            if (!media.rendered) sleep_ms(1);
        } while (!media.rendered && monotonic_ms() < deadline);
        check_equal(media.rendered, 1u);
        check_equal(media.latest.annexb, keyframe, sizeof(keyframe));
        check_equal(media.latest.pts, 7200u);
        check_equal(media.latest.dts, 3600u);

        const turbo_media_frame_t next = {.track_id = 5, .data = keyframe, .size = sizeof(keyframe),
            .pts = 10800, .dts = 10800, .is_keyframe = 1};
        check_equal(turbo_media_server_protocol_session_publish(media.origin, &next), 0);
        check_equal(turbo_media_server_protocol_session_publish(media.origin, &next), 0);
        check_equal(gb28181_preview_runtime_send(media.player, media.transmitter), TURBO_MEDIA_ERR_FULL);
    }

    it("validates publish_rtp NULL inputs, drains final frame on clean EOF, and separates -E2BIG from EOF") {
        const turbo_media_server_config_t runtime = {
            .max_sources = 2, .command_capacity = 4, .max_frame_bytes = CAPACITY,
            .source_config = {.max_tracks = 2, .max_subscribers = 2, .gop_capacity = 4}
        };
        media.runtime = turbo_media_server_runtime_create(&runtime);
        check_not_null(media.runtime);
        turbo_media_source_key_t origin, rtp_key;
        check_equal(turbo_media_source_key_init(&origin, "local", "gb", "eof-origin"), 0);
        check_equal(turbo_media_source_key_init(&rtp_key, "local", "gb", "null-rtp"), 0);

        const gb28181_preview_frame_t valid_frame = {
            .annexb = keyframe, .bytes = sizeof(keyframe), .pts = 3600, .dts = 3600
        };
        check_equal(gb28181_preview_runtime_publish_rtp(NULL, &valid_frame), TURBO_MEDIA_ERR_INVALID);
        check_equal(gb28181_preview_runtime_open_rtp_publisher(media.runtime, &rtp_key,
            setup.ssrc, 1, &media.rtp_publisher), 0);
        check_equal(gb28181_preview_runtime_publish_rtp(media.rtp_publisher, NULL),
                    TURBO_MEDIA_ERR_INVALID);
        gb28181_preview_runtime_close_rtp_publisher(media.rtp_publisher);
        media.rtp_publisher = NULL;

        const turbo_media_track_info_t track = {.track_id = 5, .type = TURBO_MEDIA_TRACK_VIDEO,
            .codec_name = "H264", .clock_rate = 90000, .payload_type = 102};
        const turbo_media_protocol_session_config_t source = {
            .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
            .key = origin, .tracks = &track, .track_count = 1
        };
        check_equal(turbo_media_server_protocol_session_open(media.runtime, &source, &media.origin), 0);
        check_equal(gb28181_preview_runtime_open_player(media.runtime, &origin, 5, CAPACITY, &media.player), 0);

        const gb28181_preview_udp_config_t config = {
#if defined(_WIN32)
            .backend = NATIVE_IO_BACKEND_IOCP,
#else
            .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
            .address = "127.0.0.1", .max_au_bytes = 256, .mtu = MTU, .send_capacity = 4,
            .receiver_ssrc = 18601080, .receive = save_frame
        };
        gb28181_live_sdp_t offer = {.address = "127.0.0.1", .payload_type = 117, .ssrc = 20009483};
        gb28181_live_sdp_t answer = offer;
        answer.send_only = 1;
        check_equal(gb28181_preview_udp_bind(&config, &media.receiver, &offer.port), 0);
        check_equal(gb28181_preview_udp_bind(&config, &media.transmitter, &answer.port), 0);
        check_equal(gb28181_preview_udp_start(media.receiver, &offer, &answer), 0);
        check_equal(gb28181_preview_udp_start(media.transmitter, &answer, &offer), 0);

        /* Oversized AU exceeding UDP leg max_au_bytes returns distinct non-EOF error code. */
        make_large_frame(300);
        const turbo_media_frame_t too_big = {.track_id = 5, .data = media.annexb, .size = 300,
            .pts = 3600, .dts = 3600, .is_keyframe = 1};
        check_equal(turbo_media_server_protocol_session_publish(media.origin, &too_big), 0);
        int send_rc = gb28181_preview_runtime_send(media.player, media.transmitter);
        check_equal(send_rc, GB28181_PREVIEW_RUNTIME_ERR_FRAME_TOO_LARGE);
        check_not_equal(send_rc, TURBO_MEDIA_ERR_SOURCE_ENDED);

        /* Clean source EOF delivers the final buffered frame before reporting SOURCE_ENDED. */
        const turbo_media_frame_t final_frame = {.track_id = 5, .data = keyframe,
            .size = sizeof(keyframe), .pts = 7200, .dts = 7200, .is_keyframe = 1};
        check_equal(turbo_media_server_protocol_session_publish(media.origin, &final_frame), 0);
        turbo_media_server_protocol_session_close(media.origin);
        media.origin = NULL;

        check_equal(gb28181_preview_runtime_send(media.player, media.transmitter), TURBO_MEDIA_OK);
        uint64_t deadline = monotonic_ms() + 1000;
        do {
            uint64_t now = monotonic_ms();
            check_equal(gb28181_preview_udp_poll(media.transmitter, now), 0);
            check_equal(gb28181_preview_udp_poll(media.receiver, now), 0);
            if (!media.rendered) sleep_ms(1);
        } while (!media.rendered && monotonic_ms() < deadline);
        check_equal(media.rendered, 1u);
        check_equal(media.latest.annexb, keyframe, sizeof(keyframe));
        check_equal(media.latest.pts, 7200u);
        check_equal(gb28181_preview_runtime_send(media.player, media.transmitter),
                    TURBO_MEDIA_ERR_SOURCE_ENDED);
    }
#endif
}
