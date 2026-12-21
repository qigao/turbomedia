/**
 * iOS screen capture delivers packed NV12 frames from ReplayKit.
 */
#import <ReplayKit/ReplayKit.h>
#import <dispatch/dispatch.h>
#import "../capture_apple_pixels.h"
#include <turbomedia/capture.h>

static char screen_queue_key;

@interface SaltsReplayCapture : NSObject {
@public
    dispatch_queue_t queue;
    capture_t *capture;
    RPScreenRecorder *recorder;
    NSObject *run;
    BOOL starting;
    BOOL stopping;
    BOOL ownsRecording;
    capture_pixel_storage_t pixels;
}
- (void)requestStop;
@end

static void ios_screen_on_queue(SaltsReplayCapture *owner, dispatch_block_t block) {
    if (dispatch_get_specific(&screen_queue_key) == (__bridge void *)owner) {
        block();
    } else {
        dispatch_sync(owner->queue, block);
    }
}

static void ios_screen_notify(capture_t *capture, capture_state_t state) {
    __atomic_store_n(&capture->state, state, __ATOMIC_RELEASE);
    capture_state_cb callback = capture->state_cb;
    if (callback) callback(capture, state, capture->user_data);
}

@implementation SaltsReplayCapture

- (void)dealloc {
    free(pixels.data);
}

- (void)requestStop {
    if (starting || stopping || !ownsRecording) return;
    stopping = YES;
    run = nil;
    [recorder stopCaptureWithHandler:^(NSError *error) {
        dispatch_async(self->queue, ^{
            self->stopping = NO;
            self->ownsRecording = error && self->recorder.isRecording;
            if (self->capture) {
                ios_screen_notify(self->capture, error ? SALTS_CAPTURE_STATE_ERROR
                                                       : SALTS_CAPTURE_STATE_STOPPED);
            }
        });
    }];
}

@end

static void ios_screen_deliver(SaltsReplayCapture *owner, NSObject *run,
                               CMSampleBufferRef sample) {
    capture_t *capture = owner->capture;
    if (!capture || owner->run != run || !capture->video_cb ||
        __atomic_load_n(&capture->state, __ATOMIC_ACQUIRE) !=
            SALTS_CAPTURE_STATE_RUNNING) {
        return;
    }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!CMTIME_IS_NUMERIC(pts) || pts.value < 0) return;
    CMTime timestamp = CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_RoundTowardZero);
    if (!CMTIME_IS_NUMERIC(timestamp) || timestamp.value < 0) return;

    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample);
    if (!pixel ||
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) !=
            kCVReturnSuccess) {
        return;
    }

    size_t length;
    const uint8_t *frame = capture_pixel_nv12(pixel, &owner->pixels, &length);
    if (frame) {
        capture->video_cb(capture, frame, length, (int)CVPixelBufferGetWidth(pixel),
                          (int)CVPixelBufferGetHeight(pixel), (uint64_t)timestamp.value,
                          capture->user_data);
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}

