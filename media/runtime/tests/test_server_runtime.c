#include "turbo_media_server.h"
#include <tinytest.h>
#include <threads/threads.h>
#include <core/clock.h>
#include <stdatomic.h>

#include <stdint.h>
#include <string.h>

typedef struct {
    int count;
    int failures;
    int ended;
    int error;
    int track_id[8];
    uint8_t first_byte[8];
    int64_t pts[8], dts[8];
    uint64_t sender_ntp[8];
    int has_sender_ntp[8], is_keyframe[8];
} runtime_capture_t;

static turbo_media_server_config_t server_config(void) {
    turbo_media_server_config_t config;
    memset(&config, 0, sizeof(config));
    config.max_sources = 4;
    config.command_capacity = 32;
    config.max_frame_bytes = 1024u * 1024u;
    config.source_config.max_tracks = 4;
    config.source_config.max_subscribers = 4;
    config.source_config.gop_capacity = 4;
    config.user_data = (void *)0x1234;
    return config;
}

static turbo_media_track_info_t h264_track(void) {
    turbo_media_track_info_t track;
    memset(&track, 0, sizeof(track));
    track.track_id = 0;
    track.type = TURBO_MEDIA_TRACK_VIDEO;
    strcpy(track.codec_name, "h264");
    track.payload_type = 96;
    track.clock_rate = 90000;
    track.width = 1280;
    track.height = 720;
    track.framerate = 25;
    return track;
}

static turbo_media_frame_t video_frame(int track_id,
                                       const uint8_t *data,
                                       size_t size,
                                       int64_t pts,
                                       int is_keyframe) {
    turbo_media_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.track_id = track_id;
    frame.data = data;
    frame.size = size;
    frame.pts = pts;
    frame.dts = pts;
    frame.duration = 40;
    frame.is_keyframe = is_keyframe;
    return frame;
}

static int runtime_capture_cb(const turbo_media_frame_t *frame,
                              void *user_data) {
    runtime_capture_t *capture = (runtime_capture_t *)user_data;

    if (capture->count >= 8) return TURBO_MEDIA_ERR_FULL;

    capture->track_id[capture->count] = frame->track_id;
    capture->first_byte[capture->count] = frame->size > 0 ? frame->data[0] : 0;
    capture->pts[capture->count] = frame->pts;
    capture->dts[capture->count] = frame->dts;
    capture->sender_ntp[capture->count] = frame->sender_ntp;
    capture->has_sender_ntp[capture->count] = frame->has_sender_ntp;
    capture->is_keyframe[capture->count] = frame->is_keyframe;
    capture->count++;
    return TURBO_MEDIA_OK;
}

static void runtime_capture_terminal(int status, void *context) {
    runtime_capture_t *capture = context;
    if (status == TURBO_MEDIA_OK) ++capture->ended;
    else ++capture->failures;
    capture->error = status;
}

typedef struct runtime_stats_observer {
    turbo_media_server_runtime_t *runtime;
    atomic_uint started;
    atomic_uint done;
    unsigned samples;
    unsigned failed;
} runtime_stats_observer;

static void observe_runtime_stats(void *arg) {
    runtime_stats_observer *observer = arg;
    turbo_media_server_stats_t previous = {0};
    atomic_store_explicit(&observer->started, 1u, memory_order_release);
    do {
        turbo_media_server_stats_t now = {0};
        if (turbo_media_server_runtime_get_stats(observer->runtime, &now) != TURBO_MEDIA_OK ||
            now.frames_published < previous.frames_published ||
            now.source_count > 2u ||
            now.subscriptions_removed > now.subscriptions_created ||
            now.sources_removed < previous.sources_removed) {
            observer->failed = 1u;
            return;
        }
        previous = now;
        observer->samples++;
    } while (!atomic_load_explicit(&observer->done, memory_order_acquire));
}

static int publish_open(turbo_media_server_runtime_t *runtime,
                        const turbo_media_source_key_t *key,
                        turbo_media_protocol_t protocol,
                        const turbo_media_track_info_t *tracks, size_t track_count,
                        turbo_media_protocol_session_t **session) {
    const turbo_media_protocol_session_config_t config = {
        .protocol = protocol, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
        .key = *key, .tracks = tracks, .track_count = track_count
    };
    return turbo_media_server_protocol_session_open(runtime, &config, session);
}

static int play_open(turbo_media_server_runtime_t *runtime,
                     const turbo_media_source_key_t *key, uint32_t generation,
                     int replay, runtime_capture_t *capture,
                     turbo_media_protocol_session_t **session) {
    const turbo_media_protocol_session_config_t config = {
        .protocol = TURBO_MEDIA_PROTOCOL_RTSP, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
        .key = *key, .source_generation = generation, .replay_cached = replay,
        .delivery = {runtime_capture_cb, runtime_capture_terminal, capture}
    };
    return turbo_media_server_protocol_session_open(runtime, &config, session);
}

