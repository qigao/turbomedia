/**
 * Android Video Capture (Camera)
 *
 * Uses Android NDK Camera2 API for native camera access
 */
#include <android/native_window.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <libyuv/convert.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <core/tlog.h>

/* =============================================================================
 * Camera Context
 * ============================================================================= */

typedef struct android_camera_session_state_t {
    pthread_mutex_t mutex;
    pthread_cond_t closed_cond;
    int closed;
    int refcount;
} android_camera_session_state_t;

typedef struct android_camera_ctx_t {
    ACameraManager *camera_manager;
    ACameraDevice *camera_device;
    ACameraCaptureSession *capture_session;
    ACameraCaptureSession_stateCallbacks session_callbacks;
    android_camera_session_state_t *session_state;
    AImageReader *image_reader;
    ANativeWindow *image_reader_window;
    ACameraOutputTarget *output_target;
    ACameraDevice_stateCallbacks device_callbacks;
    AImageReader_ImageListener image_listener;

    /* Configuration */
    int width;
    int height;
    int min_framerate;
    int max_framerate;
    char camera_id[128];

    /* State */
    pthread_mutex_t state_mutex;
    pthread_cond_t callback_idle;
    int capturing;
    int callback_active;
    int device_failed;

    /* Callback */
    void (*on_frame)(void *user_data, const uint8_t *data, size_t len,
                     int width, int height, int64_t timestamp_us);
    void *user_data;
} android_camera_ctx_t;

int android_camera_stop(android_camera_ctx_t *ctx);
void android_camera_destroy(android_camera_ctx_t *ctx);

/* =============================================================================
 * Camera Callbacks
 * ============================================================================= */

static void camera_device_on_disconnected(void *context, ACameraDevice *device) {
    (void)device;
    android_camera_ctx_t *ctx = (android_camera_ctx_t *)context;
    pthread_mutex_lock(&ctx->state_mutex);
    ctx->device_failed = 1;
    ctx->capturing = 0;
    pthread_mutex_unlock(&ctx->state_mutex);
}

static void camera_device_on_error(void *context, ACameraDevice *device, int error) {
    (void)device;
    SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Camera error: {}", error);
    android_camera_ctx_t *ctx = (android_camera_ctx_t *)context;
    pthread_mutex_lock(&ctx->state_mutex);
    ctx->device_failed = 1;
    ctx->capturing = 0;
    pthread_mutex_unlock(&ctx->state_mutex);
}

static android_camera_session_state_t *android_camera_session_state_create(void) {
    android_camera_session_state_t *state =
        (android_camera_session_state_t *)calloc(1, sizeof(*state));
    if (!state) return NULL;
    if (pthread_mutex_init(&state->mutex, NULL) != 0) {
        free(state);
        return NULL;
    }
    if (pthread_cond_init(&state->closed_cond, NULL) != 0) {
        pthread_mutex_destroy(&state->mutex);
        free(state);
        return NULL;
    }
    /* One reference for android_camera_ctx_t, one for onClosed callback. */
    state->refcount = 2;
    return state;
}

static void android_camera_session_state_release(android_camera_session_state_t *state) {
    if (!state) return;
    pthread_mutex_lock(&state->mutex);
    int remaining = --state->refcount;
    pthread_mutex_unlock(&state->mutex);
    if (remaining == 0) {
        pthread_cond_destroy(&state->closed_cond);
        pthread_mutex_destroy(&state->mutex);
        free(state);
    }
}

static void camera_session_on_closed(void *context, ACameraCaptureSession *session) {
    (void)session;
    android_camera_session_state_t *state = (android_camera_session_state_t *)context;
    if (!state) return;
    pthread_mutex_lock(&state->mutex);
    state->closed = 1;
    pthread_cond_broadcast(&state->closed_cond);
    int remaining = --state->refcount;
    pthread_mutex_unlock(&state->mutex);
    if (remaining == 0) {
        pthread_cond_destroy(&state->closed_cond);
        pthread_mutex_destroy(&state->mutex);
        free(state);
    }
}

static void camera_session_on_ready(void *context, ACameraCaptureSession *session) {
    (void)context;
    (void)session;
}

