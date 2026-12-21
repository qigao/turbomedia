/**
 * macOS Video Capture Implementation
 *
 * Uses AVFoundation for camera capture
 */
#import <turbomedia/capture.h>
#import "capture_video_backend.h"
#import "capture_apple_pixels.h"

#if defined(__APPLE__) && defined(__MACH__)

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <dispatch/dispatch.h>
#import <time.h>
#import <stdlib.h>
#import <string.h>

/* =============================================================================
 * Helper
 * ============================================================================= */

static char video_queue_key;

/* =============================================================================
 * Capture Delegate
 * ============================================================================= */

@interface SaltsVideoCaptureDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
    capture_pixel_storage_t pixels;
}
@property (nonatomic, assign) capture_t *capture;
@end

@implementation SaltsVideoCaptureDelegate

- (void)captureOutput:(AVCaptureOutput *)output
        didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
        fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;

    capture_t *capture = self.capture;
    if (!capture || !capture->video_cb) return;

    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pixel ||
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) !=
            kCVReturnSuccess) {
        return;
    }

    size_t size;
    const uint8_t *frame = capture_pixel_bgra(pixel, &pixels, &size);
    if (frame) {
        capture->video_cb(capture, frame, size,
                          (int)CVPixelBufferGetWidth(pixel),
                          (int)CVPixelBufferGetHeight(pixel),
                          clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000,
                          capture->user_data);
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}

- (void)dealloc {
    free(pixels.data);
    [super dealloc];
}

@end

/* =============================================================================
 * Context Structure
 * ============================================================================= */

typedef struct {
    AVCaptureSession *session;
    AVCaptureVideoDataOutput *output;
    SaltsVideoCaptureDelegate *delegate;
    dispatch_queue_t captureQueue;
} avf_video_ctx_t;

typedef struct {
    char device_id[128];
} avf_video_device_ctx_t;

void avfoundation_video_destroy(capture_t *capture);

static AVCaptureDevice *avf_find_video_device(const char *device_id) {
    if (device_id && device_id[0]) {
        NSString *uniqueID = [NSString stringWithUTF8String:device_id];
        return uniqueID ? [AVCaptureDevice deviceWithUniqueID:uniqueID] : nil;
    }
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
}

static uint64_t avf_mode_id(uint32_t format_index,
                            uint32_t range_index,
                            uint32_t endpoint) {
    return ((uint64_t)format_index << 32) |
           ((uint64_t)range_index << 1) |
           endpoint;
}

static int avf_make_mode(AVCaptureDevice *device,
                         uint32_t format_index,
                         uint32_t range_index,
                         uint32_t endpoint,
                         video_native_mode_t *mode,
                         AVCaptureDeviceFormat **out_format,
                         CMTime *out_duration) {
    if (!device || !mode || endpoint > 1 ||
        format_index >= (uint32_t)device.formats.count) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    AVCaptureDeviceFormat *format = device.formats[format_index];
    NSArray<AVFrameRateRange *> *ranges = format.videoSupportedFrameRateRanges;
    if (range_index >= (uint32_t)ranges.count) return SALTS_CAPTURE_ERR_FORMAT;

    AVFrameRateRange *range = ranges[range_index];
    CMTime duration = endpoint == 0 ? range.minFrameDuration
                                    : range.maxFrameDuration;
    CMVideoDimensions dimensions =
        CMVideoFormatDescriptionGetDimensions(format.formatDescription);
    if (!CMTIME_IS_NUMERIC(duration) || duration.value <= 0 ||
        duration.timescale <= 0 ||
        (uint64_t)duration.value > UINT32_MAX ||
        (uint64_t)duration.timescale > UINT32_MAX ||
        dimensions.width <= 0 || dimensions.height <= 0) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }

    mode->width = dimensions.width;
    mode->height = dimensions.height;
    mode->framerate_numerator = (uint32_t)duration.timescale;
    mode->framerate_denominator = (uint32_t)duration.value;
    mode->format = SALTS_VIDEO_CAPTURE_FORMAT_BGRA;
    mode->mode_id = avf_mode_id(format_index, range_index, endpoint);
    if (out_format) *out_format = format;
    if (out_duration) *out_duration = duration;
    return SALTS_CAPTURE_OK;
}

static int avf_modes_equal(const video_native_mode_t *lhs,
                           const video_native_mode_t *rhs) {
    return lhs->width == rhs->width && lhs->height == rhs->height &&
           lhs->framerate_numerator == rhs->framerate_numerator &&
           lhs->framerate_denominator == rhs->framerate_denominator &&
           lhs->format == rhs->format && lhs->mode_id == rhs->mode_id;
}

/* =============================================================================
 * Device Enumeration
 * ============================================================================= */

