/**
 * Android Capture Dispatcher
 *
 * Adapts the Android native capture backends to the Salts capture API.
 * Screen frames require the application-owned Java MediaProjection surface.
 */

#include "capture_video_backend.h"
#include <turbomedia/capture.h>
#include <turbomedia/capture_android.h>

#include <android/api-level.h>
#if __ANDROID_API__ < 26
#error MediaProjection Capture requires Android API 26
#endif
#include <android/native_window_jni.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <jni.h>
#include <media/NdkImage.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ANDROID_STREAM_CONFIGURATION_OUTPUT 0
#define ANDROID_AUDIO_MAX_FRAME_SIZE_MS 2000
typedef struct android_camera_ctx_t android_camera_ctx_t;
typedef struct android_audio_ctx_t android_audio_ctx_t;
typedef struct android_screen_ctx_t android_screen_ctx_t;

extern android_camera_ctx_t *android_camera_create(int width, int height,
                                                   int min_framerate,
                                                   int max_framerate,
                                                   const char *camera_id);
extern void android_camera_destroy(android_camera_ctx_t *ctx);
extern int android_camera_start(android_camera_ctx_t *ctx);
extern int android_camera_stop(android_camera_ctx_t *ctx);
extern int android_camera_has_error(android_camera_ctx_t *ctx);
extern void android_camera_set_callback(android_camera_ctx_t *ctx,
                                        void (*callback)(void *user_data,
                                                         const uint8_t *data,
                                                         size_t len,
                                                         int width,
                                                         int height,
                                                         int64_t timestamp_us),
                                        void *user_data);

extern android_audio_ctx_t *android_audio_create(int sample_rate, int channels,
                                                 int frame_size_ms);
extern void android_audio_destroy(android_audio_ctx_t *ctx);
extern int android_audio_start(android_audio_ctx_t *ctx);
extern int android_audio_stop(android_audio_ctx_t *ctx);
extern int android_audio_has_error(const android_audio_ctx_t *ctx);
extern void android_audio_set_callback(android_audio_ctx_t *ctx,
                                       void (*callback)(void *user_data,
                                                        const int16_t *data,
                                                        size_t frames),
                                       void *user_data);

extern int android_screen_create(int width, int height, int framerate,
                                 android_screen_ctx_t **out_ctx);
extern void android_screen_destroy(android_screen_ctx_t *ctx);
extern int android_screen_start(android_screen_ctx_t *ctx, jobject media_projection);
extern int android_screen_commit_start(android_screen_ctx_t *ctx);
extern int android_screen_stop(android_screen_ctx_t *ctx);
extern void android_screen_set_callback(android_screen_ctx_t *ctx,
                                        void (*callback)(void *user_data,
                                                         const uint8_t *data,
                                                         size_t len,
                                                         int width,
                                                         int height,
                                                         int64_t timestamp_us),
                                        void *user_data);
extern ANativeWindow *android_screen_get_surface(android_screen_ctx_t *ctx);
extern uint64_t android_screen_get_frame_count(
    const android_screen_ctx_t *ctx);

typedef struct {
    android_audio_ctx_t *native;
    int channels;
} android_audio_platform_t;

typedef struct {
    android_camera_ctx_t *native;
    int sensor_degrees;
    int front_facing;
} android_video_platform_t;

typedef struct {
    char camera_id[128];
    ACameraManager *manager;
    ACameraMetadata *metadata;
} android_video_device_ctx_t;

typedef struct {
    android_screen_ctx_t *native;
} android_screen_platform_t;

typedef struct {
    capture_t base;
    pthread_mutex_t callback_mutex;
} android_capture_t;

static capture_t *android_capture_alloc(void) {
    android_capture_t *capture = calloc(1, sizeof(*capture));
    if (!capture) return NULL;
    if (pthread_mutex_init(&capture->callback_mutex, NULL) != 0) {
        free(capture);
        return NULL;
    }
    return &capture->base;
}

static void android_capture_free(capture_t *capture) {
    if (!capture) return;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_destroy(&owner->callback_mutex);
    free(owner);
}