static void camera_session_on_active(void *context, ACameraCaptureSession *session) {
    (void)context;
    (void)session;
}

static pthread_once_t camera_binder_once = PTHREAD_ONCE_INIT;
static void *camera_binder_handle;

static void camera_start_binder_thread_pool(void) {
    typedef void (*binder_start_thread_pool_fn)(void);

    camera_binder_handle = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_LOCAL);
    if (!camera_binder_handle) {
        return;
    }

    binder_start_thread_pool_fn start_thread_pool =
        (binder_start_thread_pool_fn)dlsym(camera_binder_handle,
                                           "ABinderProcess_startThreadPool");
    if (!start_thread_pool) {
        dlclose(camera_binder_handle);
        camera_binder_handle = NULL;
        return;
    }

    start_thread_pool();
}

static int image_plane_covers(int length,
                              int row_stride,
                              int pixel_stride,
                              size_t width,
                              size_t height) {
    if (length < 0 || row_stride <= 0 || pixel_stride <= 0 ||
        width == 0u || height == 0u) {
        return 0;
    }

    if (width - 1u > (SIZE_MAX - 1u) / (size_t)pixel_stride) return 0;
    size_t last_row_bytes = (width - 1u) * (size_t)pixel_stride + 1u;
    if (height - 1u > (SIZE_MAX - last_row_bytes) / (size_t)row_stride) return 0;
    if ((size_t)row_stride < last_row_bytes) return 0;
    size_t required = (height - 1u) * (size_t)row_stride + last_row_bytes;
    return (size_t)length >= required;
}

/* Image reader callback */
static void on_image_available(void *context, AImageReader *reader) {
    android_camera_ctx_t *ctx = (android_camera_ctx_t *)context;

    pthread_mutex_lock(&ctx->state_mutex);
    if (!ctx->capturing || !ctx->on_frame) {
        pthread_mutex_unlock(&ctx->state_mutex);
        return;
    }
    ctx->callback_active = 1;
    void (*on_frame)(void *, const uint8_t *, size_t, int, int, int64_t) =
        ctx->on_frame;
    void *user_data = ctx->user_data;
    pthread_mutex_unlock(&ctx->state_mutex);

    AImage *image = NULL;
    media_status_t status = AImageReader_acquireLatestImage(reader, &image);

    if (status != AMEDIA_OK || !image) goto callback_complete;

    int32_t format = 0;
    int32_t width = 0;
    int32_t height = 0;
    int64_t timestamp = 0;
    if (AImage_getFormat(image, &format) != AMEDIA_OK ||
        AImage_getWidth(image, &width) != AMEDIA_OK ||
        AImage_getHeight(image, &height) != AMEDIA_OK ||
        AImage_getTimestamp(image, &timestamp) != AMEDIA_OK ||
        format != AIMAGE_FORMAT_YUV_420_888 || width <= 0 || height <= 0) {
        goto image_complete;
    }

    uint8_t *y_data = NULL;
    int y_len = 0;
    uint8_t *u_data = NULL;
    int u_len = 0;
    uint8_t *v_data = NULL;
    int v_len = 0;
    int32_t y_stride = 0;
    int32_t u_stride = 0;
    int32_t v_stride = 0;
    int32_t y_pixel_stride = 0;
    int32_t u_pixel_stride = 0;
    int32_t v_pixel_stride = 0;
    if (AImage_getPlaneData(image, 0, &y_data, &y_len) != AMEDIA_OK ||
        AImage_getPlaneData(image, 1, &u_data, &u_len) != AMEDIA_OK ||
        AImage_getPlaneData(image, 2, &v_data, &v_len) != AMEDIA_OK ||
        AImage_getPlaneRowStride(image, 0, &y_stride) != AMEDIA_OK ||
        AImage_getPlaneRowStride(image, 1, &u_stride) != AMEDIA_OK ||
        AImage_getPlaneRowStride(image, 2, &v_stride) != AMEDIA_OK ||
        AImage_getPlanePixelStride(image, 0, &y_pixel_stride) != AMEDIA_OK ||
        AImage_getPlanePixelStride(image, 1, &u_pixel_stride) != AMEDIA_OK ||
        AImage_getPlanePixelStride(image, 2, &v_pixel_stride) != AMEDIA_OK ||
        !y_data || !u_data || !v_data || y_len < 0 || u_len < 0 || v_len < 0 ||
        y_pixel_stride != 1 || u_pixel_stride <= 0 ||
        u_pixel_stride != v_pixel_stride) {
        goto image_complete;
    }

    size_t uv_width = ((size_t)width + 1u) / 2u;
    size_t uv_height = ((size_t)height + 1u) / 2u;
    if (!image_plane_covers(y_len, y_stride, y_pixel_stride,
                            (size_t)width, (size_t)height) ||
        !image_plane_covers(u_len, u_stride, u_pixel_stride, uv_width, uv_height) ||
        !image_plane_covers(v_len, v_stride, v_pixel_stride, uv_width, uv_height) ||
        (size_t)width > SIZE_MAX / (size_t)height ||
        uv_width > SIZE_MAX / uv_height) {
        goto image_complete;
    }

    size_t y_size = (size_t)width * (size_t)height;
    size_t uv_size = uv_width * uv_height;
    if (uv_size > (SIZE_MAX - y_size) / 2u) {
        goto image_complete;
    }

    size_t i420_size = y_size + 2u * uv_size;
    uint8_t *i420_data = (uint8_t *)malloc(i420_size);
    if (i420_data) {
        uint8_t *u_dst = i420_data + y_size;
        uint8_t *v_dst = u_dst + uv_size;
        int convert_result = Android420ToI420(y_data, y_stride,
                                              u_data, u_stride,
                                              v_data, v_stride,
                                              u_pixel_stride,
                                              i420_data, width,
                                              u_dst, (int)uv_width,
                                              v_dst, (int)uv_width,
                                              width, height);
        if (convert_result == 0) {
            on_frame(user_data, i420_data, i420_size, width, height,
                     timestamp / 1000);  /* ns to us */
        }

        free(i420_data);
    }

image_complete:
    AImage_delete(image);
callback_complete:
    pthread_mutex_lock(&ctx->state_mutex);
    ctx->callback_active = 0;
    pthread_cond_signal(&ctx->callback_idle);
    pthread_mutex_unlock(&ctx->state_mutex);
}

