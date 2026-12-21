#import "capture_ios_guard.h"

@implementation SaltsCaptureGuard {
    NSCondition *_condition;
    capture_t *_capture;
    BOOL _accepting;
    BOOL _inFlight;
}

- (instancetype)initWithCapture:(capture_t *)capture {
    self = [super init];
    if (self) {
        _condition = [[NSCondition alloc] init];
        if (!_condition) return nil;
        _capture = capture;
    }
    return self;
}

- (capture_t *)acquireCapture {
    [_condition lock];
    capture_t *capture = NULL;
    if (_accepting && !_inFlight) {
        _inFlight = YES;
        capture = _capture;
    }
    [_condition unlock];
    return capture;
}

- (void)releaseCapture {
    [_condition lock];
    _inFlight = NO;
    [_condition signal];
    [_condition unlock];
}

- (void)resumeCallbacks {
    [_condition lock];
    _accepting = YES;
    [_condition unlock];
}

- (void)pauseCallbacks {
    [_condition lock];
    _accepting = NO;
    while (_inFlight) [_condition wait];
    [_condition unlock];
}

- (void)setAudioCallback:(audio_capture_cb)callback context:(void *)context {
    [_condition lock];
    _capture->audio_cb = callback;
    _capture->user_data = context;
    [_condition unlock];
}

- (void)setVideoCallback:(video_capture_cb)callback context:(void *)context {
    [_condition lock];
    _capture->video_cb = callback;
    _capture->user_data = context;
    [_condition unlock];
}

- (audio_capture_cb)audioCallbackWithContext:(void **)context {
    [_condition lock];
    audio_capture_cb callback = _capture->audio_cb;
    *context = _capture->user_data;
    [_condition unlock];
    return callback;
}

- (video_capture_cb)videoCallbackWithContext:(void **)context {
    [_condition lock];
    video_capture_cb callback = _capture->video_cb;
    *context = _capture->user_data;
    [_condition unlock];
    return callback;
}

@end