static void android_capture_notify(capture_t *capture, capture_state_t state) {
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    capture_state_cb cb = capture->state_cb;
    void *user_data = capture->user_data;
    pthread_mutex_unlock(&owner->callback_mutex);
    if (cb) cb(capture, state, user_data);
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void android_audio_callback(void *user_data, const int16_t *data, size_t frames) {
    capture_t *capture = (capture_t *)user_data;
    android_capture_t *owner = (android_capture_t *)capture;
    android_audio_platform_t *platform = capture->platform_ctx;
    pthread_mutex_lock(&owner->callback_mutex);
    audio_capture_cb cb = capture->audio_cb;
    void *callback_data = capture->user_data;
    pthread_mutex_unlock(&owner->callback_mutex);

    size_t len = frames * (size_t)platform->channels * sizeof(int16_t);
    if (cb) cb(capture, (const uint8_t *)data, len, now_us(), callback_data);
}

static void android_video_callback(void *user_data,
                                   const uint8_t *data,
                                   size_t len,
                                   int width,
                                   int height,
                                   int64_t timestamp_us) {
    capture_t *capture = (capture_t *)user_data;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    video_capture_cb cb = capture->video_cb;
    void *callback_data = capture->user_data;
    pthread_mutex_unlock(&owner->callback_mutex);
    if (cb) cb(capture, data, len, width, height,
               (uint64_t)timestamp_us, callback_data);
}

int capture_list_audio_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    memset(&devices[0], 0, sizeof(devices[0]));
    devices[0].index = 0;
    devices[0].type = SALTS_CAPTURE_TYPE_AUDIO;
    devices[0].is_default = 1;
    strncpy(devices[0].id, "default", sizeof(devices[0].id) - 1);
    strncpy(devices[0].name, "Default Microphone", sizeof(devices[0].name) - 1);
    return 1;
}

static int camera_lens_facing(const ACameraMetadata *metadata) {
    ACameraMetadata_const_entry entry = {0};
    if (ACameraMetadata_getConstEntry(metadata, ACAMERA_LENS_FACING, &entry) != ACAMERA_OK ||
        entry.count == 0) return -1;
    return entry.data.u8[0];
}

int capture_list_video_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    ACameraManager *manager = ACameraManager_create();
    if (!manager) return -1;
    ACameraIdList *ids = NULL;
    if (ACameraManager_getCameraIdList(manager, &ids) != ACAMERA_OK || !ids) {
        ACameraManager_delete(manager);
        return -1;
    }

    int back = 0;
    int front = 0;
    for (int i = 0; i < ids->numCameras; ++i) {
        ACameraMetadata *metadata = NULL;
        if (ACameraManager_getCameraCharacteristics(manager, ids->cameraIds[i], &metadata) != ACAMERA_OK ||
            !metadata) continue;
        const int facing = camera_lens_facing(metadata);
        back |= facing == ACAMERA_LENS_FACING_BACK;
        front |= facing == ACAMERA_LENS_FACING_FRONT;
        ACameraMetadata_free(metadata);
        if (back && front) break;
    }
    ACameraManager_deleteCameraIdList(ids);
    ACameraManager_delete(manager);

    int count = 0;
    if (back) {
        devices[count++] = (capture_device_t){
            .id = "back", .name = "Back Camera", .type = SALTS_CAPTURE_TYPE_VIDEO, .is_default = 1
        };
    }
    if (front && count < max_count) {
        devices[count] = (capture_device_t){
            .id = "front", .name = "Front Camera", .type = SALTS_CAPTURE_TYPE_VIDEO,
            .index = count, .is_default = count == 0
        };
        ++count;
    }
    return count;
}

