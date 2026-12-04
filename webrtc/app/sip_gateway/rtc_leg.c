#include "rtc_leg.h"
#include "turbo_peer_connection.h"
#include "turbo_sdp.h"
#include "video_relay.h"

#include <core/clock.h>
#include <core/platform.h>
#include <libswresample/swresample.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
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
    atomic_int audio_enabled;
    atomic_int media_error;
    atomic_uint drops;
    /* The DataChannel owner exclusively consumes this converter. The RTC
     * control owner frees it after peer destruction has drained callbacks. */
    SwrContext *from_opus;
    uint64_t last_decode_at;
    pcm_slot to_rtc;
    pcm_slot to_sip;
};

static void push_pcm(gateway_rtc_leg *leg, pcm_slot *slot, const void *pcm, size_t samples)
{
    if (!atomic_load(&leg->audio_enabled) || atomic_load(&leg->stop))
        return;
    const size_t capacity = leg->opus ? PCM_QUEUE_FRAMES : 1u;
    const uint64_t max_age = leg->opus ? PCM_MAX_AGE_MS : G711_MAX_AGE_MS;
    const size_t input_limit = leg->opus ? PCM_MAX_INPUT_SAMPLES : 6u * GATEWAY_PCM_SAMPLES;
    if (samples > input_limit) {
        atomic_fetch_add(&leg->drops, 1);
        return;
    }

    const uint8_t *input = pcm;
    sync_mutex_lock(&leg->mutex);
    const uint64_t now = monotonic_ms();
    if (slot->used && now - slot->building_since >= max_age) {
        slot->used = 0;
        atomic_fetch_add(&leg->drops, 1);
    }
    while (samples) {
        if (!slot->used)
            slot->building_since = now;
        size_t available = GATEWAY_PCM_SAMPLES - slot->used;
        size_t count = samples < available ? samples : available;
        memcpy(slot->building + slot->used, input, count * sizeof(int16_t));
        input += count * sizeof(int16_t);
        samples -= count;
        slot->used += count;
        if (slot->used == GATEWAY_PCM_SAMPLES) {
            if (slot->count == capacity) {
                slot->first = (slot->first + 1u) % PCM_QUEUE_FRAMES;
                --slot->count;
                atomic_fetch_add(&leg->drops, 1);
            }
            size_t tail = (slot->first + slot->count) % PCM_QUEUE_FRAMES;
            memcpy(slot->frames[tail].samples, slot->building, sizeof(slot->building));
            slot->frames[tail].ready_at = now;
            ++slot->count;
            slot->used = 0;
        }
    }
    sync_mutex_unlock(&leg->mutex);
}

static int pop_pcm(gateway_rtc_leg *leg, pcm_slot *slot, int16_t pcm[GATEWAY_PCM_SAMPLES])
{
    int available = 0;
    const uint64_t max_age = leg->opus ? PCM_MAX_AGE_MS : G711_MAX_AGE_MS;
    sync_mutex_lock(&leg->mutex);
    const uint64_t now = monotonic_ms();
    while (slot->count && now - slot->frames[slot->first].ready_at >= max_age) {
        slot->first = (slot->first + 1u) % PCM_QUEUE_FRAMES;
        --slot->count;
        atomic_fetch_add(&leg->drops, 1);
    }
    if (slot->count && (!leg->opus || now >= slot->next_pop_at)) {
        memcpy(pcm, slot->frames[slot->first].samples, sizeof(slot->building));
        slot->first = (slot->first + 1u) % PCM_QUEUE_FRAMES;
        --slot->count;
        slot->next_pop_at = now - slot->next_pop_at < PCM_FRAME_MS
            ? slot->next_pop_at + PCM_FRAME_MS : now + PCM_FRAME_MS;
        available = 1;
    }
    sync_mutex_unlock(&leg->mutex);
    return available;
}

static SwrContext *mono_resampler(int input_rate, int output_rate)
{
    SwrContext *context = NULL;
    AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
    if (swr_alloc_set_opts2(&context, &mono, AV_SAMPLE_FMT_S16, output_rate,
                           &mono, AV_SAMPLE_FMT_S16, input_rate, 0, NULL) < 0 ||
        swr_init(context) < 0)
        swr_free(&context);
    return context;
}

