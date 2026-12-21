/**
 * Linux Capture Dispatcher
 *
 * Centralizes capture start/stop/destroy for all types on Linux
 */
#include <turbomedia/capture.h>

#if defined(__linux__) && !defined(__ANDROID__)

#include <stdlib.h>

/* Internal hooks from specific implementations */
extern int linux_audio_start(capture_t *capture);
extern void linux_audio_stop(capture_t *capture);
extern void linux_audio_destroy(capture_t *capture);

extern int v4l2_video_start(capture_t *capture);
extern void v4l2_video_stop(capture_t *capture);
extern void v4l2_video_destroy(capture_t *capture);

extern int linux_screen_start(capture_t *capture);
extern void linux_screen_stop(capture_t *capture);
extern void linux_screen_destroy(capture_t *capture);

int capture_start(capture_t *capture) {
    if (!capture) return -1;
    if (capture->state == SALTS_CAPTURE_STATE_RUNNING) return 0;

    capture->state = SALTS_CAPTURE_STATE_STARTING;

    int res = -1;
    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            res = linux_audio_start(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            res = v4l2_video_start(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            res = linux_screen_start(capture);
            break;
        default:
            res = -1;
            break;
    }

    if (res == 0) {
        capture->state = SALTS_CAPTURE_STATE_RUNNING;
        if (capture->state_cb) {
            capture->state_cb(capture, capture->state, capture->user_data);
        }
    } else {
        capture->state = SALTS_CAPTURE_STATE_ERROR;
    }

    return res;
}

void capture_stop(capture_t *capture) {
    if (!capture || capture->state == SALTS_CAPTURE_STATE_STOPPED) return;

    capture->state = SALTS_CAPTURE_STATE_STOPPING;

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            linux_audio_stop(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            v4l2_video_stop(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            linux_screen_stop(capture);
            break;
        default:
            break;
    }

    capture->state = SALTS_CAPTURE_STATE_STOPPED;
    if (capture->state_cb) {
        capture->state_cb(capture, capture->state, capture->user_data);
    }
}

void capture_destroy(capture_t *capture) {
    if (!capture) return;

    switch (capture->type) {
        case SALTS_CAPTURE_TYPE_AUDIO:
            linux_audio_destroy(capture);
            break;
        case SALTS_CAPTURE_TYPE_VIDEO:
            v4l2_video_destroy(capture);
            break;
        case SALTS_CAPTURE_TYPE_SCREEN:
            linux_screen_destroy(capture);
            break;
        default:
            free(capture);
            break;
    }
}

capture_state_t capture_get_state(capture_t *capture) {
    return capture ? capture->state : SALTS_CAPTURE_STATE_STOPPED;
}

void capture_on_state(capture_t *capture, capture_state_cb cb) {
    if (capture) capture->state_cb = cb;
}

int capture_list_gpu_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;
    return 0;
}

#endif /* __linux__ && !__ANDROID__ */