static int android_video_mode_from_metadata(
    const ACameraMetadata *metadata,
    uint64_t mode_id,
    video_native_mode_t *mode,
    int *out_min_framerate,
    int *out_max_framerate) {
    ACameraMetadata_const_entry configurations;
    ACameraMetadata_const_entry fps_ranges;
    ACameraMetadata_const_entry min_frame_durations;
    uint32_t stream_index = (uint32_t)(mode_id >> 32);
    uint32_t fps_index = (uint32_t)mode_id;
    uint32_t configuration_offset;
    uint32_t fps_offset;
    int32_t min_framerate;
    int32_t max_framerate;
    int64_t min_frame_duration = 0;

    if (!metadata || !mode ||
        ACameraMetadata_getConstEntry(
            metadata, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
            &configurations) != ACAMERA_OK ||
        ACameraMetadata_getConstEntry(
            metadata, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
            &fps_ranges) != ACAMERA_OK ||
        ACameraMetadata_getConstEntry(
            metadata, ACAMERA_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
            &min_frame_durations) != ACAMERA_OK) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    configuration_offset = stream_index * 4u;
    fps_offset = fps_index * 2u;
    if (configuration_offset + 3u >= configurations.count ||
        fps_offset + 1u >= fps_ranges.count ||
        configurations.data.i32[configuration_offset] !=
            AIMAGE_FORMAT_YUV_420_888 ||
        configurations.data.i32[configuration_offset + 3u] !=
            ANDROID_STREAM_CONFIGURATION_OUTPUT) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    min_framerate = fps_ranges.data.i32[fps_offset];
    max_framerate = fps_ranges.data.i32[fps_offset + 1u];
    if (configurations.data.i32[configuration_offset + 1u] <= 0 ||
        configurations.data.i32[configuration_offset + 2u] <= 0 ||
        min_framerate <= 0 || max_framerate != min_framerate) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    for (uint32_t offset = 0; offset + 3u < min_frame_durations.count;
         offset += 4u) {
        if (min_frame_durations.data.i64[offset] ==
                configurations.data.i32[configuration_offset] &&
            min_frame_durations.data.i64[offset + 1u] ==
                configurations.data.i32[configuration_offset + 1u] &&
            min_frame_durations.data.i64[offset + 2u] ==
                configurations.data.i32[configuration_offset + 2u]) {
            min_frame_duration = min_frame_durations.data.i64[offset + 3u];
            break;
        }
    }
    if (min_frame_duration <= 0 ||
        max_framerate > INT64_C(1000000000) / min_frame_duration) {
        return SALTS_CAPTURE_ERR_UNSUPPORTED;
    }

    mode->width = configurations.data.i32[configuration_offset + 1u];
    mode->height = configurations.data.i32[configuration_offset + 2u];
    mode->framerate_numerator = (uint32_t)max_framerate;
    mode->framerate_denominator = 1;
    mode->format = SALTS_VIDEO_CAPTURE_FORMAT_I420;
    mode->mode_id = mode_id;
    if (out_min_framerate) *out_min_framerate = min_framerate;
    if (out_max_framerate) *out_max_framerate = max_framerate;
    return SALTS_CAPTURE_OK;
}

