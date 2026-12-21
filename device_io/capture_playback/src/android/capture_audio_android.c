/**
 * Android Audio Capture
 *
 * Uses OpenSL ES for low-latency audio capture
 * OpenSL ES is required: no alternative audio provider.
 */
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

#include <core/tlog.h>

#define BUFFER_COUNT 4

/* =============================================================================
 * Audio Context
 * ============================================================================= */

typedef struct android_audio_ctx_t {
    /* OpenSL ES objects */
    SLObjectItf engine_object;
    SLEngineItf engine;
    SLObjectItf recorder_object;
    SLRecordItf recorder;
    SLAndroidSimpleBufferQueueItf buffer_queue;

    /* Configuration */
    int sample_rate;
    int channels;

    /* Buffers */
    int16_t *buffers[BUFFER_COUNT];
    SLuint32 buffer_size;
    size_t frames_per_buffer;
    int current_buffer;

    /* State */
    atomic_bool capturing;
    atomic_uint queue_error;

    /* Callback */
    void (*on_audio)(void *user_data, const int16_t *data, size_t frames);
    void *user_data;
} android_audio_ctx_t;

int android_audio_stop(android_audio_ctx_t *ctx);

/* =============================================================================
 * OpenSL ES Implementation
 * ============================================================================= */

static void opensles_buffer_queue_callback(SLAndroidSimpleBufferQueueItf bq, void *context) {
    android_audio_ctx_t *ctx = (android_audio_ctx_t *)context;

    if (!atomic_load_explicit(&ctx->capturing, memory_order_acquire)) return;

    /* Get current buffer */
    int16_t *buffer = ctx->buffers[ctx->current_buffer];

    /* Call user callback */
    if (ctx->on_audio) {
        ctx->on_audio(ctx->user_data, buffer, ctx->frames_per_buffer);
    }

    if (!atomic_load_explicit(&ctx->capturing, memory_order_acquire)) return;
    SLresult result = (*bq)->Enqueue(bq, buffer, ctx->buffer_size);
    if (result != SL_RESULT_SUCCESS) {
        atomic_store_explicit(&ctx->queue_error, result, memory_order_release);
        atomic_store_explicit(&ctx->capturing, false, memory_order_release);
        return;
    }
    ctx->current_buffer = (ctx->current_buffer + 1) % BUFFER_COUNT;
}

static int opensles_init(android_audio_ctx_t *ctx) {
    SLresult result;

    /* Create engine */
    result = slCreateEngine(&ctx->engine_object, 0, NULL, 0, NULL, NULL);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to create OpenSL ES engine");
        return -1;
    }

    result = (*ctx->engine_object)->Realize(ctx->engine_object, SL_BOOLEAN_FALSE);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to realize engine");
        return -1;
    }

    result = (*ctx->engine_object)->GetInterface(ctx->engine_object,
                                                 SL_IID_ENGINE,
                                                 &ctx->engine);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to get engine interface");
        return -1;
    }

    /* Configure audio source */
    SLDataLocator_IODevice loc_dev = {
        SL_DATALOCATOR_IODEVICE,
        SL_IODEVICE_AUDIOINPUT,
        SL_DEFAULTDEVICEID_AUDIOINPUT,
        NULL
    };

    SLDataSource audio_src = {&loc_dev, NULL};

    /* Configure audio sink */
    SLDataLocator_AndroidSimpleBufferQueue loc_bq = {
        SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE,
        BUFFER_COUNT
    };

    SLDataFormat_PCM format_pcm = {
        SL_DATAFORMAT_PCM,
        ctx->channels,
        ctx->sample_rate * 1000,  /* mHz */
        SL_PCMSAMPLEFORMAT_FIXED_16,
        SL_PCMSAMPLEFORMAT_FIXED_16,
        ctx->channels == 1 ? SL_SPEAKER_FRONT_CENTER :
                            (SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT),
        SL_BYTEORDER_LITTLEENDIAN
    };

    SLDataSink audio_snk = {&loc_bq, &format_pcm};

    /* Create audio recorder */
    const SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
    const SLboolean req[] = {SL_BOOLEAN_TRUE};

    result = (*ctx->engine)->CreateAudioRecorder(
        ctx->engine,
        &ctx->recorder_object,
        &audio_src,
        &audio_snk,
        1,
        ids,
        req
    );

    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to create audio recorder");
        return -1;
    }

    result = (*ctx->recorder_object)->Realize(ctx->recorder_object, SL_BOOLEAN_FALSE);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to realize recorder");
        return -1;
    }

    /* Get recorder interface */
    result = (*ctx->recorder_object)->GetInterface(ctx->recorder_object,
                                                   SL_IID_RECORD,
                                                   &ctx->recorder);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to get recorder interface");
        return -1;
    }

    /* Get buffer queue interface */
    result = (*ctx->recorder_object)->GetInterface(ctx->recorder_object,
                                                   SL_IID_ANDROIDSIMPLEBUFFERQUEUE,
                                                   &ctx->buffer_queue);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to get buffer queue interface");
        return -1;
    }

    /* Register callback */
    result = (*ctx->buffer_queue)->RegisterCallback(ctx->buffer_queue,
                                                    opensles_buffer_queue_callback,
                                                    ctx);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to register callback");
        return -1;
    }

    return 0;
}

