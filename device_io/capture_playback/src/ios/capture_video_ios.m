/**
 * iOS Video Capture Implementation
 *
 * Uses AVCaptureSession and emits contiguous NV12 frames through
 * video_capture_cb.
 */

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import "capture_ios_guard.h"
#import "../capture_apple_pixels.h"
#include <turbomedia/capture.h>
#include "capture_video_ios_backend.h"
#include <stdlib.h>

@interface SaltsVideoCaptureDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, copy) void (^frameCallback)(CVPixelBufferRef);
@end

@implementation SaltsVideoCaptureDelegate

- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;

    CVPixelBufferRef pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (pixelBuffer && self.frameCallback) {
        self.frameCallback(pixelBuffer);
    }
}

@end

typedef struct {
    capture_t base;
    AVCaptureSession *session;
    AVCaptureVideoDataOutput *output;
    SaltsVideoCaptureDelegate *delegate;
    dispatch_queue_t queue;
    capture_pixel_storage_t pixels;
    SaltsCaptureGuard *guard;
} ios_video_capture_t;

static uint64_t now_us(void) {
    return (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000000.0);
}

int ios_video_start(capture_t *capture) {
    ios_video_capture_t *cap = (ios_video_capture_t *)capture;

    @autoreleasepool {
        [cap->output setSampleBufferDelegate:cap->delegate queue:cap->queue];
        [cap->session startRunning];
        if (![cap->session isRunning]) {
            [cap->output setSampleBufferDelegate:nil queue:NULL];
            return -1;
        }
        [cap->guard resumeCallbacks];
        return 0;
    }
}

void ios_video_stop(capture_t *capture) {
    ios_video_capture_t *cap = (ios_video_capture_t *)capture;

    [cap->guard pauseCallbacks];
    [cap->output setSampleBufferDelegate:nil queue:NULL];
    if (cap->session.isRunning) [cap->session stopRunning];
    if (cap->queue) dispatch_sync(cap->queue, ^{});
}

void ios_video_destroy(capture_t *capture) {
    ios_video_capture_t *cap = (ios_video_capture_t *)capture;

    @autoreleasepool {
        ios_video_stop(capture);
        cap->session = nil;
        cap->output = nil;
        cap->delegate = nil;
        cap->queue = NULL;
        cap->guard = nil;
        free(cap->pixels.data);
        free(cap);
    }
}

void ios_video_set_callback(capture_t *capture, video_capture_cb callback,
                            void *context) {
    ios_video_capture_t *cap = (ios_video_capture_t *)capture;
    [cap->guard setVideoCallback:callback context:context];
}

static void ios_video_deliver(ios_video_capture_t *cap, CVPixelBufferRef pixel) {
    void *context;
    video_capture_cb callback = [cap->guard videoCallbackWithContext:&context];
    if (!callback ||
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) !=
            kCVReturnSuccess) {
        return;
    }

    size_t length;
    const uint8_t *frame = capture_pixel_nv12(pixel, &cap->pixels, &length);
    if (frame) {
        callback(&cap->base, frame, length, (int)CVPixelBufferGetWidth(pixel),
                 (int)CVPixelBufferGetHeight(pixel), now_us(), context);
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}

static int ios_video_create_fail(ios_video_capture_t *cap) {
    ios_video_destroy((capture_t *)cap);
    return SALTS_CAPTURE_ERR_DEVICE;
}

int ios_video_device_create_capture(
    void *backend_ctx,
    const video_native_mode_t *mode,
    capture_t **out_capture) {
    ios_video_device_ctx_t *device_ctx =
        (ios_video_device_ctx_t *)backend_ctx;
    if (!device_ctx || !mode || !out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;

    uint32_t format_index = (uint32_t)(mode->mode_id >> 32);
    uint32_t range_index =
        (uint32_t)(mode->mode_id & UINT32_MAX) >> 1;
    uint32_t endpoint = (uint32_t)(mode->mode_id & 1u);

    @autoreleasepool {
        AVCaptureDevice *device = ios_video_find_device(device_ctx->device_id);
        video_native_mode_t actual_mode;
        AVCaptureDeviceFormat *selected_format = nil;
        CMTime duration = kCMTimeInvalid;
        NSError *error = nil;
        ios_video_capture_t *cap;

        if (!device ||
            ios_video_make_mode(device, format_index, range_index, endpoint,
                                &actual_mode, &selected_format, &duration) !=
                SALTS_CAPTURE_OK ||
            !ios_video_modes_equal(&actual_mode, mode)) {
            return SALTS_CAPTURE_ERR_FORMAT;
        }

        cap = (ios_video_capture_t *)calloc(1, sizeof(*cap));
        if (!cap) return SALTS_CAPTURE_ERR_NOMEM;
        cap->guard = [[SaltsCaptureGuard alloc] initWithCapture:&cap->base];
        if (!cap->guard) {
            free(cap);
            return SALTS_CAPTURE_ERR_NOMEM;
        }
        cap->base.type = SALTS_CAPTURE_TYPE_VIDEO;
        cap->base.state = SALTS_CAPTURE_STATE_STOPPED;
        cap->base.platform_ctx = cap;
        if (![device lockForConfiguration:&error])
            return ios_video_create_fail(cap);
        device.activeFormat = selected_format;
        device.activeVideoMinFrameDuration = duration;
        device.activeVideoMaxFrameDuration = duration;
        [device unlockForConfiguration];

        cap->session = [[AVCaptureSession alloc] init];
        if (!cap->session) return ios_video_create_fail(cap);
        AVCaptureDeviceInput *input =
            [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
        if (!input || ![cap->session canAddInput:input]) {
            return ios_video_create_fail(cap);
        }
        [cap->session addInput:input];

        cap->output = [[AVCaptureVideoDataOutput alloc] init];
        cap->output.videoSettings = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey :
                @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        };
        cap->output.alwaysDiscardsLateVideoFrames = YES;
        cap->delegate = [[SaltsVideoCaptureDelegate alloc] init];
        cap->queue = dispatch_queue_create(
            "com.turbomedia.video.capture", DISPATCH_QUEUE_SERIAL);
        if (!cap->output || !cap->delegate || !cap->queue ||
            ![cap->session canAddOutput:cap->output]) {
            return ios_video_create_fail(cap);
        }
        [cap->session addOutput:cap->output];

        SaltsCaptureGuard *guard = cap->guard;
        cap->delegate.frameCallback = ^(CVPixelBufferRef pixel) {
            ios_video_capture_t *owner = (ios_video_capture_t *)[guard acquireCapture];
            if (!owner) return;
            ios_video_deliver(owner, pixel);
            [guard releaseCapture];
        };

        *out_capture = (capture_t *)cap;
        return SALTS_CAPTURE_OK;

    }
}