static int resample(SwrContext *context, const void *input, int input_samples,
                    int16_t *output, int output_capacity)
{
    const int bound = swr_get_out_samples(context, input_samples);
    if (bound < 0 || bound > output_capacity)
        return -1;
    const uint8_t *in[] = {input};
    uint8_t *out[] = {(uint8_t *)output};
    return swr_convert(context, out, output_capacity, in, input_samples);
}

static int reset_after_idle(SwrContext *context, uint64_t *last, uint64_t now)
{
    const int idle = *last && now - *last >= PCM_MAX_AGE_MS;
    *last = now;
    if (idle) {
        swr_close(context);
        if (swr_init(context) < 0)
            return -1;
    }
    return idle;
}

static void on_rtc_pcm(turbo_media_track_t *track, const uint8_t *data, size_t len,
                       uint64_t timestamp, void *user)
{
    gateway_rtc_leg *leg = user;
    (void)track;
    (void)timestamp;
    if (!len || len % sizeof(int16_t) || !atomic_load(&leg->audio_enabled) ||
        atomic_load(&leg->stop) || atomic_load(&leg->media_error))
        return;
    const size_t samples = len / sizeof(int16_t);
    if (!leg->from_opus) {
        push_pcm(leg, &leg->to_sip, data, samples);
        return;
    }
    if (samples > OPUS_MAX_PACKET_SAMPLES) {
        atomic_fetch_add(&leg->drops, 1);
        return;
    }
    int16_t converted[PCM_MAX_INPUT_SAMPLES];
    int count = reset_after_idle(leg->from_opus, &leg->last_decode_at, monotonic_ms());
    if (count >= 0)
        count = resample(leg->from_opus, data, (int)samples, converted, PCM_MAX_INPUT_SAMPLES);
    if (count < 0) {
        atomic_store(&leg->media_error, 1);
    } else if (count) {
        push_pcm(leg, &leg->to_sip, converted, (size_t)count);
    }
}

static void on_peer_state(turbo_peer_connection_t *peer, turbo_peer_state_t state, void *user)
{
    gateway_rtc_leg *leg = user;
    (void)peer;
    atomic_store(&leg->peer_state, state);
}

static int select_tracks(tstr offer, turbo_media_track_config_t *track, int allow_video, int *video)
{
    sdp_session_t *sdp = malloc(sizeof(*sdp));
    if (!sdp)
        return 0;
    int supported = 0;
    if (sdp_parse(offer, tstr_len(offer), sdp) == 0 &&
        (sdp->media_count == 1 || (allow_video && sdp->media_count == 2))) {
        const int audio_index = sdp->media[0].type == SDP_MEDIA_AUDIO ? 0 : sdp->media_count - 1;
        const sdp_media_t *media = &sdp->media[audio_index];
        const sdp_media_t *other = &sdp->media[1 - audio_index];
        *video = sdp->media_count == 2;
        const sdp_codec_t *h264 = *video && other->rtcp_mux ? gateway_video_codec(other) : NULL;
        const sdp_codec_t pcmu = { .name = "PCMU", .clock_rate = SIP_SAMPLE_RATE, .channels = 1 };
        const sdp_codec_t opus = { .name = "opus", .clock_rate = OPUS_SAMPLE_RATE, .channels = 2 };
        const sdp_codec_t pcma = { .name = "PCMA", .clock_rate = SIP_SAMPLE_RATE, .channels = 1 };
        sdp_media_t capability = { .type = SDP_MEDIA_AUDIO };
        sdp_codec_t selected;
        sdp_media_add_codec(&capability, &pcmu);
        sdp_media_add_codec(&capability, &opus);
        sdp_media_add_codec(&capability, &pcma);
        supported = media->type == SDP_MEDIA_AUDIO && media->port && media->rtcp_mux &&
                    media->direction == SDP_DIRECTION_SENDRECV &&
                    sdp_negotiate_codecs(&capability, media, &selected, 1) == 1 &&
                    (!*video || (h264 && h264->payload_type != selected.payload_type));
        if (supported) {
            track->codec = TURBO_CODEC_PCMU;
            if (strcmp(selected.name, opus.name) == 0)
                track->codec = TURBO_CODEC_OPUS;
            else if (strcmp(selected.name, pcma.name) == 0)
                track->codec = TURBO_CODEC_PCMA;
            track->audio.sample_rate = selected.clock_rate;
        }
    }
    free(sdp);
    return supported;
}

