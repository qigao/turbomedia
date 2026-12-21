/**
 * macOS Capture Dispatcher
 *
 * Centralizes capture start/stop/destroy for all types on macOS
 */
#include <turbomedia/capture.h>

#if defined(__APPLE__) && defined(__MACH__)

#include <stdlib.h>

/* Internal hooks from specific implementations */
extern int coreaudio_start(capture_t *capture);
extern void coreaudio_stop(capture_t *capture);
extern void coreaudio_destroy(capture_t *capture);

extern int avfoundation_video_start(capture_t *capture);
extern void avfoundation_video_stop(capture_t *capture);
extern void avfoundation_video_destroy(capture_t *capture);

extern int macos_screen_start(capture_t *capture);
extern void macos_screen_stop(capture_t *capture);
extern void macos_screen_destroy(capture_t *capture);

int capture_start(capture_t *capture) {
    if (!capture) return -1;
    if (capture_get_state(capture) == SALTS_CAPTURE_STATE_RUNNING) return 0;

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STARTING, __ATOMIC_RELEASE);

    int res = -1;
    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            res = coreaudio_start(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            res = avfoundation_video_start(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            res = macos_screen_start(capture);
            break;
        default:
            return -1;
    }

    if (res == 0) {
        __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_RUNNING, __ATOMIC_RELEASE);
        if (capture->state_cb) {
            capture->state_cb(capture, SALTS_CAPTURE_STATE_RUNNING, capture->user_data);
        }
    } else {
        __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_ERROR, __ATOMIC_RELEASE);
    }

    return res;
}

void capture_stop(capture_t *capture) {
    if (!capture || capture_get_state(capture) == SALTS_CAPTURE_STATE_STOPPED) return;

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STOPPING, __ATOMIC_RELEASE);

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            coreaudio_stop(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            avfoundation_video_stop(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            macos_screen_stop(capture);
            break;
    }

    __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STOPPED, __ATOMIC_RELEASE);
    if (capture->state_cb) {
        capture->state_cb(capture, SALTS_CAPTURE_STATE_STOPPED, capture->user_data);
    }
}

void capture_destroy(capture_t *capture) {
    if (!capture) return;

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            coreaudio_destroy(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            avfoundation_video_destroy(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            macos_screen_destroy(capture);
            break;
    }
}

capture_state_t capture_get_state(capture_t *capture) {
    return capture ? __atomic_load_n(&capture->state, __ATOMIC_ACQUIRE)
                   : SALTS_CAPTURE_STATE_STOPPED;
}

void capture_on_state(capture_t *capture, capture_state_cb cb) {
    if (capture) capture->state_cb = cb;
}

int capture_list_gpu_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;
    return 0;
}

#endif /* __APPLE__ && __MACH__ */