/* =============================================================================
 * Camera Management
 * ============================================================================= */

android_camera_ctx_t *android_camera_create(int width,
                                            int height,
                                            int min_framerate,
                                            int max_framerate,
                                            const char *camera_id) {
    if (!camera_id || !camera_id[0] ||
        strlen(camera_id) >= sizeof(((android_camera_ctx_t *)0)->camera_id)) {
        return NULL;
    }
    android_camera_ctx_t *ctx = (android_camera_ctx_t *)calloc(1, sizeof(android_camera_ctx_t));
    if (!ctx) return NULL;

    ctx->width = width;
    ctx->height = height;
    ctx->min_framerate = min_framerate;
    ctx->max_framerate = max_framerate;
    memcpy(ctx->camera_id, camera_id, strlen(camera_id) + 1);
    if (pthread_mutex_init(&ctx->state_mutex, NULL) != 0) {
        free(ctx);
        return NULL;
    }
    if (pthread_cond_init(&ctx->callback_idle, NULL) != 0) {
        pthread_mutex_destroy(&ctx->state_mutex);
        free(ctx);
        return NULL;
    }
    ctx->device_callbacks.context = ctx;
    ctx->device_callbacks.onDisconnected = camera_device_on_disconnected;
    ctx->device_callbacks.onError = camera_device_on_error;
    ctx->image_listener.context = ctx;
    ctx->image_listener.onImageAvailable = on_image_available;

    pthread_once(&camera_binder_once, camera_start_binder_thread_pool);

    ctx->camera_manager = ACameraManager_create();
    if (!ctx->camera_manager) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to create camera manager");
        goto fail;
    }

    media_status_t status = AImageReader_new(
        width, height, AIMAGE_FORMAT_YUV_420_888, 2, &ctx->image_reader);
    if (status != AMEDIA_OK) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to create image reader");
        goto fail;
    }

    status = AImageReader_getWindow(ctx->image_reader, &ctx->image_reader_window);
    if (status != AMEDIA_OK ||
        ACameraOutputTarget_create(ctx->image_reader_window, &ctx->output_target) != ACAMERA_OK) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to create camera output target");
        goto fail;
    }

    status = AImageReader_setImageListener(ctx->image_reader, &ctx->image_listener);
    if (status != AMEDIA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to set image reader listener: {}", status);
        goto fail;
    }
    return ctx;