static void on_rtc_video(turbo_media_track_t *track, const uint8_t *packet, size_t bytes, void *user)
{
    gateway_rtc_leg *leg = user;
    if (atomic_load(&leg->audio_enabled) && !atomic_load(&leg->stop)) {
        rtc_video *video = leg->video;
        if (video->keyframe_requests < VIDEO_STARTUP_KEYFRAME_REQUESTS) {
            const uint64_t now = monotonic_ms();
            if (now >= video->next_keyframe_request) {
                /* The PBX may still be connecting its other media leg when the call is answered. */
                ++video->keyframe_requests;
                video->next_keyframe_request = now + VIDEO_STARTUP_KEYFRAME_RETRY_MS;
                turbo_media_track_request_keyframe(track);
            }
        }
        gateway_video_queue_push(&video->from_rtc, packet, bytes, video->payload_type);
    }
}

static void send_rtc_video(gateway_rtc_leg *leg, turbo_media_track_t *track)
{
    gateway_video_queue *queue = &leg->video->to_rtc;
    const gateway_video_frame *frame = gateway_video_queue_take(queue);
    if (!frame) return;
    for (unsigned i = 0; i < frame->count; ++i) {
        const gateway_video_packet *packet = &frame->packets[i];
        uint8_t wire[GATEWAY_VIDEO_PACKET_BYTES];
        memcpy(wire, packet->wire, packet->size);
        wire[1] = (uint8_t)((wire[1] & 0x80u) | leg->video->payload_type);
        if (turbo_media_track_send_rtp_packet(track, wire, packet->size, NULL) != 0) {
            ++leg->video->send_failures;
            break;
        }
    }
    gateway_video_queue_release(queue);
}

typedef struct opus_sender {
    SwrContext *resampler;
    int16_t frame[OPUS_FRAME_SAMPLES];
    size_t used;
    uint64_t last_pcm_at;
} opus_sender;

static void send_pcm(gateway_rtc_leg *leg, turbo_media_track_t *track, const int16_t *pcm, size_t count)
{
    if (turbo_media_track_send_frame(track, (const uint8_t *)pcm, count * sizeof(*pcm), 0) != 0)
        atomic_fetch_add(&leg->drops, 1);
}

static int send_opus(gateway_rtc_leg *leg, turbo_media_track_t *track, opus_sender *sender,
                     const int16_t pcm[GATEWAY_PCM_SAMPLES])
{
    const int idle = reset_after_idle(sender->resampler, &sender->last_pcm_at, monotonic_ms());
    if (idle < 0)
        return -1;
    if (idle)
        sender->used = 0;
    int16_t converted[RESAMPLER_OUTPUT_SAMPLES];
    const int count = resample(sender->resampler, pcm, GATEWAY_PCM_SAMPLES,
                               converted, RESAMPLER_OUTPUT_SAMPLES);
    if (count < 0)
        return -1;
    size_t offset = 0;
    while (offset < (size_t)count) {
        const size_t remaining = (size_t)count - offset;
        const size_t room = OPUS_FRAME_SAMPLES - sender->used;
        const size_t samples = remaining < room ? remaining : room;
        memcpy(sender->frame + sender->used, converted + offset, samples * sizeof(*pcm));
        offset += samples;
        sender->used += samples;
        if (sender->used == OPUS_FRAME_SAMPLES) {
            send_pcm(leg, track, sender->frame, OPUS_FRAME_SAMPLES);
            sender->used = 0;
        }
    }
    return 0;
}