int ios_screen_start(capture_t *capture) {
    SaltsReplayCapture *owner = (__bridge SaltsReplayCapture *)capture->platform_ctx;
    __block int result = 0;
    ios_screen_on_queue(owner, ^{
        capture_state_t state = capture_get_state(capture);
        if (state == SALTS_CAPTURE_STATE_STARTING ||
            state == SALTS_CAPTURE_STATE_RUNNING) {
            return;
        }
        if (owner->starting || owner->stopping || owner->ownsRecording) {
            result = SALTS_CAPTURE_ERR_DEVICE;
            return;
        }
        if (!owner->recorder.isAvailable) {
            result = SALTS_CAPTURE_ERR_DEVICE;
            ios_screen_notify(capture, SALTS_CAPTURE_STATE_ERROR);
            return;
        }

        /* The token tags all sample blocks from this start. The recorder
         * may retain an earlier handler past stop completion. */
        NSObject *run = [[NSObject alloc] init];
        owner->run = run;
        owner->starting = YES;
        __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STARTING, __ATOMIC_RELEASE);
        __weak SaltsReplayCapture *weakOwner = owner;
        [owner->recorder
            startCaptureWithHandler:^(CMSampleBufferRef sample,
                                      RPSampleBufferType type, NSError *error) {
                if (error || type != RPSampleBufferTypeVideo || !sample) return;
                SaltsReplayCapture *strongOwner = weakOwner;
                if (!strongOwner) return;
                ios_screen_on_queue(strongOwner, ^{
                    ios_screen_deliver(strongOwner, run, sample);
                });
            }
            completionHandler:^(NSError *error) {
                dispatch_async(owner->queue, ^{
                    owner->starting = NO;
                    owner->ownsRecording = !error;
                    if (error) owner->run = nil;
                    capture_t *current = owner->capture;
                    if (!current || capture_get_state(current) == SALTS_CAPTURE_STATE_STOPPING) {
                        if (!error) {
                            [owner requestStop];
                        } else if (current) {
                            ios_screen_notify(current, SALTS_CAPTURE_STATE_STOPPED);
                        }
                    } else {
                        ios_screen_notify(current, error ? SALTS_CAPTURE_STATE_ERROR
                                                         : SALTS_CAPTURE_STATE_RUNNING);
                    }
                });
            }];
    });
    return result;
}

void ios_screen_stop(capture_t *capture) {
    SaltsReplayCapture *owner = (__bridge SaltsReplayCapture *)capture->platform_ctx;
    ios_screen_on_queue(owner, ^{
        if (capture_get_state(capture) == SALTS_CAPTURE_STATE_STOPPED || owner->stopping) return;

        owner->run = nil;
        if (owner->starting || owner->ownsRecording) {
            __atomic_store_n(&capture->state, SALTS_CAPTURE_STATE_STOPPING, __ATOMIC_RELEASE);
            [owner requestStop];
        } else {
            ios_screen_notify(capture, SALTS_CAPTURE_STATE_STOPPED);
        }
    });
}

void ios_screen_destroy(capture_t *capture) {
    SaltsReplayCapture *owner = (__bridge_transfer SaltsReplayCapture *)capture->platform_ctx;
    ios_screen_on_queue(owner, ^{
        owner->capture = NULL;
        owner->run = nil;
        [owner requestStop];
    });
    free(capture);
}

void ios_screen_set_callback(capture_t *capture, video_capture_cb callback,
                             void *context) {
    SaltsReplayCapture *owner = (__bridge SaltsReplayCapture *)capture->platform_ctx;
    ios_screen_on_queue(owner, ^{
        capture->video_cb = callback;
        capture->user_data = context;
    });
}

void ios_screen_on_state(capture_t *capture, capture_state_cb callback) {
    SaltsReplayCapture *owner = (__bridge SaltsReplayCapture *)capture->platform_ctx;
    ios_screen_on_queue(owner, ^{
        capture->state_cb = callback;
    });
}

capture_t *screen_capture_create(const screen_capture_config_t *config) {
    (void)config;
    @autoreleasepool {
        RPScreenRecorder *recorder = [RPScreenRecorder sharedRecorder];
        if (!recorder.isAvailable) return NULL;
        SaltsReplayCapture *owner = [[SaltsReplayCapture alloc] init];
        if (!owner) return NULL;
        owner->recorder = recorder;
        owner->queue = dispatch_queue_create("salts.replaykit.capture", DISPATCH_QUEUE_SERIAL);
        if (!owner->queue) return NULL;
        dispatch_queue_set_specific(owner->queue, &screen_queue_key,
                                    (__bridge void *)owner, NULL);

        capture_t *capture = calloc(1, sizeof(*capture));
        if (!capture) return NULL;
        capture->type = SALTS_CAPTURE_TYPE_SCREEN;
        capture->state = SALTS_CAPTURE_STATE_STOPPED;
        capture->platform_ctx = (__bridge_retained void *)owner;
        owner->capture = capture;
        return capture;
    }
}
