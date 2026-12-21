#include "ivr_linnet.h"
#include "ivr_prompt_player.h"

#include <linnet_tts.h>
#include <miniaudio.h>
#include <stdlib.h>
#include <string.h>

enum { LINNET_RATE = 24000, LINNET_CHUNK = 1920 };

struct ivr_linnet {
    linnet_model *model;
    linnet_voice *voice;
};

struct ivr_linnet_stream {
    linnet_session *session;
    ma_data_converter converter;
    int converter_ready;
    size_t generated;
    size_t offset;
    size_t count;
    float chunk[LINNET_CHUNK];
};

void ivr_linnet_destroy(ivr_linnet_t *engine) {
    if (!engine) return;
    if (engine->voice) linnet_voice_free(engine->voice);
    if (engine->model) linnet_model_free(engine->model);
    free(engine);
}

ivr_linnet_t *ivr_linnet_create(const char *weights, const char *tokenizer, const char *voice) {
    ivr_linnet_t *engine = calloc(1, sizeof(*engine));
    if (!engine) return NULL;
    /* Parallelize across admitted calls, without a second pool per call. */
    if (linnet_model_load(weights, tokenizer, &engine->model) != LINNET_OK ||
        linnet_sample_rate(engine->model) != LINNET_RATE ||
        linnet_samples_per_step(engine->model) != LINNET_CHUNK ||
        linnet_set_threads(engine->model, 1) != LINNET_OK ||
        linnet_voice_load(voice, &engine->voice) != LINNET_OK ||
        linnet_voice_prepare(engine->model, engine->voice) != LINNET_OK) {
        ivr_linnet_destroy(engine);
        return NULL;
    }
    return engine;
}

void ivr_linnet_close(ivr_linnet_stream_t *stream) {
    if (!stream) return;
    if (stream->session) linnet_session_free(stream->session);
    if (stream->converter_ready) ma_data_converter_uninit(&stream->converter, NULL);
    free(stream);
}

ivr_linnet_stream_t *ivr_linnet_open(ivr_linnet_t *engine, const char *text, uint32_t rate) {
    ivr_linnet_stream_t *stream = calloc(1, sizeof(*stream));
    if (!stream) return NULL;
    const ma_data_converter_config config =
        ma_data_converter_config_init(ma_format_f32, ma_format_s16, 1, 1, LINNET_RATE, rate);
    if (ma_data_converter_init(&config, NULL, &stream->converter) != MA_SUCCESS) {
        free(stream);
        return NULL;
    }
    stream->converter_ready = 1;
    linnet_params params;
    linnet_default_params(engine->model, &params);
    /* Linnet reports frame-budget exhaustion as EOS. Leave a guard step
       beyond our own duration limit so truncation never succeeds silently. */
    params.max_frames = IVR_PROMPT_MAX_SECONDS * LINNET_RATE / LINNET_CHUNK + 2u;
    if (linnet_session_new(engine->model, engine->voice, &params, &stream->session) != LINNET_OK ||
        linnet_session_prime(stream->session, text) != LINNET_OK) {
        ivr_linnet_close(stream);
        return NULL;
    }
    return stream;
}

int ivr_linnet_read(ivr_linnet_stream_t *stream, int16_t *frame, size_t samples) {
    size_t filled = 0;
    while (filled < samples) {
        if (stream->offset == stream->count) {
            if (linnet_session_step(stream->session, stream->chunk, LINNET_CHUNK,
                                    &stream->count) != LINNET_OK ||
                stream->count > LINNET_CHUNK ||
                stream->count > IVR_PROMPT_MAX_SECONDS * LINNET_RATE - stream->generated)
                return -1;
            if (!stream->count) {
                if (!stream->generated) return -1;
                if (!filled) return 0;
                memset(frame + filled, 0, (samples - filled) * sizeof(*frame));
                return 1;
            }
            stream->generated += stream->count;
            stream->offset = 0;
        }
        /* First and final blocks are short. Keep both the unconsumed input
           and the resampler phase across 20 ms transport frames. */
        ma_uint64 input = stream->count - stream->offset;
        ma_uint64 output = samples - filled;
        if (ma_data_converter_process_pcm_frames(&stream->converter,
                stream->chunk + stream->offset, &input, frame + filled, &output) != MA_SUCCESS ||
            (!input && !output)) return -1;
        stream->offset += (size_t)input;
        filled += (size_t)output;
    }
    return 1;
}