static int android_video_device_open(const char *device_id,
                                     void **backend_ctx) {
    android_video_device_ctx_t *ctx;
    ACameraManager *manager;
    ACameraIdList *camera_ids = NULL;
    int use_facing;
    int requested_facing;

    if (!backend_ctx) return SALTS_CAPTURE_ERR_FORMAT;
    *backend_ctx = NULL;
    use_facing = !device_id || !device_id[0] ||
                 strcmp(device_id, "back") == 0 ||
                 strcmp(device_id, "front") == 0;
    requested_facing = device_id && strcmp(device_id, "front") == 0
                           ? ACAMERA_LENS_FACING_FRONT
                           : ACAMERA_LENS_FACING_BACK;

    manager = ACameraManager_create();
    if (!manager ||
        ACameraManager_getCameraIdList(manager, &camera_ids) != ACAMERA_OK ||
        !camera_ids) {
        if (camera_ids) ACameraManager_deleteCameraIdList(camera_ids);
        if (manager) ACameraManager_delete(manager);
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    ctx = (android_video_device_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        ACameraManager_deleteCameraIdList(camera_ids);
        ACameraManager_delete(manager);
        return SALTS_CAPTURE_ERR_NOMEM;
    }
    ctx->manager = manager;

    for (int i = 0; i < camera_ids->numCameras; ++i) {
        const char *camera_id = camera_ids->cameraIds[i];
        ACameraMetadata *metadata = NULL;
        int matches = !use_facing && device_id &&
                      strcmp(device_id, camera_id) == 0;

        if (ACameraManager_getCameraCharacteristics(
                manager, camera_id, &metadata) != ACAMERA_OK || !metadata) {
            continue;
        }
        if (use_facing && camera_lens_facing(metadata) == requested_facing) {
            matches = 1;
        }
        if (matches && strlen(camera_id) < sizeof(ctx->camera_id)) {
            memcpy(ctx->camera_id, camera_id, strlen(camera_id) + 1);
            ctx->metadata = metadata;
            break;
        }
        ACameraMetadata_free(metadata);
    }
    ACameraManager_deleteCameraIdList(camera_ids);

    if (!ctx->metadata) {
        ACameraManager_delete(ctx->manager);
        free(ctx);
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    *backend_ctx = ctx;
    return SALTS_CAPTURE_OK;
}

static void android_video_device_close(void *backend_ctx) {
    android_video_device_ctx_t *ctx =
        (android_video_device_ctx_t *)backend_ctx;
    if (!ctx) return;
    if (ctx->metadata) ACameraMetadata_free(ctx->metadata);
    if (ctx->manager) ACameraManager_delete(ctx->manager);
    free(ctx);
}

static int android_video_device_list_modes(
    void *backend_ctx,
    int standard_fps_only,
    video_native_mode_t *modes,
    size_t capacity,
    size_t *out_count) {
    android_video_device_ctx_t *ctx =
        (android_video_device_ctx_t *)backend_ctx;
    ACameraMetadata_const_entry configurations;
    ACameraMetadata_const_entry fps_ranges;
    uint32_t stream_count;
    uint32_t fps_count;
    size_t count = 0;

    if (!ctx || !modes || capacity == 0 || !out_count) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }
    if (ACameraMetadata_getConstEntry(
            ctx->metadata, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
            &configurations) != ACAMERA_OK ||
        ACameraMetadata_getConstEntry(
            ctx->metadata, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
            &fps_ranges) != ACAMERA_OK) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    memset(modes, 0, sizeof(*modes) * capacity);
    stream_count = configurations.count / 4u;
    fps_count = fps_ranges.count / 2u;
    for (uint32_t stream_index = 0; stream_index < stream_count;
         ++stream_index) {
        for (uint32_t fps_index = 0; fps_index < fps_count; ++fps_index) {
            uint64_t mode_id = ((uint64_t)stream_index << 32) | fps_index;
            video_native_mode_t mode = {0};
            if (android_video_mode_from_metadata(ctx->metadata, mode_id, &mode,
                                                 NULL, NULL) == SALTS_CAPTURE_OK &&
                (!standard_fps_only || video_mode_is_standard_fps(&mode))) {
                modes[count++] = mode;
                if (count == capacity) goto done;
            }
        }
    }

done:
    *out_count = count;
    return SALTS_CAPTURE_OK;
}

int capture_list_screens(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    memset(&devices[0], 0, sizeof(devices[0]));
    devices[0].index = 0;
    devices[0].type = SALTS_CAPTURE_TYPE_SCREEN;
    devices[0].is_default = 1;
    strncpy(devices[0].id, "screen:0", sizeof(devices[0].id) - 1);
    strncpy(devices[0].name, "Device Screen", sizeof(devices[0].name) - 1);
    return 1;
}

int capture_list_gpu_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return SALTS_CAPTURE_ERR_NOMEM;
    return 0;
}

capture_t *audio_capture_create(const char *device_id,
                                            const audio_capture_config_t *config) {
    if ((device_id && device_id[0] && strcmp(device_id, "default") != 0) ||
        (config &&
         ((config->sample_rate != 8000 && config->sample_rate != 16000 &&
           config->sample_rate != 24000 && config->sample_rate != 48000) ||
          (config->channels != 1 && config->channels != 2) ||
          config->bits_per_sample != 16 ||
          config->frame_size_ms <= 0 ||
          config->frame_size_ms > ANDROID_AUDIO_MAX_FRAME_SIZE_MS))) {
        return NULL;
    }

    capture_t *capture = android_capture_alloc();
    android_audio_platform_t *platform =
        (android_audio_platform_t *)calloc(1, sizeof(*platform));
    if (!capture || !platform) {
        android_capture_free(capture);
        free(platform);
        return NULL;
    }

    int sample_rate = (config && config->sample_rate > 0) ? config->sample_rate : 48000;
    int channels = (config && config->channels > 0) ? config->channels : 1;
    int frame_size_ms = config ? config->frame_size_ms : 10;
    platform->native = android_audio_create(sample_rate, channels,
                                             frame_size_ms);
    platform->channels = channels;
    if (!platform->native) {
        free(platform);
        android_capture_free(capture);
        return NULL;
    }

    capture->type = SALTS_CAPTURE_TYPE_AUDIO;
    capture->state = SALTS_CAPTURE_STATE_STOPPED;
    capture->platform_ctx = platform;
    android_audio_set_callback(platform->native, android_audio_callback, capture);
    return capture;
}

