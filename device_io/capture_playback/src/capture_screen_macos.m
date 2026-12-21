/**
 * macOS Screen Capture Implementation
 *
 * Uses ScreenCaptureKit for display capture. ScreenCaptureKit is the supported
 * replacement for CGDisplayStream on current macOS SDKs.
 */
#import <turbomedia/capture.h>
#import "capture_apple_pixels.h"

#if defined(__APPLE__) && defined(__MACH__)

#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <time.h>
#import <stdlib.h>
#import <string.h>
#import <dispatch/dispatch.h>

typedef struct screen_ctx_s screen_ctx_t;
@class SaltsScreenStreamOutput;

struct screen_ctx_s {
    SCStream *stream;
    SaltsScreenStreamOutput *stream_output;
    dispatch_queue_t capture_queue;
    dispatch_semaphore_t stream_completion;
    CGDirectDisplayID display_id;

    int monitor_index;
    int framerate;
    int capture_cursor;
    int width;
    int height;

    capture_pixel_storage_t pixels;

    capture_t *capture;
};

@interface SaltsScreenStreamOutput : NSObject <SCStreamOutput> {
@public
    screen_ctx_t *ctx;
}
@end

static char screen_queue_key;

@implementation SaltsScreenStreamOutput

- (void)stream:(SCStream *)stream
didOutputSampleBuffer:(CMSampleBufferRef)sample_buffer
        ofType:(SCStreamOutputType)type {
    (void)stream;

    if (type != SCStreamOutputTypeScreen || !ctx || !ctx->capture->video_cb ||
        !sample_buffer || !CMSampleBufferIsValid(sample_buffer) ||
        !CMSampleBufferDataIsReady(sample_buffer)) {
        return;
    }

    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample_buffer);
    if (!pixel ||
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) !=
            kCVReturnSuccess) {
        return;
    }

    size_t size;
    const uint8_t *frame = capture_pixel_bgra(pixel, &ctx->pixels, &size);
    if (frame) {
        capture_t *capture = ctx->capture;
        capture->video_cb(capture, frame, size,
                          (int)CVPixelBufferGetWidth(pixel),
                          (int)CVPixelBufferGetHeight(pixel),
                          clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000,
                          capture->user_data);
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}

@end

int capture_list_screens(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    CGDirectDisplayID display_ids[16];
    uint32_t display_count = 0;

    CGError err = CGGetActiveDisplayList(16, display_ids, &display_count);
    if (err != kCGErrorSuccess) return -1;

    int count = 0;
    CGDirectDisplayID main_display = CGMainDisplayID();

    for (uint32_t i = 0; i < display_count && count < max_count; ++i) {
        CGDirectDisplayID display_id = display_ids[i];

        capture_device_t *dev = &devices[count];
        memset(dev, 0, sizeof(*dev));

        dev->index = count;
        dev->type = SALTS_CAPTURE_TYPE_SCREEN;
        dev->is_default = (display_id == main_display) ? 1 : 0;

        size_t width = CGDisplayPixelsWide(display_id);
        size_t height = CGDisplayPixelsHigh(display_id);

        snprintf(dev->name,
                 sizeof(dev->name),
                 "Display %d (%zux%zu)",
                 count,
                 width,
                 height);
        snprintf(dev->id, sizeof(dev->id), "%u", display_id);
        ++count;
    }

    return count;
}

capture_t *screen_capture_create(
    const screen_capture_config_t *config) {
    capture_t *capture =
        (capture_t *)calloc(1, sizeof(capture_t));
    if (!capture) return NULL;

    screen_ctx_t *ctx =
        (screen_ctx_t *)calloc(1, sizeof(screen_ctx_t));
    if (!ctx) {
        free(capture);
        return NULL;
    }

    capture->type = SALTS_CAPTURE_TYPE_SCREEN;
    capture->state = SALTS_CAPTURE_STATE_STOPPED;
    capture->platform_ctx = ctx;
    ctx->capture = capture;

    ctx->monitor_index = config ? config->monitor_index : -1;
    ctx->framerate = config && config->framerate > 0 ? config->framerate : 30;
    ctx->capture_cursor = config ? config->capture_cursor : 1;

    if (ctx->monitor_index < 0) {
        ctx->display_id = CGMainDisplayID();
    } else {
        CGDirectDisplayID display_ids[16];
        uint32_t display_count = 0;
        if (CGGetActiveDisplayList(16, display_ids, &display_count) !=
            kCGErrorSuccess) {
            free(ctx);
            free(capture);
            return NULL;
        }

        if (ctx->monitor_index >= (int)display_count) {
            free(ctx);
            free(capture);
            return NULL;
        }
        ctx->display_id = display_ids[ctx->monitor_index];
    }

    size_t width = CGDisplayPixelsWide(ctx->display_id);
    size_t height = CGDisplayPixelsHigh(ctx->display_id);
    if (width == 0 || height == 0 || width > INT_MAX || height > INT_MAX) {
        free(ctx);
        free(capture);
        return NULL;
    }
    ctx->width = (int)width;
    ctx->height = (int)height;

    ctx->capture_queue =
        dispatch_queue_create("salts.screen.capture", DISPATCH_QUEUE_SERIAL);
    if (!ctx->capture_queue) {
        free(ctx);
        free(capture);
        return NULL;
    }
    ctx->stream_completion = dispatch_semaphore_create(0);
    if (!ctx->stream_completion) {
        dispatch_release(ctx->capture_queue);
        free(ctx);
        free(capture);
        return NULL;
    }
    dispatch_queue_set_specific(ctx->capture_queue, &screen_queue_key, ctx,
                                NULL);

    return capture;
}