static SLresult opensles_start(android_audio_ctx_t *ctx) {
    ctx->current_buffer = 0;
    atomic_store_explicit(&ctx->queue_error, SL_RESULT_SUCCESS,
                          memory_order_relaxed);
    for (int i = 0; i < BUFFER_COUNT; i++) {
        SLresult result = (*ctx->buffer_queue)->Enqueue(ctx->buffer_queue,
                                                       ctx->buffers[i],
                                                       ctx->buffer_size);
        if (result != SL_RESULT_SUCCESS) return result;
    }

    atomic_store_explicit(&ctx->capturing, true, memory_order_release);
    return (*ctx->recorder)->SetRecordState(ctx->recorder,
                                           SL_RECORDSTATE_RECORDING);
}

static void opensles_cleanup(android_audio_ctx_t *ctx) {
    atomic_store_explicit(&ctx->capturing, false, memory_order_release);
    if (ctx->recorder_object) {
        /* Destroy waits for the native callback to exit. STOPPED and Clear
         * can generate callbacks, so neither is a restart boundary. */
        (*ctx->recorder_object)->Destroy(ctx->recorder_object);
        ctx->recorder_object = NULL;
        ctx->recorder = NULL;
        ctx->buffer_queue = NULL;
    }

    if (ctx->engine_object) {
        (*ctx->engine_object)->Destroy(ctx->engine_object);
        ctx->engine_object = NULL;
        ctx->engine = NULL;
    }
}

/* =============================================================================
 * Public API
 * ============================================================================= */

android_audio_ctx_t *android_audio_create(int sample_rate, int channels,
                                           int frame_size_ms) {
    if (sample_rate <= 0 || (channels != 1 && channels != 2) ||
        frame_size_ms <= 0) {
        return NULL;
    }
    uint64_t frames = (uint64_t)sample_rate * (uint64_t)frame_size_ms / 1000u;
    size_t frame_bytes = (size_t)channels * sizeof(int16_t);
    if (frames == 0 || frames > UINT32_MAX / frame_bytes ||
        frames > SIZE_MAX / frame_bytes) {
        return NULL;
    }

    android_audio_ctx_t *ctx = (android_audio_ctx_t *)calloc(1, sizeof(android_audio_ctx_t));
    if (!ctx) return NULL;

    ctx->sample_rate = sample_rate;
    ctx->channels = channels;
    atomic_init(&ctx->capturing, false);
    atomic_init(&ctx->queue_error, SL_RESULT_SUCCESS);
    ctx->frames_per_buffer = (size_t)frames;
    ctx->buffer_size = (SLuint32)(ctx->frames_per_buffer * frame_bytes);
    for (int i = 0; i < BUFFER_COUNT; i++) {
        ctx->buffers[i] = (int16_t *)malloc(ctx->buffer_size);
        if (!ctx->buffers[i]) {
            for (int j = 0; j < i; j++) {
                free(ctx->buffers[j]);
            }
            free(ctx);
            return NULL;
        }
    }

    /* The single configured native backend must initialize successfully. */
    if (opensles_init(ctx) != 0) {
        opensles_cleanup(ctx);
        for (int i = 0; i < BUFFER_COUNT; i++) {
            free(ctx->buffers[i]);
        }
        free(ctx);
        return NULL;
    }

    return ctx;
}

void android_audio_destroy(android_audio_ctx_t *ctx) {
    if (!ctx) return;

    android_audio_stop(ctx);
    for (int i = 0; i < BUFFER_COUNT; i++) {
        free(ctx->buffers[i]);
    }
    free(ctx);
}

int android_audio_start(android_audio_ctx_t *ctx) {
    if (!ctx || atomic_load_explicit(&ctx->capturing, memory_order_acquire)) {
        return -1;
    }

    if (!ctx->recorder_object && opensles_init(ctx) != 0) {
        opensles_cleanup(ctx);
        return -1;
    }
    SLresult result = opensles_start(ctx);
    if (result != SL_RESULT_SUCCESS) {
        opensles_cleanup(ctx);
        SALTS_LOG_ERRORF(tlog_get_default(), "capture",
                         "Failed to start OpenSL ES capture queue: {}", result);
        return -1;
    }
    return 0;
}

int android_audio_stop(android_audio_ctx_t *ctx) {
    if (!ctx) return -1;
    opensles_cleanup(ctx);
    SLresult result = atomic_exchange_explicit(&ctx->queue_error,
                                                SL_RESULT_SUCCESS,
                                                memory_order_acq_rel);
    if (result != SL_RESULT_SUCCESS) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture",
                         "Failed to requeue OpenSL ES capture buffer: {}", result);
        return -1;
    }
    return 0;
}

int android_audio_has_error(const android_audio_ctx_t *ctx) {
    return atomic_load_explicit(&ctx->queue_error, memory_order_acquire) !=
           SL_RESULT_SUCCESS;
}

void android_audio_set_callback(android_audio_ctx_t *ctx,
                                void (*callback)(void *user_data,
                                               const int16_t *data, size_t frames),
                                void *user_data) {
    if (!ctx) return;
    ctx->on_audio = callback;
    ctx->user_data = user_data;
}