fail:
    android_camera_destroy(ctx);
    return NULL;
}

void android_camera_destroy(android_camera_ctx_t *ctx) {
    if (!ctx) return;

    android_camera_stop(ctx);
    if (ctx->output_target) ACameraOutputTarget_free(ctx->output_target);
    if (ctx->image_reader) AImageReader_delete(ctx->image_reader);
    if (ctx->camera_manager) ACameraManager_delete(ctx->camera_manager);

    pthread_cond_destroy(&ctx->callback_idle);
    pthread_mutex_destroy(&ctx->state_mutex);
    free(ctx);
}

int android_camera_start(android_camera_ctx_t *ctx) {
    if (!ctx || ctx->camera_device) return -1;

    pthread_mutex_lock(&ctx->state_mutex);
    ctx->device_failed = 0;
    pthread_mutex_unlock(&ctx->state_mutex);

    /* The previous session is closed and the callback gate is shut. */
    AImage *stale_image = NULL;
    media_status_t image_status =
        AImageReader_acquireLatestImage(ctx->image_reader, &stale_image);
    if (image_status == AMEDIA_OK) {
        AImage_delete(stale_image);
    } else if (image_status != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
        return -1;
    }

    camera_status_t status;
    ACaptureRequest *capture_request = NULL;
    ACaptureSessionOutputContainer *output_container = NULL;
    ACaptureSessionOutput *session_output = NULL;

    /* Open camera */
    status = ACameraManager_openCamera(
        ctx->camera_manager,
        ctx->camera_id,
        &ctx->device_callbacks,
        &ctx->camera_device
    );

    if (status != ACAMERA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to open camera: {}", status);
        return -1;
    }

    /* Create capture request */
    status = ACameraDevice_createCaptureRequest(
        ctx->camera_device,
        TEMPLATE_PREVIEW,
        &capture_request
    );
    if (status != ACAMERA_OK || !capture_request) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to create capture request: {}", status);
        goto fail;
    }

    /* Add target window */
    status = ACaptureRequest_addTarget(capture_request, ctx->output_target);
    if (status != ACAMERA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to add camera output target: {}", status);
        goto fail;
    }

    /* Set FPS range */
    int32_t fps_range[2] = {ctx->min_framerate, ctx->max_framerate};
    status = ACaptureRequest_setEntry_i32(
        capture_request,
        ACAMERA_CONTROL_AE_TARGET_FPS_RANGE,
        2,
        fps_range
    );
    if (status != ACAMERA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to set camera FPS range: {}", status);
        goto fail;
    }

    /* Create capture session */
    status = ACaptureSessionOutputContainer_create(&output_container);
    if (status != ACAMERA_OK || !output_container) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to create camera output container: {}", status);
        goto fail;
    }

    status = ACaptureSessionOutput_create(ctx->image_reader_window, &session_output);
    if (status != ACAMERA_OK || !session_output) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to create camera session output: {}", status);
        goto fail;
    }

    status = ACaptureSessionOutputContainer_add(output_container, session_output);
    if (status != ACAMERA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to add camera session output: {}", status);
        goto fail;
    }

    android_camera_session_state_t *session_state =
        android_camera_session_state_create();
    if (!session_state) {
        SALTS_LOG_ERROR(tlog_get_default(), "capture", "Failed to allocate camera session state");
        goto fail;
    }
    ctx->session_callbacks.context = session_state;
    ctx->session_callbacks.onClosed = camera_session_on_closed;
    ctx->session_callbacks.onReady = camera_session_on_ready;
    ctx->session_callbacks.onActive = camera_session_on_active;

    status = ACameraDevice_createCaptureSession(
        ctx->camera_device,
        output_container,
        &ctx->session_callbacks,
        &ctx->capture_session
    );
    if (status != ACAMERA_OK || !ctx->capture_session) {
        /* No session was created, so onClosed will never run. */
        android_camera_session_state_release(session_state);
        android_camera_session_state_release(session_state);
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to create camera capture session: {}", status);
        goto fail;
    }
    ctx->session_state = session_state;

    /* Start repeating request */
    status = ACameraCaptureSession_setRepeatingRequest(
        ctx->capture_session,
        NULL,  /* Capture callbacks */
        1,
        &capture_request,
        NULL   /* Sequence ID */
    );
    if (status != ACAMERA_OK) {
        SALTS_LOG_ERRORF(tlog_get_default(), "capture", "Failed to start camera repeating request: {}", status);
        goto fail;
    }

    pthread_mutex_lock(&ctx->state_mutex);
    int device_failed = ctx->device_failed;
    ctx->capturing = !device_failed;
    pthread_mutex_unlock(&ctx->state_mutex);
    if (device_failed) goto fail;

    ACaptureRequest_free(capture_request);
    ACaptureSessionOutput_free(session_output);
    ACaptureSessionOutputContainer_free(output_container);

    return 0;