static int android_video_device_create_capture(
    void *backend_ctx,
    const video_native_mode_t *mode,
    capture_t **out_capture) {
    android_video_device_ctx_t *device =
        (android_video_device_ctx_t *)backend_ctx;
    ACameraMetadata *metadata = NULL;
    video_native_mode_t actual_mode;
    capture_t *capture;
    android_video_platform_t *platform;
    int min_framerate = 0;
    int max_framerate = 0;

    if (!device || !mode || !out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;
    if (ACameraManager_getCameraCharacteristics(
            device->manager, device->camera_id, &metadata) != ACAMERA_OK ||
        !metadata) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    if (android_video_mode_from_metadata(
            metadata, mode->mode_id, &actual_mode,
            &min_framerate, &max_framerate) != SALTS_CAPTURE_OK ||
        actual_mode.width != mode->width ||
        actual_mode.height != mode->height ||
        actual_mode.framerate_numerator != mode->framerate_numerator ||
        actual_mode.framerate_denominator != mode->framerate_denominator ||
        actual_mode.format != mode->format ||
        actual_mode.mode_id != mode->mode_id) {
        ACameraMetadata_free(metadata);
        return SALTS_CAPTURE_ERR_FORMAT;
    }
    ACameraMetadata_free(metadata);

    capture = android_capture_alloc();
    platform = (android_video_platform_t *)calloc(1, sizeof(*platform));
    if (!capture || !platform) {
        android_capture_free(capture);
        free(platform);
        return SALTS_CAPTURE_ERR_NOMEM;
    }
    platform->native = android_camera_create(
        mode->width, mode->height, min_framerate, max_framerate,
        device->camera_id);
    if (!platform->native) {
        free(platform);
        android_capture_free(capture);
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    ACameraMetadata_const_entry orientation = {0};
    if (ACameraMetadata_getConstEntry(device->metadata, ACAMERA_SENSOR_ORIENTATION,
                                      &orientation) == ACAMERA_OK && orientation.count > 0)
        platform->sensor_degrees = orientation.data.i32[0];
    platform->front_facing = camera_lens_facing(device->metadata) == ACAMERA_LENS_FACING_FRONT;

    capture->type = SALTS_CAPTURE_TYPE_VIDEO;
    capture->state = SALTS_CAPTURE_STATE_STOPPED;
    capture->platform_ctx = platform;
    android_camera_set_callback(platform->native,
                                android_video_callback, capture);
    *out_capture = capture;
    return SALTS_CAPTURE_OK;
}

int android_video_capture_rotation(const capture_t *capture, int display_degrees) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO || !capture->platform_ctx) return 0;
    const android_video_platform_t *platform = capture->platform_ctx;
    const int display = display_degrees % 360;
    return (platform->sensor_degrees + (platform->front_facing ? display : -display) + 360) % 360;
}

const video_backend_ops_t *video_platform_backend(void) {
    static const video_backend_ops_t ops = {
        android_video_device_open,
        android_video_device_close,
        android_video_device_list_modes,
        android_video_device_create_capture
    };
    return &ops;
}