int capture_list_video_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    @autoreleasepool {
        int count = 0;

        AVCaptureDeviceDiscoverySession *discoverySession =
            [AVCaptureDeviceDiscoverySession
                discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera,
                                                   AVCaptureDeviceTypeExternalUnknown]
                mediaType:AVMediaTypeVideo
                position:AVCaptureDevicePositionUnspecified];

        NSArray<AVCaptureDevice *> *videoDevices = discoverySession.devices;

        for (AVCaptureDevice *device in videoDevices) {
            if (count >= max_count) break;

            capture_device_t *dev = &devices[count];
            memset(dev, 0, sizeof(*dev));

            dev->index = count;
            dev->type = SALTS_CAPTURE_TYPE_VIDEO;
            dev->is_default = (count == 0) ? 1 : 0;

            const char *name = [device.localizedName UTF8String];
            const char *uniqueID = [device.uniqueID UTF8String];

            if (name) {
                strncpy(dev->name, name, sizeof(dev->name) - 1);
            }
            if (uniqueID) {
                strncpy(dev->id, uniqueID, sizeof(dev->id) - 1);
            }

            count++;
        }

        return count;
    }
}

static int avf_video_device_open(const char *device_id, void **backend_ctx) {
    avf_video_device_ctx_t *ctx;

    if (!backend_ctx) return SALTS_CAPTURE_ERR_FORMAT;
    *backend_ctx = NULL;
    @autoreleasepool {
        AVCaptureDevice *device = avf_find_video_device(device_id);
        const char *unique_id;
        if (!device) return SALTS_CAPTURE_ERR_DEVICE;
        unique_id = [device.uniqueID UTF8String];
        if (!unique_id || strlen(unique_id) >= sizeof(ctx->device_id)) {
            return SALTS_CAPTURE_ERR_FORMAT;
        }

        ctx = (avf_video_device_ctx_t *)calloc(1, sizeof(*ctx));
        if (!ctx) return SALTS_CAPTURE_ERR_NOMEM;
        memcpy(ctx->device_id, unique_id, strlen(unique_id) + 1);
        *backend_ctx = ctx;
        return SALTS_CAPTURE_OK;
    }
}

static void avf_video_device_close(void *backend_ctx) {
    free(backend_ctx);
}

static int avf_video_device_list_modes(
    void *backend_ctx,
    int standard_fps_only,
    video_native_mode_t *modes,
    size_t capacity,
    size_t *out_count) {
    avf_video_device_ctx_t *ctx = (avf_video_device_ctx_t *)backend_ctx;
    size_t count = 0;

    if (!ctx || !modes || capacity == 0 || !out_count) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }
    memset(modes, 0, sizeof(*modes) * capacity);

    @autoreleasepool {
        AVCaptureDevice *device = avf_find_video_device(ctx->device_id);
        if (!device) return SALTS_CAPTURE_ERR_DEVICE;

        for (uint32_t format_index = 0;
             format_index < (uint32_t)device.formats.count;
             ++format_index) {
            AVCaptureDeviceFormat *format = device.formats[format_index];
            NSArray<AVFrameRateRange *> *ranges =
                format.videoSupportedFrameRateRanges;
            for (uint32_t range_index = 0;
                 range_index < (uint32_t)ranges.count;
                 ++range_index) {
                AVFrameRateRange *range = ranges[range_index];
                unsigned endpoints = CMTimeCompare(range.minFrameDuration,
                                                    range.maxFrameDuration) == 0
                                     ? 1 : 2;
                for (unsigned endpoint = 0; endpoint < endpoints; ++endpoint) {
                    video_native_mode_t mode = {0};
                    if (avf_make_mode(device, format_index, range_index, endpoint,
                                      &mode, NULL, NULL) == SALTS_CAPTURE_OK &&
                        (!standard_fps_only || video_mode_is_standard_fps(&mode))) {
                        modes[count++] = mode;
                        if (count == capacity) goto done;
                    }
                }
            }
        }
done:
        *out_count = count;
        return SALTS_CAPTURE_OK;
    }
}

/* =============================================================================
 * Video Capture Implementation
 * ============================================================================= */

