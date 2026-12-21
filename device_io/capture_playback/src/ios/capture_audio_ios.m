/**
 * iOS microphone capture uses a native-format AVAudioEngine tap and converts
 * its samples to the configured interleaved PCM format.
 */
#import <AVFoundation/AVFoundation.h>
#import "capture_ios_guard.h"
#include <stdlib.h>

#define IOS_AUDIO_MAX_FRAME_SIZE_MS 2000

typedef struct {
    capture_t base;
    AVAudioEngine *engine;
    AVAudioInputNode *input_node;
    AVAudioConverter *converter;
    AVAudioPCMBuffer *pcm;
    SaltsCaptureGuard *guard;
    BOOL tap_installed;
} ios_audio_capture_t;

static uint64_t now_us(void) {
    return (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000000.0);
}

int ios_audio_start(capture_t *capture) {
    ios_audio_capture_t *cap = (ios_audio_capture_t *)capture;
    @autoreleasepool {
        AVAudioFormat *input = [cap->input_node outputFormatForBus:0];
        if (![input isEqual:cap->converter.inputFormat]) return -1;
        if (![cap->engine startAndReturnError:NULL]) return -1;
        [cap->guard resumeCallbacks];
        return 0;
    }
}

void ios_audio_stop(capture_t *capture) {
    ios_audio_capture_t *cap = (ios_audio_capture_t *)capture;
    [cap->guard pauseCallbacks];
    [cap->engine stop];
}

void ios_audio_destroy(capture_t *capture) {
    ios_audio_capture_t *cap = (ios_audio_capture_t *)capture;
    @autoreleasepool {
        ios_audio_stop(capture);
        if (cap->tap_installed) [cap->input_node removeTapOnBus:0];
        cap->input_node = nil;
        cap->engine = nil;
        cap->converter = nil;
        cap->pcm = nil;
        cap->guard = nil;
        free(cap);
    }
}

void ios_audio_set_callback(capture_t *capture, audio_capture_cb callback,
                            void *context) {
    ios_audio_capture_t *cap = (ios_audio_capture_t *)capture;
    [cap->guard setAudioCallback:callback context:context];
}

static void ios_audio_deliver(ios_audio_capture_t *cap, AVAudioPCMBuffer *input) {
    void *context;
    audio_capture_cb callback = [cap->guard audioCallbackWithContext:&context];
    if (!callback || input.frameLength == 0 ||
        ![input.format isEqual:cap->converter.inputFormat]) {
        return;
    }

    /* AVAudioEngine can deliver more frames than the requested tap size.
     * The output buffer is allocated for the maximum supported period. */
    AVAudioPCMBuffer *pcm = cap->pcm;
    if (input.frameLength > pcm.frameCapacity ||
        ![cap->converter convertToBuffer:pcm fromBuffer:input error:NULL] ||
        pcm.frameLength != input.frameLength) {
        return;
    }

    const AudioBufferList *list = pcm.audioBufferList;
    if (list->mNumberBuffers != 1) return;

    const AudioBuffer *buffer = &list->mBuffers[0];
    size_t length = (size_t)pcm.frameLength *
                    pcm.format.streamDescription->mBytesPerFrame;
    if (buffer->mData && length == buffer->mDataByteSize) {
        callback(&cap->base, buffer->mData, length, now_us(), context);
    }
}

capture_t *audio_capture_create(const char *device_id,
                                const audio_capture_config_t *config) {
    if (config &&
        ((config->sample_rate != 8000 && config->sample_rate != 16000 &&
          config->sample_rate != 24000 && config->sample_rate != 48000) ||
         (config->channels != 1 && config->channels != 2) ||
         (config->bits_per_sample != 16 && config->bits_per_sample != 32) ||
         config->frame_size_ms <= 0 ||
         config->frame_size_ms > IOS_AUDIO_MAX_FRAME_SIZE_MS)) {
        return NULL;
    }

    int rate = config ? config->sample_rate : 48000;
    int channels = config ? config->channels : 1;
    int bits = config ? config->bits_per_sample : 32;
    int period_ms = config ? config->frame_size_ms : 20;
    @autoreleasepool {
        AVAudioSession *session = [AVAudioSession sharedInstance];
        if (![session setCategory:AVAudioSessionCategoryPlayAndRecord
                       withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker |
                                   AVAudioSessionCategoryOptionAllowBluetooth
                             error:NULL] ||
            ![session setPreferredSampleRate:rate error:NULL] ||
            ![session setPreferredIOBufferDuration:(double)period_ms / 1000.0
                                             error:NULL] ||
            ![session setActive:YES error:NULL]) {
            return NULL;
        }

        if (device_id && device_id[0]) {
            NSString *uid = [NSString stringWithUTF8String:device_id];
            AVAudioSessionPortDescription *selected = nil;
            for (AVAudioSessionPortDescription *input in session.availableInputs) {
                if ([input.UID isEqualToString:uid]) {
                    selected = input;
                    break;
                }
            }
            if (!selected || ![session setPreferredInput:selected error:NULL]) {
                return NULL;
            }
        }

        if (session.inputNumberOfChannels != channels &&
            ![session setPreferredInputNumberOfChannels:channels error:NULL]) {
            return NULL;
        }

        AVAudioEngine *engine = [[AVAudioEngine alloc] init];
        AVAudioInputNode *node = engine.inputNode;
        AVAudioFormat *native = [node outputFormatForBus:0];
        if (!native || native.sampleRate != rate || native.channelCount != channels) {
            return NULL;
        }

        AVAudioCommonFormat format = bits == 16 ? AVAudioPCMFormatInt16
                                               : AVAudioPCMFormatInt32;
        AVAudioFormat *output = [[AVAudioFormat alloc]
            initWithCommonFormat:format sampleRate:rate channels:channels interleaved:YES];
        if (!output) return NULL;

        AVAudioConverter *converter =
            [[AVAudioConverter alloc] initFromFormat:native toFormat:output];
        AVAudioFrameCount max_frames =
            (AVAudioFrameCount)(rate * IOS_AUDIO_MAX_FRAME_SIZE_MS / 1000);
        AVAudioPCMBuffer *pcm =
            [[AVAudioPCMBuffer alloc] initWithPCMFormat:output frameCapacity:max_frames];
        if (!converter || !pcm) return NULL;

        ios_audio_capture_t *cap = calloc(1, sizeof(*cap));
        if (!cap) return NULL;
        SaltsCaptureGuard *guard = [[SaltsCaptureGuard alloc] initWithCapture:&cap->base];
        if (!guard) {
            free(cap);
            return NULL;
        }
        cap->base.type = SALTS_CAPTURE_TYPE_AUDIO;
        cap->base.state = SALTS_CAPTURE_STATE_STOPPED;
        cap->base.platform_ctx = cap;
        cap->engine = engine;
        cap->input_node = node;
        cap->converter = converter;
        cap->pcm = pcm;
        cap->guard = guard;

        [node installTapOnBus:0 bufferSize:(AVAudioFrameCount)(rate * period_ms / 1000)
                       format:nil block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
            (void)when;
            ios_audio_capture_t *owner = (ios_audio_capture_t *)[guard acquireCapture];
            if (!owner) return;
            @autoreleasepool {
                ios_audio_deliver(owner, buffer);
            }
            [guard releaseCapture];
        }];
        cap->tap_installed = YES;

        return &cap->base;
    }
}