void screen_capture_set_callback(capture_t *capture,
                                       video_capture_cb cb,
                                       void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_SCREEN) return;
    screen_ctx_t *ctx = capture->platform_ctx;
    void (^set_callback)(void) = ^{
        capture->video_cb = cb;
        capture->user_data = user_data;
    };
    if (dispatch_get_specific(&screen_queue_key) == ctx) {
        set_callback();
    } else {
        dispatch_sync(ctx->capture_queue, set_callback);
    }
}

static SCDisplay *find_shareable_display(CGDirectDisplayID display_id) {
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    if (!semaphore) return nil;

    __block SCDisplay *selected_display = nil;

    [SCShareableContent
        getShareableContentExcludingDesktopWindows:NO
                              onScreenWindowsOnly:NO
                                completionHandler:^(
                                    SCShareableContent *content,
                                    NSError *error) {
                                    if (!error && content) {
                                        for (SCDisplay *display in
                                             content.displays) {
                                            if (display.displayID ==
                                                display_id) {
                                                selected_display =
                                                    [display retain];
                                                break;
                                            }
                                        }
                                    }
                                    dispatch_semaphore_signal(semaphore);
                                }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    dispatch_release(semaphore);
    return selected_display;
}

int macos_screen_start(capture_t *capture) {
    if (!capture || !capture->platform_ctx) return -1;
    screen_ctx_t *ctx = (screen_ctx_t *)capture->platform_ctx;

    SCDisplay *display = find_shareable_display(ctx->display_id);
    if (!display) return -1;

    NSArray *excluded_windows = [[NSArray alloc] init];
    SCContentFilter *filter =
        [[SCContentFilter alloc] initWithDisplay:display
                               excludingWindows:excluded_windows];
    [excluded_windows release];
    [display release];

    if (!filter) return -1;

    SCStreamConfiguration *configuration =
        [[SCStreamConfiguration alloc] init];
    configuration.width = (NSUInteger)ctx->width;
    configuration.height = (NSUInteger)ctx->height;
    configuration.pixelFormat = kCVPixelFormatType_32BGRA;
    configuration.minimumFrameInterval =
        CMTimeMake(1, (int32_t)ctx->framerate);
    configuration.queueDepth = 3;
    configuration.showsCursor = ctx->capture_cursor ? YES : NO;

    SaltsScreenStreamOutput *output =
        [[SaltsScreenStreamOutput alloc] init];

    SCStream *stream =
        [[SCStream alloc] initWithFilter:filter
                           configuration:configuration
                                delegate:nil];
    [configuration release];
    [filter release];

    if (!stream || !output) {
        [stream release];
        [output release];
        return -1;
    }

    NSError *add_error = nil;
    BOOL added =
        [stream addStreamOutput:output
                           type:SCStreamOutputTypeScreen
             sampleHandlerQueue:ctx->capture_queue
                          error:&add_error];
    if (!added || add_error) {
        [stream release];
        [output release];
        return -1;
    }

    dispatch_semaphore_t completion = ctx->stream_completion;
    __block int start_failed = 0;
    [stream startCaptureWithCompletionHandler:^(NSError *error) {
        start_failed = error ? 1 : 0;
        dispatch_semaphore_signal(completion);
    }];
    dispatch_semaphore_wait(completion, DISPATCH_TIME_FOREVER);

    if (start_failed) {
        NSError *remove_error = nil;
        [stream removeStreamOutput:output
                              type:SCStreamOutputTypeScreen
                             error:&remove_error];
        dispatch_sync(ctx->capture_queue, ^{});
        [stream release];
        [output release];
        return -1;
    }

    ctx->stream = stream;
    ctx->stream_output = output;
    dispatch_sync(ctx->capture_queue, ^{
        output->ctx = ctx;
    });
    return 0;
}

void macos_screen_stop(capture_t *capture) {
    if (!capture || !capture->platform_ctx) return;
    screen_ctx_t *ctx = (screen_ctx_t *)capture->platform_ctx;

    if (!ctx->stream) return;

    /* Detach on the sample queue and wait for any admitted callback to exit. */
    dispatch_sync(ctx->capture_queue, ^{
        ctx->stream_output->ctx = NULL;
    });

    dispatch_semaphore_t completion = ctx->stream_completion;
    [ctx->stream stopCaptureWithCompletionHandler:^(NSError *error) {
        (void)error;
        dispatch_semaphore_signal(completion);
    }];
    dispatch_semaphore_wait(completion, DISPATCH_TIME_FOREVER);

    [ctx->stream removeStreamOutput:ctx->stream_output
                               type:SCStreamOutputTypeScreen
                              error:NULL];
    dispatch_sync(ctx->capture_queue, ^{});
    [ctx->stream release];
    [ctx->stream_output release];
    ctx->stream = nil;
    ctx->stream_output = nil;
}

void macos_screen_destroy(capture_t *capture) {
    if (!capture) return;
    screen_ctx_t *ctx = capture->platform_ctx;

    macos_screen_stop(capture);
    dispatch_release(ctx->stream_completion);
    dispatch_release(ctx->capture_queue);
    free(ctx->pixels.data);
    free(ctx);
    free(capture);
}

#endif /* __APPLE__ && __MACH__ */
