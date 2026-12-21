#ifndef SALTS_CAPTURE_IOS_GUARD_H
#define SALTS_CAPTURE_IOS_GUARD_H

#import <Foundation/Foundation.h>
#include <turbomedia/capture.h>

/* The callback block retains the guard. The owner must pause and drain
 * before releasing the capture. Callback registration is snapshotted. */
@interface SaltsCaptureGuard : NSObject

- (instancetype)initWithCapture:(capture_t *)capture;
- (capture_t *)acquireCapture;
- (void)releaseCapture;
- (void)resumeCallbacks;
- (void)pauseCallbacks;
- (void)setAudioCallback:(audio_capture_cb)callback context:(void *)context;
- (void)setVideoCallback:(video_capture_cb)callback context:(void *)context;
- (audio_capture_cb)audioCallbackWithContext:(void **)context;
- (video_capture_cb)videoCallbackWithContext:(void **)context;

@end

#endif