static int avf_video_device_create_capture(
    void *backend_ctx,
    const video_native_mode_t *mode,
    capture_t **out_capture) {
    avf_video_device_ctx_t *device_ctx =
        (avf_video_device_ctx_t *)backend_ctx;
    if (!device_ctx || !mode || !out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;

    uint32_t format_index = (uint32_t)(mode->mode_id >> 32);
    uint32_t range_index =
        (uint32_t)(mode->mode_id & UINT32_MAX) >> 1;
    uint32_t endpoint = (uint32_t)(mode->mode_id & 1u);

    @autoreleasepool {
        AVCaptureDevice *device = avf_find_video_device(device_ctx->device_id);
        video_native_mode_t actual_mode;
        AVCaptureDeviceFormat *selected_format = nil;
        CMTime duration = kCMTimeInvalid;
        NSError *error = nil;
        capture_t *capture;
        avf_video_ctx_t *ctx;

        if (!device ||
            avf_make_mode(device, format_index, range_index, endpoint,
                          &actual_mode, &selected_format, &duration) !=
                SALTS_CAPTURE_OK ||
            !avf_modes_equal(&actual_mode, mode)) {
            return SALTS_CAPTURE_ERR_FORMAT;
        }

        capture = (capture_t *)calloc(1, sizeof(*capture));
        ctx = (avf_video_ctx_t *)calloc(1, sizeof(*ctx));
        if (!capture || !ctx) {
            free(capture);
            free(ctx);
            return SALTS_CAPTURE_ERR_NOMEM;
        }
        capture->type = SALTS_CAPTURE_TYPE_VIDEO;
        capture->state = SALTS_CAPTURE_STATE_STOPPED;
        capture->platform_ctx = ctx;
        if (![device lockForConfiguration:&error]) goto error;
        device.activeFormat = selected_format;
        device.activeVideoMinFrameDuration = duration;
        device.activeVideoMaxFrameDuration = duration;
        [device unlockForConfiguration];

        ctx->session = [[AVCaptureSession alloc] init];
        if (!ctx->session) goto error;
        AVCaptureDeviceInput *input =
            [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
        if (!input || ![ctx->session canAddInput:input]) goto error;
        [ctx->session addInput:input];

        ctx->output = [[AVCaptureVideoDataOutput alloc] init];
        ctx->output.videoSettings = @{
            (NSString *)kCVPixelBufferPixelFormatTypeKey :
                @(kCVPixelFormatType_32BGRA)
        };
        ctx->output.alwaysDiscardsLateVideoFrames = YES;
        ctx->delegate = [[SaltsVideoCaptureDelegate alloc] init];
        ctx->captureQueue = dispatch_queue_create(
            "turbo.video.capture", DISPATCH_QUEUE_SERIAL);
        if (!ctx->output || !ctx->delegate || !ctx->captureQueue ||
            ![ctx->session canAddOutput:ctx->output]) {
            goto error;
        }
        dispatch_queue_set_specific(ctx->captureQueue, &video_queue_key, ctx,
                                    NULL);
        [ctx->session addOutput:ctx->output];

        *out_capture = capture;
        return SALTS_CAPTURE_OK;

error:
        avfoundation_video_destroy(capture);
        return SALTS_CAPTURE_ERR_DEVICE;
    }
}

const video_backend_ops_t *video_platform_backend(void) {
    static const video_backend_ops_t ops = {
        avf_video_device_open,
        avf_video_device_close,
        avf_video_device_list_modes,
        avf_video_device_create_capture
    };
    return &ops;
}

void video_capture_set_callback(capture_t *capture,
                                       video_capture_cb cb,
                                       void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO) return;
    avf_video_ctx_t *ctx = capture->platform_ctx;
    void (^set_callback)(void) = ^{
        capture->video_cb = cb;
        capture->user_data = user_data;
    };
    if (dispatch_get_specific(&video_queue_key) == ctx) {
        set_callback();
    } else {
        dispatch_sync(ctx->captureQueue, set_callback);
    }
}

/* The owner controls the session. The sample queue alone accesses the
 * delegate's capture pointer and owns the frame scratch buffer. */
int avfoundation_video_start(capture_t *capture) {
    avf_video_ctx_t *ctx = capture->platform_ctx;
    @autoreleasepool {
        [ctx->output setSampleBufferDelegate:ctx->delegate
                                       queue:ctx->captureQueue];
        [ctx->session startRunning];
        if (![ctx->session isRunning]) {
            [ctx->output setSampleBufferDelegate:nil queue:NULL];
            dispatch_sync(ctx->captureQueue, ^{});
            return -1;
        }
        dispatch_sync(ctx->captureQueue, ^{
            ctx->delegate.capture = capture;
        });
        return 0;
    }
}

void avfoundation_video_stop(capture_t *capture) {
    avf_video_ctx_t *ctx = capture->platform_ctx;
    @autoreleasepool {
        if (ctx->captureQueue) {
            dispatch_sync(ctx->captureQueue, ^{
                ctx->delegate.capture = NULL;
            });
        }
        [ctx->output setSampleBufferDelegate:nil queue:NULL];
        if ([ctx->session isRunning]) [ctx->session stopRunning];
        if (ctx->captureQueue) dispatch_sync(ctx->captureQueue, ^{});
    }
}

void avfoundation_video_destroy(capture_t *capture) {
    if (!capture) return;
    avf_video_ctx_t *ctx = capture->platform_ctx;

    avfoundation_video_stop(capture);
    @autoreleasepool {
        [ctx->session release];
        [ctx->output release];
        if (ctx->captureQueue) dispatch_release(ctx->captureQueue);
        [ctx->delegate release];
    }
    free(ctx);
    free(capture);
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

#endif /* __APPLE__ && __MACH__ */