typedef struct {
    turbo_media_server_runtime_t *runtime;
    turbo_media_source_key_t key;
    turbo_media_protocol_t protocol;
    uint8_t byte;
    atomic_uint *ready;
    atomic_uint *start;
    unsigned completed;
    int failure;
} concurrent_producer_t;

static void run_producer(void *arg) {
    concurrent_producer_t *producer = arg;
    turbo_media_track_info_t track = h264_track();
    atomic_fetch_add_explicit(producer->ready, 1u, memory_order_release);
    while (!atomic_load_explicit(producer->start, memory_order_acquire))
        sync_thread_yield();
    for (unsigned i = 0; i < 100; ++i) {
        turbo_media_protocol_session_t *publisher = NULL, *player = NULL;
        turbo_media_track_metadata_t metadata[1];
        turbo_media_source_description_t description;
        runtime_capture_t capture = {0};
        int rc = publish_open(producer->runtime, &producer->key, producer->protocol,
                              &track, 1, &publisher);
        if (rc == TURBO_MEDIA_OK)
            rc = turbo_media_server_runtime_describe_source(producer->runtime,
                &producer->key, metadata, 1, &description);
        if (rc == TURBO_MEDIA_OK)
            rc = play_open(producer->runtime, &producer->key, description.generation,
                           0, &capture, &player);
        uint8_t data[] = {producer->byte, (uint8_t)i};
        if (rc == TURBO_MEDIA_OK) {
            const turbo_media_frame_t frame = video_frame(0, data, sizeof(data), i, 1);
            rc = turbo_media_server_protocol_session_publish(publisher, &frame);
        }
        /* Publisher-first close must settle this generation's subscription. */
        if (publisher) turbo_media_server_protocol_session_close(publisher);
        if (player) turbo_media_server_protocol_session_close(player);
        if (rc != TURBO_MEDIA_OK || capture.count != 1 ||
            capture.first_byte[0] != producer->byte || capture.pts[0] != (int64_t)i) {
            producer->failure = rc != TURBO_MEDIA_OK ? rc : TURBO_MEDIA_ERR_STATE;
            return;
        }
        ++producer->completed;
    }
}

/* This deliberately stalled *test endpoint* forces a deterministic full
 * command FIFO. Production enqueue endpoints must never wait on an owner. */
typedef struct {
    atomic_uint entered;
    atomic_uint release;
    int error;
} saturation_gate_t;

static int stall_test_enqueue(const turbo_media_frame_t *frame, void *context) {
    saturation_gate_t *gate = context;
    (void)frame;
    atomic_store_explicit(&gate->entered, 1u, memory_order_release);
    while (!atomic_load_explicit(&gate->release, memory_order_acquire))
        sync_thread_yield();
    return TURBO_MEDIA_OK;
}

static void saturation_delivery_terminal(int error, void *context) {
    saturation_gate_t *gate = context;
    gate->error = error;
}

typedef struct {
    turbo_media_protocol_session_t *publisher;
    atomic_uint *settled;
    int result;
} saturation_publish_t;

static void publish_once(void *arg) {
    saturation_publish_t *op = arg;
    const uint8_t data[] = {0x17};
    const turbo_media_frame_t frame = video_frame(0, data, sizeof(data), 1, 1);
    op->result = turbo_media_server_protocol_session_publish(op->publisher, &frame);
    atomic_fetch_add_explicit(op->settled, 1u, memory_order_release);
}

