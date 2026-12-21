#ifndef TURBO_GB_H264_PICTURE_FIXTURE_H
#define TURBO_GB_H264_PICTURE_FIXTURE_H

#include <errno.h>
#include <libavcodec/avcodec.h>
#include <string.h>

static int encode_picture(AVPacket* output)
{
    const AVCodec* codec = avcodec_find_encoder_by_name("libopenh264");
    if (!codec) return -ENOTSUP;
    AVCodecContext* encoder = avcodec_alloc_context3(codec);
    AVFrame* frame = av_frame_alloc();
    int result = -ENOMEM;
    if (encoder && frame) {
        encoder->width = frame->width = 32;
        encoder->height = frame->height = 32;
        encoder->time_base = (AVRational){1, 25};
        encoder->framerate = (AVRational){25, 1};
        encoder->pix_fmt = AV_PIX_FMT_YUV420P;
        frame->format = AV_PIX_FMT_YUV420P;
        encoder->bit_rate = 64000;
        encoder->gop_size = 1;
        encoder->thread_count = 1;
        result = avcodec_open2(encoder, codec, NULL);
        if (!result) result = av_frame_get_buffer(frame, 32);
        if (!result) {
            for (unsigned plane = 0; plane < 3; ++plane) {
                int width = plane ? frame->width / 2 : frame->width;
                int height = plane ? frame->height / 2 : frame->height;
                for (int row = 0; row < height; ++row)
                    memset(frame->data[plane] + row * frame->linesize[plane], plane ? 128 : 92, (size_t)width);
            }
            result = avcodec_send_frame(encoder, frame);
        }
        if (!result) {
            result = avcodec_receive_packet(encoder, output);
            if (result == AVERROR(EAGAIN)) {
                result = avcodec_send_frame(encoder, NULL);
                if (!result) result = avcodec_receive_packet(encoder, output);
            }
        }
    }
    av_frame_free(&frame);
    avcodec_free_context(&encoder);
    return result;
}

#endif