fail:
    android_camera_stop(ctx);
    if (session_output) {
        ACaptureSessionOutput_free(session_output);
    }
    if (output_container) {
        ACaptureSessionOutputContainer_free(output_container);
    }
    if (capture_request) {
        ACaptureRequest_free(capture_request);
    }
    return -1;
}

int android_camera_stop(android_camera_ctx_t *ctx) {
    if (!ctx) return -1;

    pthread_mutex_lock(&ctx->state_mutex);
    ctx->capturing = 0;
    while (ctx->callback_active) {
        pthread_cond_wait(&ctx->callback_idle, &ctx->state_mutex);
    }
    pthread_mutex_unlock(&ctx->state_mutex);

    /* Disconnect/error also closes the delivery gate, but the owner still
     * has to close every session and device it opened. Abort in-flight requests
     * and wait briefly for onClosed before closing ACameraDevice so the session
     * completes teardown cleanly without triggering device-closed warnings. */
    if (ctx->capture_session) {
        ACameraCaptureSession_stopRepeating(ctx->capture_session);
        ACameraCaptureSession_abortCaptures(ctx->capture_session);
        ACameraCaptureSession_close(ctx->capture_session);
        ctx->capture_session = NULL;
    }

    if (ctx->session_state) {
        android_camera_session_state_t *session_state = ctx->session_state;
        ctx->session_state = NULL;
        struct timespec deadline;
        if (clock_gettime(CLOCK_REALTIME, &deadline) == 0) {
            deadline.tv_nsec += 500000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec += 1;
                deadline.tv_nsec -= 1000000000L;
            }
            pthread_mutex_lock(&session_state->mutex);
            while (!session_state->closed) {
                if (pthread_cond_timedwait(&session_state->closed_cond,
                                           &session_state->mutex,
                                           &deadline) != 0) {
                    break;
                }
            }
            pthread_mutex_unlock(&session_state->mutex);
        }
        android_camera_session_state_release(session_state);
    }

    /* Close camera */
    if (ctx->camera_device) {
        ACameraDevice_close(ctx->camera_device);
        ctx->camera_device = NULL;
    }

    return 0;
}

int android_camera_has_error(android_camera_ctx_t *ctx) {
    pthread_mutex_lock(&ctx->state_mutex);
    int device_failed = ctx->device_failed;
    pthread_mutex_unlock(&ctx->state_mutex);
    return device_failed;
}

void android_camera_set_callback(android_camera_ctx_t *ctx,
                                 void (*callback)(void *user_data,
                                                 const uint8_t *data, size_t len,
                                                 int width, int height,
                                                 int64_t timestamp_us),
                                 void *user_data) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->state_mutex);
    ctx->on_frame = callback;
    ctx->user_data = user_data;
    pthread_mutex_unlock(&ctx->state_mutex);
}