static int android_screen_capture_create_impl(int width, int height, int framerate,
                                         capture_t **out_capture) {
    if (!out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;
    if (width <= 0 || height <= 0 || framerate <= 0) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    capture_t *capture = android_capture_alloc();
    android_screen_platform_t *platform =
        (android_screen_platform_t *)calloc(1, sizeof(*platform));
    if (!capture || !platform) {
        android_capture_free(capture);
        free(platform);
        return SALTS_CAPTURE_ERR_NOMEM;
    }

    int result = android_screen_create(width, height, framerate,
                                       &platform->native);
    if (result != SALTS_CAPTURE_OK) {
        free(platform);
        android_capture_free(capture);
        return result;
    }

    capture->type = SALTS_CAPTURE_TYPE_SCREEN;
    capture->state = SALTS_CAPTURE_STATE_STOPPED;
    capture->platform_ctx = platform;
    android_screen_set_callback(platform->native, android_video_callback, capture);
    *out_capture = capture;
    return SALTS_CAPTURE_OK;
}

capture_t *screen_capture_create(const screen_capture_config_t *config) {
    capture_t *capture = NULL;
    int framerate = (config && config->framerate > 0) ? config->framerate : 30;
    if (android_screen_capture_create_impl(1280, 720, framerate, &capture) !=
        SALTS_CAPTURE_OK) {
        return NULL;
    }
    return capture;
}

int android_screen_capture_create(
    const android_screen_capture_config_t *config,
    capture_t **out_capture) {
    if (!out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;
    if (!config) return SALTS_CAPTURE_ERR_FORMAT;
    return android_screen_capture_create_impl(config->width, config->height,
                                         config->framerate, out_capture);
}

int android_screen_capture_get_surface(JNIEnv *env,
                                             capture_t *capture,
                                             jobject *out_surface) {
    android_screen_platform_t *platform;
    ANativeWindow *window;

    if (!out_surface) return SALTS_CAPTURE_ERR_FORMAT;
    *out_surface = NULL;
    if (!env || !capture || capture->type != SALTS_CAPTURE_TYPE_SCREEN ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    platform = (android_screen_platform_t *)capture->platform_ctx;
    if (!platform->native) return SALTS_CAPTURE_ERR_FORMAT;
    window = android_screen_get_surface(platform->native);
    if (!window) return SALTS_CAPTURE_ERR_DEVICE;

    *out_surface = ANativeWindow_toSurface(env, window);
    return *out_surface ? SALTS_CAPTURE_OK : SALTS_CAPTURE_ERR_DEVICE;
}

int android_screen_capture_get_frame_count(
    const capture_t *capture, uint64_t *out_frame_count) {
    const android_screen_platform_t *platform;

    if (!out_frame_count) return SALTS_CAPTURE_ERR_FORMAT;
    *out_frame_count = 0;
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_SCREEN ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    platform = (const android_screen_platform_t *)capture->platform_ctx;
    if (!platform->native) return SALTS_CAPTURE_ERR_FORMAT;
    *out_frame_count = android_screen_get_frame_count(platform->native);
    return SALTS_CAPTURE_OK;
}

void audio_capture_set_callback(capture_t *capture,
                                      audio_capture_cb cb,
                                      void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_AUDIO) return;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    capture->audio_cb = cb;
    capture->user_data = user_data;
    pthread_mutex_unlock(&owner->callback_mutex);
}

void video_capture_set_callback(capture_t *capture,
                                      video_capture_cb cb,
                                      void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO) return;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    capture->video_cb = cb;
    capture->user_data = user_data;
    pthread_mutex_unlock(&owner->callback_mutex);
}

void screen_capture_set_callback(capture_t *capture,
                                       video_capture_cb cb,
                                       void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_SCREEN) return;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    capture->video_cb = cb;
    capture->user_data = user_data;
    pthread_mutex_unlock(&owner->callback_mutex);
}

