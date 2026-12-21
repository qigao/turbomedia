#ifndef TURBO_SIP_GATEWAY_RTC_LEG_INTERNAL_H
#define TURBO_SIP_GATEWAY_RTC_LEG_INTERNAL_H

#include "rtc_leg.h"
#include "turbo_media_caller.h"
#include "video_relay.h"
#include <libswresample/swresample.h>
#include <stdatomic.h>
#include <threads/threads.h>

enum {
    PCM_FRAME_MS = 20,
    G711_MAX_AGE_MS = 60,
    PCM_QUEUE_FRAMES = 8,
    PCM_MAX_AGE_MS = PCM_QUEUE_FRAMES * PCM_FRAME_MS,
    PCM_MAX_INPUT_SAMPLES = PCM_QUEUE_FRAMES * GATEWAY_PCM_SAMPLES,
    SIP_SAMPLE_RATE = 8000,
    OPUS_SAMPLE_RATE = 48000,
    OPUS_FRAME_SAMPLES = OPUS_SAMPLE_RATE * PCM_FRAME_MS / 1000,
    OPUS_MAX_PACKET_SAMPLES = 6 * OPUS_FRAME_SAMPLES,
    RESAMPLER_OUTPUT_SAMPLES = 2 * OPUS_FRAME_SAMPLES,
    VIDEO_STARTUP_KEYFRAME_REQUESTS = 2,
    VIDEO_STARTUP_KEYFRAME_RETRY_MS = 1000
};

typedef struct pcm_frame {
    int16_t samples[GATEWAY_PCM_SAMPLES];
    uint64_t ready_at;
} pcm_frame;

typedef struct pcm_slot {
    int16_t building[GATEWAY_PCM_SAMPLES];
    size_t used;
    uint64_t building_since;
    pcm_frame frames[PCM_QUEUE_FRAMES];
    size_t first;
    size_t count;
    uint64_t next_pop_at;
} pcm_slot;

typedef struct rtc_video {
    gateway_video_queue from_rtc;
    gateway_video_queue to_rtc;
    uint64_t next_keyframe_request;
    unsigned send_failures;
    unsigned keyframe_requests;
    atomic_int sip_keyframe_requested;
    uint8_t payload_type;
} rtc_video;

struct gateway_rtc_leg {
    sync_thread_t thread;
    sync_mutex_t mutex;
    tstr offer;
    tstr answer;
    const char *stun;
    const char *turn;
    int loopback;
    int allow_video;
    rtc_video *video;
    /* Set by the RTC owner before publishing ready. Immutable after that. */
    int opus;
    atomic_int stop;
    atomic_int ended;
    atomic_int ready;
    atomic_int peer_state;
    atomic_int media_enabled;
    atomic_int media_error;
    atomic_uint drops;
    /* The DataChannel owner exclusively consumes this converter. The RTC
     * control owner frees it after peer destruction has drained callbacks. */
    SwrContext *from_opus;
    uint64_t last_decode_at;
    pcm_slot to_rtc;
    pcm_slot to_sip;
    /* Desk identity is immutable. Only the controller opens the gate for
       caller speech. One atomic word pairs a DTMF digit with its window. */
    const gateway_desk_config *desk;
    unsigned slot;
    char caller[TURBO_CALLER_BYTES];
    atomic_int live;
    atomic_uint_fast64_t input;
};

void gateway_desk_owner(void *user);
void gateway_pcm_push(gateway_rtc_leg *leg, pcm_slot *slot, const void *pcm, size_t samples);
int gateway_pcm_pop(gateway_rtc_leg *leg, pcm_slot *slot, int16_t pcm[GATEWAY_PCM_SAMPLES]);

#endif