static void rtc_owner(void *user)
{
    gateway_rtc_leg *leg = user;
    const char *stun = leg->stun;
    const char *turn = leg->turn;
    const turbo_peer_config_t config = {
        .allow_loopback = leg->loopback, .disable_datachannel = 1, .user_data = leg,
        .stun_servers = stun ? &stun : NULL, .stun_server_count = stun ? 1 : 0,
        .turn_servers = turn ? &turn : NULL, .turn_server_count = turn ? 1 : 0
    };
    const turbo_peer_callbacks_t callbacks = { .on_state_change = on_peer_state };
    turbo_media_track_config_t audio = {
        .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_SENDRECV,
        .audio = { .channels = 1, .frame_size_ms = PCM_FRAME_MS }
    };
    turbo_peer_connection_t *peer = NULL;
    turbo_media_track_t *track = NULL;
    turbo_media_track_t *video_track = NULL;
    int want_video = 0;
    opus_sender sender = {0};
    char answer[GATEWAY_SDP_BYTES];
    if (atomic_load(&leg->stop) || !select_tracks(leg->offer, &audio, leg->allow_video, &want_video))
        goto done;
    leg->opus = audio.codec == TURBO_CODEC_OPUS;
    if (leg->opus) {
        leg->from_opus = mono_resampler(OPUS_SAMPLE_RATE, SIP_SAMPLE_RATE);
        sender.resampler = mono_resampler(SIP_SAMPLE_RATE, OPUS_SAMPLE_RATE);
        if (!leg->from_opus || !sender.resampler)
            goto done;
    }
    peer = turbo_peer_connection_create(&config, &callbacks);
    if (!peer)
        goto done;
    track = turbo_peer_connection_add_track_ex(peer, &audio);
    if (!track)
        goto done;
    turbo_media_track_set_user_data(track, leg);
    turbo_media_track_on_frame(track, on_rtc_pcm);
    if (want_video) {
        const turbo_media_track_config_t video_config = {
            .type = TURBO_RTC_MEDIA_TRACK_VIDEO, .direction = TURBO_MEDIA_DIRECTION_SENDRECV,
            .codec = TURBO_CODEC_H264,
            .video = {.width = 640, .height = 480, .framerate = 30, .bitrate = 512000,
                      .keyframe_interval = 30}
        };
        video_track = turbo_peer_connection_add_track_ex(peer, &video_config);
        if (!video_track) goto done;
        leg->video = calloc(1, sizeof(*leg->video));
        if (!leg->video) goto done;
        gateway_video_queue_init(&leg->video->from_rtc);
        gateway_video_queue_init(&leg->video->to_rtc);
        turbo_media_track_set_user_data(video_track, leg);
        turbo_media_track_on_rtp_packet(video_track, on_rtc_video);
    }
    if (turbo_peer_connection_set_remote_description(peer, "offer", leg->offer) != 0 ||
        turbo_peer_connection_create_answer(peer, answer, sizeof(answer)) <= 0)
        goto done;

    sync_mutex_lock(&leg->mutex);
    leg->answer = tstr_dup(answer);
    int answered = leg->answer != NULL;
    sync_mutex_unlock(&leg->mutex);
    if (!answered)
        goto done;

    while (!atomic_load(&leg->stop) && !atomic_load(&leg->media_error)) {
        const int state = atomic_load(&leg->peer_state);
        if (state == TURBO_PEER_STATE_FAILED || state == TURBO_PEER_STATE_CLOSED ||
            state == TURBO_PEER_STATE_DISCONNECTED || turbo_peer_connection_poll(peer) != 0)
            break;
        if (state == TURBO_PEER_STATE_CONNECTED && !atomic_load(&leg->ready)) {
            if (turbo_media_track_start(track) != 0 ||
                (video_track && turbo_media_track_start(video_track) != 0))
                break;
            if (video_track)
                leg->video->payload_type = turbo_media_track_get_payload_type(video_track);
            atomic_store(&leg->ready, 1);
        }
        int16_t pcm[GATEWAY_PCM_SAMPLES];
        if (atomic_load(&leg->ready) && pop_pcm(leg, &leg->to_rtc, pcm)) {
            if (!sender.resampler) {
                send_pcm(leg, track, pcm, GATEWAY_PCM_SAMPLES);
            } else if (send_opus(leg, track, &sender, pcm) != 0) {
                atomic_store(&leg->media_error, 1);
            }
        }
        if (video_track && atomic_load(&leg->audio_enabled))
            send_rtc_video(leg, video_track);
        sleep_ms(2);
    }

done:
    atomic_store(&leg->ready, 0);
    if (peer)
        turbo_peer_connection_destroy(peer);
    swr_free(&sender.resampler);
    swr_free(&leg->from_opus);
    atomic_store(&leg->ended, 1);
}