int video_capture_get_control_range(capture_t *capture,
                                          camera_control_t control,
                                          camera_control_range_t *range) {
    (void)capture;
    (void)control;
    if (!range) return SALTS_CAPTURE_ERR_DEVICE;
    memset(range, 0, sizeof(*range));
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_set_control(capture_t *capture,
                                    camera_control_t control,
                                    int value) {
    (void)capture;
    (void)control;
    (void)value;
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_get_control(capture_t *capture,
                                    camera_control_t control,
                                    int *value) {
    (void)capture;
    (void)control;
    if (value) *value = 0;
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_set_crop(capture_t *capture,
                                 const video_crop_t *crop) {
    (void)capture;
    (void)crop;
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_get_crop(capture_t *capture,
                                 video_crop_t *crop) {
    (void)capture;
    if (!crop) return SALTS_CAPTURE_ERR_DEVICE;
    memset(crop, 0, sizeof(*crop));
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int capture_start(capture_t *capture) {
    if (!capture) return -1;
    capture_state_t state = capture_get_state(capture);
    if (state == SALTS_CAPTURE_STATE_RUNNING) return 0;
    if (state == SALTS_CAPTURE_STATE_ERROR &&
        __atomic_load_n(&capture->state, __ATOMIC_ACQUIRE) ==
            SALTS_CAPTURE_STATE_RUNNING) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STARTING, __ATOMIC_RELEASE);

    int result = -1;
    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO: {
            android_audio_platform_t *platform =
                (android_audio_platform_t *)capture->platform_ctx;
            result = platform ? android_audio_start(platform->native) : -1;
            break;
        }
        case SALTS_CAPTURE_TYPE_VIDEO: {
            android_video_platform_t *platform =
                (android_video_platform_t *)capture->platform_ctx;
            result = platform ? android_camera_start(platform->native) : -1;
            break;
        }
        case SALTS_CAPTURE_TYPE_SCREEN: {
            android_screen_platform_t *platform =
                (android_screen_platform_t *)capture->platform_ctx;
            /* The Java layer owns MediaProjection and attaches the native
             * ImageReader surface before it produces frames.  Preserve the
             * public native lifecycle while that external surface is idle. */
            result = platform ? android_screen_start(platform->native, NULL) : -1;
            if (result == 0) {
                __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_RUNNING,
                                 __ATOMIC_RELEASE);
                result = android_screen_commit_start(platform->native);
            }
            break;
        }
        default:
            result = -1;
            break;
    }

    state = result == 0 ? SALTS_CAPTURE_STATE_RUNNING : SALTS_CAPTURE_STATE_ERROR;
    __atomic_store_n(&capture->state, state, __ATOMIC_RELEASE);
    android_capture_notify(capture, state);
    return result;
}

void capture_stop(capture_t *capture) {
    if (!capture || capture_get_state(capture) == SALTS_CAPTURE_STATE_STOPPED) return;

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STOPPING, __ATOMIC_RELEASE);

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO: {
            android_audio_platform_t *platform =
                (android_audio_platform_t *)capture->platform_ctx;
            if (platform) android_audio_stop(platform->native);
            break;
        }
        case SALTS_CAPTURE_TYPE_VIDEO: {
            android_video_platform_t *platform =
                (android_video_platform_t *)capture->platform_ctx;
            if (platform) android_camera_stop(platform->native);
            break;
        }
        case SALTS_CAPTURE_TYPE_SCREEN: {
            android_screen_platform_t *platform =
                (android_screen_platform_t *)capture->platform_ctx;
            if (platform) android_screen_stop(platform->native);
            break;
        }
        default:
            break;
    }

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STOPPED, __ATOMIC_RELEASE);
    android_capture_notify(capture, SALTS_CAPTURE_STATE_STOPPED);
}

void capture_destroy(capture_t *capture) {
    if (!capture) return;

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO: {
            android_audio_platform_t *platform =
                (android_audio_platform_t *)capture->platform_ctx;
            if (platform) {
                android_audio_destroy(platform->native);
                free(platform);
            }
            break;
        }
        case SALTS_CAPTURE_TYPE_VIDEO: {
            android_video_platform_t *platform =
                (android_video_platform_t *)capture->platform_ctx;
            if (platform) {
                android_camera_destroy(platform->native);
                free(platform);
            }
            break;
        }
        case SALTS_CAPTURE_TYPE_SCREEN: {
            android_screen_platform_t *platform =
                (android_screen_platform_t *)capture->platform_ctx;
            if (platform) {
                android_screen_destroy(platform->native);
                free(platform);
            }
            break;
        }
        default:
            break;
    }

    android_capture_free(capture);
}

capture_state_t capture_get_state(capture_t *capture) {
    if (!capture) return SALTS_CAPTURE_STATE_STOPPED;
    capture_state_t state = __atomic_load_n(&capture->state, __ATOMIC_ACQUIRE);
    if (state == SALTS_CAPTURE_STATE_RUNNING) {
        if (capture->type == SALTS_CAPTURE_TYPE_AUDIO &&
            android_audio_has_error(
                ((android_audio_platform_t *)capture->platform_ctx)->native)) {
            return SALTS_CAPTURE_STATE_ERROR;
        }
        if (capture->type == SALTS_CAPTURE_TYPE_VIDEO &&
            android_camera_has_error(
                ((android_video_platform_t *)capture->platform_ctx)->native)) {
            return SALTS_CAPTURE_STATE_ERROR;
        }
    }
    return state;
}

void capture_on_state(capture_t *capture, capture_state_cb cb) {
    if (!capture) return;
    android_capture_t *owner = (android_capture_t *)capture;
    pthread_mutex_lock(&owner->callback_mutex);
    capture->state_cb = cb;
    pthread_mutex_unlock(&owner->callback_mutex);
}
