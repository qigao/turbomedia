/**
 * Android extensions for TurboMedia Capture.
 *
 * MediaProjection permission and VirtualDisplay remain Java-owned. Salts owns
 * the AImageReader and exposes its producer Surface as a JNI local reference.
 */
#ifndef TURBOMEDIA_CAPTURE_ANDROID_H
#define TURBOMEDIA_CAPTURE_ANDROID_H

#ifndef __ANDROID__
#error "capture_android.h is available only when targeting Android"
#endif

#include <jni.h>
#include <stdint.h>

#include <turbomedia/capture.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Clockwise correction for an Android camera frame at the given display rotation. */
int android_video_capture_rotation(const capture_t *capture, int display_degrees);

typedef struct android_screen_capture_config_s {
  int width;
  int height;
  int framerate;
} android_screen_capture_config_t;

/**
 * Create an Android screen capture backed by AImageReader.
 *
 * @param config Explicit positive dimensions and frame rate.
 * @param out_capture Receives the owned capture on success and NULL on error.
 * @return SALTS_CAPTURE_OK, SALTS_CAPTURE_ERR_FORMAT for invalid arguments,
 *         SALTS_CAPTURE_ERR_NOMEM on allocation failure, or
 *         SALTS_CAPTURE_ERR_DEVICE when the Android backend cannot start.
 */
int android_screen_capture_create(
    const android_screen_capture_config_t *config,
    capture_t **out_capture);

/**
 * Create a Java Surface for MediaProjection VirtualDisplay attachment.
 *
 * @param env JNI environment for the calling Java thread.
 * @param capture Android screen capture returned by
 *        android_screen_capture_create().
 * @param out_surface Receives a JNI local reference on success and NULL on
 *        error. Java owns the returned reference after the native method
 *        returns; Salts continues to own the underlying AImageReader window.
 * @return SALTS_CAPTURE_OK, SALTS_CAPTURE_ERR_FORMAT for invalid arguments or
 *         capture type, or SALTS_CAPTURE_ERR_DEVICE on JNI conversion failure.
 */
int android_screen_capture_get_surface(
    JNIEnv *env, capture_t *capture, jobject *out_surface);

/**
 * Read the number of frames successfully converted to I420.
 *
 * @param capture Android screen capture returned by
 *        android_screen_capture_create().
 * @param out_frame_count Receives the current monotonic count on success and
 *        zero on error.
 * @return SALTS_CAPTURE_OK or SALTS_CAPTURE_ERR_FORMAT for invalid arguments
 *         or capture type.
 */
int android_screen_capture_get_frame_count(
    const capture_t *capture, uint64_t *out_frame_count);

#ifdef __cplusplus
}
#endif

#endif /* TURBOMEDIA_CAPTURE_ANDROID_H */