gateway_rtc_leg *gateway_rtc_start(vstr offer, int loopback, const char *stun, const char *turn,
                                   int allow_video)
{
    if (!offer.data || !offer.len || offer.len >= GATEWAY_SDP_BYTES ||
        memchr(offer.data, '\0', offer.len))
        return NULL;
    gateway_rtc_leg *leg = calloc(1, sizeof(*leg));
    if (!leg)
        return NULL;
    leg->offer = tstr_new_len(offer.data, offer.len);
    leg->loopback = loopback;
    leg->allow_video = allow_video;
    leg->stun = stun;
    leg->turn = turn;
    atomic_init(&leg->stop, 0);
    atomic_init(&leg->ended, 0);
    atomic_init(&leg->ready, 0);
    atomic_init(&leg->peer_state, TURBO_PEER_STATE_NEW);
    atomic_init(&leg->audio_enabled, 0);
    atomic_init(&leg->media_error, 0);
    atomic_init(&leg->drops, 0);
    if (leg->offer) {
        sync_mutex_init(&leg->mutex);
        if (sync_thread_create(&leg->thread, rtc_owner, leg) == 0)
            return leg;
        sync_mutex_destroy(&leg->mutex);
    }
    tstr_free(leg->offer);
    free(leg);
    return NULL;
}

void gateway_rtc_stop(gateway_rtc_leg *leg)
{
    if (leg)
        atomic_store(&leg->stop, 1);
}

int gateway_rtc_ended(const gateway_rtc_leg *leg)
{
    return leg && atomic_load(&leg->ended);
}

int gateway_rtc_ready(const gateway_rtc_leg *leg)
{
    return leg && atomic_load(&leg->ready);
}

void gateway_rtc_destroy(gateway_rtc_leg *leg)
{
    if (!leg)
        return;
    gateway_rtc_stop(leg);
    sync_thread_join(&leg->thread);
    if (leg->video) {
        gateway_video_queue_destroy(&leg->video->from_rtc);
        gateway_video_queue_destroy(&leg->video->to_rtc);
        free(leg->video);
    }
    sync_mutex_destroy(&leg->mutex);
    tstr_free(leg->offer);
    tstr_free(leg->answer);
    free(leg);
}

tstr gateway_rtc_take_answer(gateway_rtc_leg *leg)
{
    sync_mutex_lock(&leg->mutex);
    tstr answer = leg->answer;
    leg->answer = NULL;
    sync_mutex_unlock(&leg->mutex);
    return answer;
}

void gateway_rtc_enable_media(gateway_rtc_leg *leg)
{
    atomic_store(&leg->audio_enabled, 1);
}

int gateway_rtc_has_video(const gateway_rtc_leg *leg)
{
    return gateway_rtc_ready(leg) && leg->video != NULL;
}

void gateway_rtc_push_video(gateway_rtc_leg *leg, const uint8_t *packet, size_t bytes,
                            uint8_t payload_type)
{
    if (leg->video && atomic_load(&leg->audio_enabled) && !atomic_load(&leg->stop))
        gateway_video_queue_push(&leg->video->to_rtc, packet, bytes, payload_type);
}

const gateway_video_frame *gateway_rtc_take_video(gateway_rtc_leg *leg)
{
    return leg->video ? gateway_video_queue_take(&leg->video->from_rtc) : NULL;
}

void gateway_rtc_release_video(gateway_rtc_leg *leg)
{
    gateway_video_queue_release(&leg->video->from_rtc);
}

void gateway_rtc_push_pcm(gateway_rtc_leg *leg, const int16_t *pcm, size_t samples)
{
    push_pcm(leg, &leg->to_rtc, pcm, samples);
}

int gateway_rtc_pop_pcm(gateway_rtc_leg *leg, int16_t pcm[GATEWAY_PCM_SAMPLES])
{
    return pop_pcm(leg, &leg->to_sip, pcm);
}

unsigned gateway_rtc_drops(const gateway_rtc_leg *leg)
{
    return atomic_load(&leg->drops);
}

unsigned gateway_rtc_video_drops(const gateway_rtc_leg *leg)
{
    const rtc_video *video = leg->video;
    return video ? video->from_rtc.drops + video->to_rtc.drops + video->send_failures : 0;
}