suite("turbo_media_server_runtime") {
    it("serializes independent RTMP and RTSP owners with a concurrent observer") {
        turbo_media_server_config_t config = server_config();
        config.command_capacity = 4;
        turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
        runtime_stats_observer observer = {0};
        atomic_uint ready, start;
        atomic_init(&ready, 0u);
        atomic_init(&start, 0u);
        concurrent_producer_t producers[2] = {
            {.runtime = runtime, .protocol = TURBO_MEDIA_PROTOCOL_RTMP,
             .byte = 0x17, .ready = &ready, .start = &start},
            {.runtime = runtime, .protocol = TURBO_MEDIA_PROTOCOL_RTSP,
             .byte = 0x27, .ready = &ready, .start = &start}
        };
        sync_thread_t workers[2] = {NULL, NULL};
        sync_thread_t stats_thread = NULL;
        check_not_null(runtime);
        check_equal(turbo_media_source_key_init(&producers[0].key, "default", "live", "rtmp-race"), TURBO_MEDIA_OK);
        check_equal(turbo_media_source_key_init(&producers[1].key, "default", "live", "rtsp-race"), TURBO_MEDIA_OK);
        observer.runtime = runtime;
        atomic_init(&observer.started, 0u);
        atomic_init(&observer.done, 0u);
        check_equal(sync_thread_create(&stats_thread, observe_runtime_stats, &observer), SALTS_OK);
        check_equal(sync_thread_create(&workers[0], run_producer, &producers[0]), SALTS_OK);
        check_equal(sync_thread_create(&workers[1], run_producer, &producers[1]), SALTS_OK);
        if (workers[0] && workers[1] && stats_thread) {
            const uint64_t deadline = monotonic_ms() + 5000u;
            while ((atomic_load_explicit(&ready, memory_order_acquire) != 2u ||
                    !atomic_load_explicit(&observer.started, memory_order_acquire)) &&
                   monotonic_ms() < deadline)
                sleep_ms(1);
            check_equal(atomic_load_explicit(&ready, memory_order_acquire), 2u);
            check_equal(atomic_load_explicit(&observer.started, memory_order_acquire), 1u);
        }
        atomic_store_explicit(&start, 1u, memory_order_release);
        for (size_t i = 0; i < 2; ++i) {
            if (workers[i]) {
                check_equal(sync_thread_join(&workers[i]), SALTS_OK);
                sync_thread_destroy(&workers[i]);
            }
            check_equal(producers[i].failure, TURBO_MEDIA_OK);
            check_equal(producers[i].completed, 100u);
        }
        atomic_store_explicit(&observer.done, 1u, memory_order_release);
        if (stats_thread) {
            check_equal(sync_thread_join(&stats_thread), SALTS_OK);
            sync_thread_destroy(&stats_thread);
        }
        check_equal(observer.failed, 0u);
        check_true(observer.samples > 0u);
        turbo_media_server_stats_t stats;
        check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
        check_equal(stats.source_count, 0u);
        check_equal(stats.frames_published, 200u);
        check_equal(stats.sources_removed, 200u);
        check_equal(stats.tracks_registered, 200u);
        check_equal(stats.subscriptions_created, 200u);
        check_equal(stats.subscriptions_removed, 200u);
        turbo_media_server_runtime_destroy(runtime);
    }

    it("rejects a saturated publish command without executing it") {
        turbo_media_server_config_t config = server_config();
        config.command_capacity = 1;
        turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
        turbo_media_track_info_t track = h264_track();
        turbo_media_source_key_t keys[3];
        turbo_media_protocol_session_t *publishers[3] = {NULL, NULL, NULL}, *player = NULL;
        turbo_media_track_metadata_t metadata[1];
        turbo_media_source_description_t description;
        saturation_gate_t gate = {0};
        atomic_init(&gate.entered, 0u);
        atomic_init(&gate.release, 0u);
        atomic_uint settled;
        atomic_init(&settled, 0u);
        sync_thread_t threads[3] = {NULL, NULL, NULL};
        saturation_publish_t ops[3];
        const char *names[] = {"active", "pending", "competing"};
        for (size_t i = 0; i < 3; ++i) {
            check_equal(turbo_media_source_key_init(&keys[i], "default", "live", names[i]),
                        TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &keys[i], TURBO_MEDIA_PROTOCOL_RTSP,
                        &track, 1, &publishers[i]), TURBO_MEDIA_OK);
            ops[i] = (saturation_publish_t){publishers[i], &settled, TURBO_MEDIA_ERR_STATE};
        }
        check_equal(turbo_media_server_runtime_describe_source(runtime, &keys[0],
            metadata, 1, &description), TURBO_MEDIA_OK);
        const turbo_media_protocol_session_config_t play = {
            .protocol = TURBO_MEDIA_PROTOCOL_RTSP, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
            .key = keys[0], .source_generation = description.generation,
            .delivery = {stall_test_enqueue, saturation_delivery_terminal, &gate}
        };
        check_equal(turbo_media_server_protocol_session_open(runtime, &play, &player), TURBO_MEDIA_OK);
        check_equal(sync_thread_create(&threads[0], publish_once, &ops[0]), SALTS_OK);
        uint64_t deadline = monotonic_ms() + 5000u;
        while (!atomic_load_explicit(&gate.entered, memory_order_acquire) &&
               monotonic_ms() < deadline)
            sleep_ms(1);
        check_equal(atomic_load_explicit(&gate.entered, memory_order_acquire), 1u);
        check_equal(sync_thread_create(&threads[1], publish_once, &ops[1]), SALTS_OK);
        check_equal(sync_thread_create(&threads[2], publish_once, &ops[2]), SALTS_OK);
        deadline = monotonic_ms() + 5000u;
        while (!atomic_load_explicit(&settled, memory_order_acquire) &&
               monotonic_ms() < deadline)
            sleep_ms(1);
        check_equal(atomic_load_explicit(&settled, memory_order_acquire), 1u);
        atomic_store_explicit(&gate.release, 1u, memory_order_release);
        for (size_t i = 0; i < 3; ++i) {
            if (threads[i]) {
                check_equal(sync_thread_join(&threads[i]), SALTS_OK);
                sync_thread_destroy(&threads[i]);
            }
        }
        check_equal(ops[0].result, TURBO_MEDIA_OK);
        check_equal(gate.error, TURBO_MEDIA_OK);
        check_true((ops[1].result == TURBO_MEDIA_OK && ops[2].result == TURBO_MEDIA_ERR_FULL) ||
                   (ops[2].result == TURBO_MEDIA_OK && ops[1].result == TURBO_MEDIA_ERR_FULL));
        turbo_media_server_stats_t stats;
        check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
        check_equal(stats.frames_published, 2u);
        turbo_media_server_protocol_session_close(player);
        for (size_t i = 0; i < 3; ++i)
            turbo_media_server_protocol_session_close(publishers[i]);
        turbo_media_server_runtime_destroy(runtime);
    }

    group("explicit runtime and admission") {
        it("requires explicit capacities and retains runtime context") {
            turbo_media_server_config_t config = {0};
            check_null(turbo_media_server_runtime_create(NULL));
            check_null(turbo_media_server_runtime_create(&config));
            config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            check_not_null(runtime);
            check_equal((const void *)turbo_media_server_runtime_user_data(runtime),
                        (const void *)config.user_data);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("rejects frame and track-private bytes above the admission limit") {
            turbo_media_server_config_t config = server_config();
            config.max_frame_bytes = 4;
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_protocol_session_t *publisher = NULL;
            turbo_media_server_stats_t stats;
            const uint8_t data[5] = {1, 2, 3, 4, 5};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "bytes"), TURBO_MEDIA_OK);
            track.extradata = data;
            track.extradata_size = sizeof(data);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP,
                                     &track, 1, &publisher), TURBO_MEDIA_ERR_FULL);
            check_null(publisher);
            track.extradata_size = 4;
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP,
                                     &track, 1, &publisher), TURBO_MEDIA_OK);
            turbo_media_frame_t frame = video_frame(0, data, sizeof(data), 1, 1);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                        TURBO_MEDIA_ERR_FULL);
            frame.size = 4;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame),
                        TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 1u);
            check_equal(stats.frames_published, 1u);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("admits one complete publisher and rejects duplicate publishers") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_protocol_session_t *publisher = NULL, *duplicate = NULL;
            turbo_media_track_metadata_t metadata[2];
            turbo_media_source_description_t description;
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_source_key_init(&key, "default", "live", "unique"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP,
                                     &track, 1, &publisher), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     &track, 1, &duplicate), TURBO_MEDIA_ERR_EXISTS);
            check_null(duplicate);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 2, &description), TURBO_MEDIA_OK);
            check_true(description.generation > 0);
            check_equal(description.track_count, 1u);
            check_equal(metadata[0].track_id, 0);
            check_equal(metadata[0].codec_name, "h264");
            check_equal(metadata[0].clock_rate, 90000);
            check_equal(metadata[0].width, 1280);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 1u);
            check_equal(stats.tracks_registered, 1u);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 2, &description), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.sources_removed, 1u);
            /* The copied description remains ordinary caller-owned storage. */
            check_equal(metadata[0].codec_name, "h264");
            turbo_media_server_runtime_destroy(runtime);
        }

        it("does not publish a partially registered track set") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t tracks[2] = {h264_track(), h264_track()};
            turbo_media_protocol_session_t *publisher = NULL;
            turbo_media_track_metadata_t metadata[2];
            turbo_media_source_description_t description;
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_source_key_init(&key, "default", "live", "transaction"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     tracks, 0, &publisher), TURBO_MEDIA_ERR_INVALID);
            check_null(publisher);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     tracks, 2, &publisher), TURBO_MEDIA_ERR_EXISTS);
            check_null(publisher);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 2, &description), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.tracks_registered, 0u);
            tracks[1].track_id = 1;
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     tracks, 2, &publisher), TURBO_MEDIA_OK);
            memset(metadata, 0, sizeof(metadata));
            description.generation = 0;
            description.track_count = 0;
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &description), TURBO_MEDIA_ERR_FULL);
            check_equal(description.generation, 0u);
            check_equal(description.track_count, 0u);
            check_equal(metadata[0].codec_name[0], 0);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 2, &description), TURBO_MEDIA_OK);
            check_equal(description.track_count, 2u);
            check_equal(metadata[1].track_id, 1);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("copies codec private bytes for the exact described generation") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_protocol_session_t *publisher = NULL, *replacement = NULL;
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t first, next;
            uint8_t extradata[] = {1, 2, 3, 4};
            uint8_t copied[4] = {0};
            size_t written = 0;
            track.extradata = extradata;
            track.extradata_size = sizeof(extradata);
            check_equal(turbo_media_source_key_init(&key, "default", "live", "private"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     &track, 1, &publisher), TURBO_MEDIA_OK);
            extradata[0] = 9;
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &first), TURBO_MEDIA_OK);
            check_equal(metadata[0].extradata_size, sizeof(extradata));
            check_equal(turbo_media_server_runtime_copy_track_extradata(runtime, &key,
                first.generation, 0, copied, 3, &written), TURBO_MEDIA_ERR_FULL);
            check_equal(written, 0u);
            check_equal(copied[0], 0);
            check_equal(turbo_media_server_runtime_copy_track_extradata(runtime, &key,
                first.generation, 0, copied, sizeof(copied), &written), TURBO_MEDIA_OK);
            check_equal(written, sizeof(copied));
            check_equal(copied[0], 1);
            check_equal(copied[3], 4);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP,
                                     &track, 1, &replacement), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &next), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_copy_track_extradata(runtime, &key,
                first.generation, 0, copied, sizeof(copied), &written), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(copied[0], 1);
            check_equal(turbo_media_server_runtime_copy_track_extradata(runtime, &key,
                next.generation, 0, copied, sizeof(copied), &written), TURBO_MEDIA_OK);
            check_equal(copied[0], 9);
            turbo_media_server_protocol_session_close(replacement);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("rejects a second key when the source capacity is full") {
            turbo_media_server_config_t config = server_config();
            config.max_sources = 1;
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t a, b;
            turbo_media_track_info_t track = h264_track();
            turbo_media_protocol_session_t *first = NULL, *second = NULL;
            check_equal(turbo_media_source_key_init(&a, "default", "live", "a"), TURBO_MEDIA_OK);
            check_equal(turbo_media_source_key_init(&b, "default", "live", "b"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &a, TURBO_MEDIA_PROTOCOL_RTMP, &track, 1, &first), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &b, TURBO_MEDIA_PROTOCOL_RTSP, &track, 1, &second), TURBO_MEDIA_ERR_FULL);
            check_null(second);
            turbo_media_server_protocol_session_close(first);
            check_equal(publish_open(runtime, &b, TURBO_MEDIA_PROTOCOL_RTSP, &track, 1, &second), TURBO_MEDIA_OK);
            turbo_media_server_protocol_session_close(second);
            turbo_media_server_runtime_destroy(runtime);
        }
    }

    group("protocol sessions") {
        it("publishes RTMP frames to an RTSP player on the same generation") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t description;
            turbo_media_protocol_session_t *publisher = NULL, *player = NULL;
            turbo_media_server_stats_t stats;
            runtime_capture_t capture = {0};
            const uint8_t keyframe[] = {0x17, 0x01}, delta[] = {0x27, 0x01};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "cam"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP,
                                     &track, 1, &publisher), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_protocol(publisher), TURBO_MEDIA_PROTOCOL_RTMP);
            check_equal(turbo_media_server_protocol_session_role(publisher), TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &description), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &key, description.generation, 0, &capture, &player), TURBO_MEDIA_OK);
            turbo_media_frame_t frame = video_frame(0, keyframe, sizeof(keyframe), 100, 1);
            check_equal(turbo_media_server_protocol_session_publish(player, &frame), TURBO_MEDIA_ERR_STATE);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            frame = video_frame(0, delta, sizeof(delta), 140, 0);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(capture.count, 2);
            check_equal(capture.first_byte[0], 0x17);
            check_equal(capture.first_byte[1], 0x27);
            turbo_media_server_protocol_session_close(player);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 1u);
            check_equal(stats.tracks_registered, 1u);
            check_equal(stats.frames_published, 2u);
            check_equal(stats.subscriptions_created, 1u);
            check_equal(stats.subscriptions_removed, 1u);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("isolates a full subscriber and settles its handle only once") {
            turbo_media_server_config_t config = server_config();
            config.source_config.max_subscribers = 2;
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t description;
            turbo_media_protocol_session_t *publisher = NULL, *slow = NULL, *healthy = NULL, *fresh = NULL;
            runtime_capture_t blocked = {0}, good = {0}, replacement = {0};
            /* The slow endpoint has exhausted its fixed eight-entry capture. */
            blocked.count = 8;
            check_equal(turbo_media_source_key_init(&key, "default", "live", "backpressure"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP, &track, 1, &publisher), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1, &description), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &key, description.generation, 0, &blocked, &slow), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &key, description.generation, 0, &good, &healthy), TURBO_MEDIA_OK);
            const uint8_t data[] = {0x17};
            turbo_media_frame_t frame = video_frame(0, data, sizeof(data), 1, 1);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(blocked.failures, 1);
            check_equal(blocked.error, TURBO_MEDIA_ERR_FULL);
            check_equal(good.count, 1);
            /* The retired subscription releases capacity immediately. */
            check_equal(play_open(runtime, &key, description.generation, 0, &replacement, &fresh), TURBO_MEDIA_OK);
            turbo_media_server_protocol_session_close(slow);
            frame.pts = 2;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(blocked.failures, 1);
            check_equal(good.count, 2);
            check_equal(good.pts[1], 2);
            check_equal(replacement.count, 1);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.frames_published, 2u);
            check_equal(stats.subscriptions_created, 3u);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(stats.subscriptions_failed, 1u);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(good.ended, 1);
            check_equal(replacement.ended, 1);
            check_equal(blocked.ended, 0);
            check_equal(blocked.failures, 1);
            check_equal(good.failures, 0);
            check_equal(replacement.failures, 0);
            turbo_media_server_protocol_session_close(healthy);
            turbo_media_server_protocol_session_close(fresh);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.subscriptions_removed, 3u);
            check_equal(stats.subscriptions_failed, 1u);
            check_equal(stats.subscriptions_ended, 2u);
            check_equal(good.ended, 1);
            check_equal(replacement.ended, 1);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("replays the cached GOP to a late player") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t description;
            turbo_media_protocol_session_t *publisher = NULL, *player = NULL;
            runtime_capture_t replay = {0};
            const uint8_t prekey[] = {0x01}, keyframe[] = {0x02}, delta[] = {0x03};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "gop"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP,
                                     &track, 1, &publisher), TURBO_MEDIA_OK);
            turbo_media_frame_t frame = video_frame(0, prekey, sizeof(prekey), 10, 0);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            frame = video_frame(0, keyframe, sizeof(keyframe), 20, 1);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            frame = video_frame(0, delta, sizeof(delta), 60, 0);
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &description), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &key, description.generation, 1, &replay, &player), TURBO_MEDIA_OK);
            check_equal(replay.count, 2);
            check_equal(replay.first_byte[0], 0x02);
            check_equal(replay.first_byte[1], 0x03);
            check_equal(replay.pts[1], 60);
            turbo_media_server_protocol_session_close(player);
            turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("rejects missing sources and unspecified player generations") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_protocol_session_t *player = NULL;
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t description;
            runtime_capture_t capture = {0};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "missing"), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key, metadata, 1, &description), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(play_open(runtime, &key, 0, 0, &capture, &player), TURBO_MEDIA_ERR_INVALID);
            check_null(player);
            check_equal(play_open(runtime, &key, 1, 0, &capture, &player), TURBO_MEDIA_ERR_NOT_FOUND);
            check_null(player);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("settles old subscriptions and rejects a stale DESCRIBE generation") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t key;
            turbo_media_track_info_t track = h264_track();
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t first, next;
            turbo_media_protocol_session_t *publisher = NULL, *old_player = NULL;
            turbo_media_protocol_session_t *replacement = NULL, *new_player = NULL, *stale = NULL;
            turbo_media_server_stats_t stats;
            runtime_capture_t old_capture = {0}, new_capture = {0};
            const uint8_t data[] = {0x17};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "replacement"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTMP, &track, 1, &publisher), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1, &first), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &key, first.generation, 0, &old_capture, &old_player), TURBO_MEDIA_OK);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(old_capture.ended, 1);
            check_equal(old_capture.failures, 0);
            check_equal(old_capture.error, TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &key, TURBO_MEDIA_PROTOCOL_RTSP, &track, 1, &replacement), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1, &next), TURBO_MEDIA_OK);
            check_true(next.generation != first.generation);
            check_equal(play_open(runtime, &key, first.generation, 0, &old_capture, &stale), TURBO_MEDIA_ERR_NOT_FOUND);
            check_null(stale);
            check_equal(play_open(runtime, &key, next.generation, 0, &new_capture, &new_player), TURBO_MEDIA_OK);
            turbo_media_server_protocol_session_close(old_player);
            const turbo_media_frame_t frame = video_frame(0, data, sizeof(data), 100, 1);
            check_equal(turbo_media_server_protocol_session_publish(replacement, &frame), TURBO_MEDIA_OK);
            check_equal(old_capture.count, 0);
            check_equal(old_capture.ended, 1);
            check_equal(new_capture.count, 1);
            check_equal(new_capture.ended, 0);
            turbo_media_server_protocol_session_close(replacement);
            check_equal(new_capture.ended, 1);
            check_equal(new_capture.failures, 0);
            turbo_media_server_protocol_session_close(new_player);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.sources_removed, 2u);
            check_equal(stats.subscriptions_created, 2u);
            check_equal(stats.subscriptions_removed, 2u);
            check_equal(stats.subscriptions_ended, 2u);
            check_equal(stats.subscriptions_failed, 0u);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("routes two independently owned protocol sources without cross-talk") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_source_key_t a, b;
            turbo_media_track_info_t track = h264_track();
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t da, db;
            turbo_media_protocol_session_t *pa = NULL, *pb = NULL, *sa = NULL, *sb = NULL;
            runtime_capture_t ca = {0}, cb = {0};
            const uint8_t av[] = {0x17}, bv[] = {0x27};
            check_equal(turbo_media_source_key_init(&a, "default", "live", "rtmp"), TURBO_MEDIA_OK);
            check_equal(turbo_media_source_key_init(&b, "default", "live", "rtsp"), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &a, TURBO_MEDIA_PROTOCOL_RTMP, &track, 1, &pa), TURBO_MEDIA_OK);
            check_equal(publish_open(runtime, &b, TURBO_MEDIA_PROTOCOL_RTSP, &track, 1, &pb), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &a, metadata, 1, &da), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &b, metadata, 1, &db), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &a, da.generation, 0, &ca, &sa), TURBO_MEDIA_OK);
            check_equal(play_open(runtime, &b, db.generation, 0, &cb, &sb), TURBO_MEDIA_OK);
            turbo_media_frame_t frame = video_frame(0, av, sizeof(av), 1, 1);
            check_equal(turbo_media_server_protocol_session_publish(pa, &frame), TURBO_MEDIA_OK);
            frame = video_frame(0, bv, sizeof(bv), 2, 1);
            check_equal(turbo_media_server_protocol_session_publish(pb, &frame), TURBO_MEDIA_OK);
            check_equal(ca.count, 1);
            check_equal(cb.count, 1);
            check_equal(ca.first_byte[0], 0x17);
            check_equal(cb.first_byte[0], 0x27);
            turbo_media_server_protocol_session_close(sa);
            turbo_media_server_protocol_session_close(sb);
            turbo_media_server_protocol_session_close(pa);
            turbo_media_server_protocol_session_close(pb);
            turbo_media_server_runtime_destroy(runtime);
        }
    }

    group("protocol adapters") {
        it("adapts actual RTMP FLV tags through publisher and player sessions") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_protocol_session_t *publisher = NULL, *player = NULL;
            turbo_media_source_key_t key;
            turbo_media_server_stats_t stats;
            runtime_capture_t capture = {0};
            const uint8_t video_tag[] = {0x17, 0x01, 0x00};
            const uint8_t audio_tag[] = {0xaf, 0x01, 0x55};
            check_equal(turbo_media_server_rtmp_source_key(NULL, "live", "cam", &key), TURBO_MEDIA_OK);
            check_equal(key.vhost, "default");
            check_equal(key.app, "live");
            check_equal(key.stream, "cam");
            check_equal(turbo_media_server_rtmp_open_publish(runtime, NULL, "live", "cam", &publisher), TURBO_MEDIA_OK);
            const turbo_media_delivery_endpoint_t endpoint = {
                runtime_capture_cb, runtime_capture_terminal, &capture
            };
            check_equal(turbo_media_server_rtmp_open_play(runtime, NULL, "live", "cam",
                &endpoint, 0, &player), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_rtmp_publish_video(publisher, video_tag, sizeof(video_tag), 40), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_rtmp_publish_audio(publisher, audio_tag, sizeof(audio_tag), 42), TURBO_MEDIA_OK);
            check_equal(capture.count, 2);
            check_equal(capture.track_id[0], 0);
            check_equal(capture.first_byte[0], 0x17);
            check_equal(capture.track_id[1], 1);
            check_equal(capture.first_byte[1], 0xaf);
            check_equal(capture.pts[1], 42);
            turbo_media_server_protocol_session_close(player);
            turbo_media_server_protocol_session_close(publisher);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.frames_published, 2u);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("maps RTP clocks to generation-scoped sender reports without changing wire timestamps") {
            turbo_media_server_config_t config = server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_media_protocol_session_t *recorder = NULL, *player = NULL;
            turbo_media_source_key_t key;
            turbo_media_track_info_t tracks[2] = {h264_track(), h264_track()};
            turbo_media_track_metadata_t metadata[2];
            turbo_media_source_description_t description;
            runtime_capture_t capture = {0};
            static const uint8_t video[] = {
                0x80, 0xe0, 0, 1, 0xff, 0xff, 0xff, 0xf0, 1, 2, 3, 4, 0x65, 0x99
            };
            static const uint8_t audio[] = {
                0x80, 0x6f, 0, 1, 0, 0, 0xbb, 0x80, 5, 6, 7, 8, 0xf8, 0xff, 0xfe
            };
            static const uint8_t wrapped[] = {
                0x80, 0x60, 0, 2, 0, 0, 0, 0x10, 1, 2, 3, 4, 0x41, 0x99
            };
            static const uint8_t bad_extension[] = {
                0x90, 0x60, 0, 3, 0, 0, 0, 0x20, 1, 2, 3, 4, 0xbe, 0xde, 0, 1
            };
            static const uint8_t late[] = {
                0x80, 0x60, 0, 3, 0xff, 0xff, 0xd5, 0xe0, 1, 2, 3, 4, 0x41, 0x99
            };
            static const uint8_t switched[] = {
                0x80, 0x60, 0, 1, 0, 0, 0, 0x20, 9, 2, 3, 4, 0x41, 0x99
            };
            static const uint8_t switched_next[] = {
                0x80, 0x60, 0, 2, 0, 0, 7, 0x28, 9, 2, 3, 4, 0x41, 0x99
            };
            const uint64_t anchor = UINT64_C(0x1234567800000000);
            const uint64_t after_20ms = UINT64_C(0x12345678051eb851);
            tracks[1] = (turbo_media_track_info_t){
                .track_id = 1, .type = TURBO_MEDIA_TRACK_AUDIO, .codec_name = "opus",
                .payload_type = 111, .clock_rate = 48000, .sample_rate = 48000, .channels = 2
            };
            check_equal(turbo_media_server_rtsp_source_key(
                NULL, "rtsp://127.0.0.1/live/cam", &key), TURBO_MEDIA_OK);
            check_equal(key.vhost, "default");
            check_equal(key.app, "live");
            check_equal(key.stream, "cam");
            check_equal(turbo_media_server_rtsp_open_record_tracks(runtime, NULL,
                "rtsp://127.0.0.1/live/cam", tracks, 2, &recorder), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 2, &description), TURBO_MEDIA_OK);
            const turbo_media_delivery_endpoint_t endpoint = {
                runtime_capture_cb, runtime_capture_terminal, &capture
            };
            check_equal(turbo_media_server_rtsp_open_play(runtime, NULL, "/live/cam",
                description.generation, &endpoint, 0, &player), TURBO_MEDIA_OK);
            check_equal(metadata[0].clock_rate, 90000);
            check_equal(metadata[1].clock_rate, 48000);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                video, 8u), TURBO_MEDIA_ERR_INVALID);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                bad_extension, sizeof(bad_extension)), TURBO_MEDIA_ERR_INVALID);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 7,
                video, sizeof(video)), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(capture.count, 0);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                video, sizeof(video)), TURBO_MEDIA_OK);
            check_equal(capture.has_sender_ntp[0], 0);
            check_equal(turbo_media_server_protocol_session_sender_report(player, 0,
                UINT32_C(0x01020304), anchor, UINT32_C(0xfffff908)), TURBO_MEDIA_ERR_STATE);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 7,
                UINT32_C(0x01020304), anchor, UINT32_C(0xfffff908)), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x01020304), anchor, UINT32_C(0xfffff908)), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 1,
                UINT32_C(0x05060708), anchor, 47040u), TURBO_MEDIA_OK);
            /* No report becomes a media frame. Both clocks then map to the
             * same sender instant, 20 ms after the shared SR time. */
            check_equal(capture.count, 1);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 1,
                audio, sizeof(audio)), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                wrapped, sizeof(wrapped)), TURBO_MEDIA_OK);
            check_equal(capture.count, 3);
            check_equal(capture.track_id[0], 0);
            check_equal(capture.track_id[1], 1);
            check_equal(capture.track_id[2], 0);
            check_equal(capture.first_byte[0], 0x80);
            check_equal(capture.pts[0], INT64_C(4294967280));
            check_equal(capture.dts[0], INT64_C(4294967280));
            check_equal(capture.pts[1], 48000);
            check_equal(capture.dts[1], 48000);
            check_equal(capture.pts[2], 16);
            check_equal(capture.dts[2], 16);
            check_equal(capture.has_sender_ntp[1], 1);
            check_equal(capture.has_sender_ntp[2], 1);
            check_equal(capture.sender_ntp[1], after_20ms);
            check_equal(capture.sender_ntp[2], after_20ms);
            check_true(capture.is_keyframe[0]);
            check_equal(capture.is_keyframe[1], 0);
            check_equal(capture.is_keyframe[2], 0);

            /* Old, zero-clock and unrelated-SSRC reports cannot replace the
             * current anchor. The reordered packet is 100 ms before the SR. */
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x01020304), anchor - (UINT64_C(1) << 32), 0u), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x01020304), 0u, 0u), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x09020304), anchor + (UINT64_C(1) << 32), 0u), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                late, sizeof(late)), TURBO_MEDIA_OK);
            check_equal(capture.has_sender_ntp[3], 1);
            check_equal(capture.sender_ntp[3], anchor - UINT64_C(429496729));
            /* The new primary SSRC starts unanchored until its own SR. */
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                switched, sizeof(switched)), TURBO_MEDIA_OK);
            check_equal(capture.has_sender_ntp[4], 0);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x01020304), anchor + (UINT64_C(2) << 32), 0u), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_sender_report(recorder, 0,
                UINT32_C(0x09020304), anchor, 32u), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                switched_next, sizeof(switched_next)), TURBO_MEDIA_OK);
            check_equal(capture.has_sender_ntp[5], 1);
            check_equal(capture.sender_ntp[5], after_20ms);
            check_equal(capture.count, 6);

            /* Even the identical key and SSRC in a new generation have no
             * sender-clock state until a new report has been admitted. */
            const uint32_t old_generation = description.generation;
            turbo_media_server_protocol_session_close(player);
            turbo_media_server_protocol_session_close(recorder);
            recorder = NULL;
            player = NULL;
            check_equal(turbo_media_server_rtsp_open_record_tracks(runtime, NULL,
                "rtsp://127.0.0.1/live/cam", tracks, 2, &recorder), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 2,
                &description), TURBO_MEDIA_OK);
            check_not_equal(description.generation, old_generation);
            check_equal(turbo_media_server_rtsp_open_play(runtime, NULL, "/live/cam",
                description.generation, &endpoint, 0, &player), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_protocol_session_publish_rtp(recorder, 0,
                switched_next, sizeof(switched_next)), TURBO_MEDIA_OK);
            check_equal(capture.count, 7);
            check_equal(capture.has_sender_ntp[6], 0);
            turbo_media_server_stats_t stats;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.frames_published, 7u);
            check_equal(stats.sources_removed, 1u);
            check_equal(stats.subscriptions_failed, 0u);
            turbo_media_server_protocol_session_close(player);
            turbo_media_server_protocol_session_close(recorder);
            turbo_media_server_runtime_destroy(runtime);
        }
    }
}
