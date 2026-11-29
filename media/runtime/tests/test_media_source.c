#include "turbo_media_source.h"
#include <tinytest.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define REGISTRY_STRESS_SOURCE_COUNT 128

typedef struct {
    int count;
    int failures;
    int ended;
    int error;
    uint8_t first_byte[8];
    int keyframe[8];
    int64_t pts[8];
} frame_capture_t;

static turbo_media_source_config_t small_source_config(void) {
    turbo_media_source_config_t config;
    memset(&config, 0, sizeof(config));
    config.max_tracks = 4;
    config.max_subscribers = 4;
    config.gop_capacity = 4;
    return config;
}

static turbo_media_track_info_t video_track(void) {
    turbo_media_track_info_t track;
    memset(&track, 0, sizeof(track));
    track.track_id = -1;
    track.type = TURBO_MEDIA_TRACK_VIDEO;
    strcpy(track.codec_name, "h264");
    track.payload_type = 96;
    track.clock_rate = 90000;
    track.width = 1920;
    track.height = 1080;
    track.framerate = 30;
    return track;
}

static turbo_media_track_info_t audio_track(void) {
    turbo_media_track_info_t track;
    memset(&track, 0, sizeof(track));
    track.track_id = -1;
    track.type = TURBO_MEDIA_TRACK_AUDIO;
    strcpy(track.codec_name, "pcmu");
    track.payload_type = 0;
    track.clock_rate = 8000;
    track.sample_rate = 8000;
    track.channels = 1;
    return track;
}

static turbo_media_frame_t media_frame(int track_id,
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
    frame.duration = 33;
    frame.is_keyframe = is_keyframe;
    return frame;
}

static int capture_frame_cb(const turbo_media_frame_t *frame,
                            void *user_data) {
    frame_capture_t *capture = (frame_capture_t *)user_data;

    if (capture->count >= 8) return TURBO_MEDIA_ERR_FULL;

    capture->first_byte[capture->count] = frame->size > 0 ? frame->data[0] : 0;
    capture->keyframe[capture->count] = frame->is_keyframe;
    capture->pts[capture->count] = frame->pts;
    capture->count++;
    return TURBO_MEDIA_OK;
}

static int failing_frame_cb(const turbo_media_frame_t *frame,
                            void *user_data) {
    (void)frame;
    frame_capture_t *capture = user_data;
    ++capture->count;
    return -77;
}

static void capture_terminal(int status, void *context) {
    frame_capture_t *capture = context;
    if (status == TURBO_MEDIA_OK) ++capture->ended;
    else ++capture->failures;
    capture->error = status;
}

suite("turbo_media_source") {
    group("source identity and tracks") {
        it("creates a typed stream key and rejects invalid identity") {
            turbo_media_source_key_t key;
            char too_long[TURBO_MEDIA_MAX_STREAM_LEN + 1];
            memset(too_long, 'x', sizeof(too_long));
            too_long[sizeof(too_long) - 1] = '\0';

            check_equal(turbo_media_source_key_init(&key, "default", "live", "camera"), TURBO_MEDIA_OK);
            check_equal(key.vhost, "default");
            check_equal(key.app, "live");
            check_equal(key.stream, "camera");
            check_equal(turbo_media_source_key_init(&key, "default", "live", too_long),
                         TURBO_MEDIA_ERR_INVALID);
        }

        it("owns track metadata and extradata") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_track_info_t track = video_track();
            turbo_media_track_info_t copied;
            uint8_t extradata[] = {0x01, 0x64, 0x00, 0x1f};
            int track_id = -1;

            check_equal(turbo_media_source_key_init(&key, "default", "live", "camera"), TURBO_MEDIA_OK);
            turbo_media_source_t *source = turbo_media_source_create(&key, &config);
            check_not_null(source);

            track.extradata = extradata;
            track.extradata_size = sizeof(extradata);
            check_equal(turbo_media_source_add_track(source, &track, &track_id), TURBO_MEDIA_OK);
            check_equal(track_id, 0);
            check_equal(turbo_media_source_track_count(source), 1);

            extradata[1] = 0xff;
            memset(&copied, 0, sizeof(copied));
            check_equal(turbo_media_source_get_track(source, track_id, &copied), TURBO_MEDIA_OK);
            check_equal(copied.codec_name, "h264");
            check_equal(copied.type, TURBO_MEDIA_TRACK_VIDEO);
            check_equal(copied.extradata_size, 4);
            check(copied.extradata != extradata);
            check_equal(copied.extradata[1], 0x64);

            turbo_media_source_destroy(source);
        }
    }

    group("publish and subscribe") {
        it("fanouts published frames through the source") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_track_info_t track = audio_track();
            turbo_media_source_stats_t stats;
            frame_capture_t capture;
            uint64_t subscription_id = 0;
            int track_id = -1;
            uint8_t data[] = {0xaa, 0xbb, 0xcc};
            turbo_media_frame_t frame;

            memset(&capture, 0, sizeof(capture));
            check_equal(turbo_media_source_key_init(&key, "default", "live", "audio"), TURBO_MEDIA_OK);
            turbo_media_source_t *source = turbo_media_source_create(&key, &config);
            check_not_null(source);

            check_equal(turbo_media_source_add_track(source, &track, &track_id), TURBO_MEDIA_OK);
            const turbo_media_delivery_endpoint_t endpoint = {
                capture_frame_cb, capture_terminal, &capture
            };
            check_equal(turbo_media_source_subscribe(source, &endpoint, 0,
                                                    &subscription_id), TURBO_MEDIA_OK);
            frame = media_frame(track_id, data, sizeof(data), 10, 0);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);

            check_equal(capture.count, 1);
            check_equal(capture.first_byte[0], 0xaa);
            check_equal(turbo_media_source_state(source), TURBO_MEDIA_SOURCE_PUBLISHING);

            check_equal(turbo_media_source_get_stats(source, &stats), TURBO_MEDIA_OK);
            check_equal(stats.frames_published, 1);
            check_equal(stats.bytes_published, sizeof(data));
            check_equal(stats.frames_delivered, 1);
            check_equal(stats.subscriber_count, 1);

            check_equal(turbo_media_source_unsubscribe(source, subscription_id), TURBO_MEDIA_OK);
            check_equal(turbo_media_source_get_stats(source, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriber_count, 0);

            turbo_media_source_destroy(source);
        }

        it("retires a failing live endpoint without skipping later subscribers") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_track_info_t track = audio_track();
            int track_id = -1;
            frame_capture_t captures[3] = {0};
            uint64_t ids[3] = {0};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "isolated"), TURBO_MEDIA_OK);
            turbo_media_source_t *source = turbo_media_source_create(&key, &config);
            check_not_null(source);
            check_equal(turbo_media_source_add_track(source, &track, &track_id), TURBO_MEDIA_OK);
            for (size_t i = 0; i < 3; ++i) {
                const turbo_media_delivery_endpoint_t endpoint = {
                    i == 1 ? failing_frame_cb : capture_frame_cb, capture_terminal, &captures[i]
                };
                check_equal(turbo_media_source_subscribe(source, &endpoint, 0, &ids[i]), TURBO_MEDIA_OK);
            }
            const uint8_t data[] = {0x45};
            turbo_media_frame_t frame = media_frame(track_id, data, sizeof(data), 10, 0);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);
            frame.pts = 20;
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);
            check_equal(captures[0].count, 2);
            check_equal(captures[2].count, 2);
            check_equal(captures[0].pts[1], 20);
            check_equal(captures[2].pts[1], 20);
            check_equal(captures[1].count, 1);
            check_equal(captures[1].failures, 1);
            check_equal(captures[1].error, -77);
            check_equal(captures[0].failures, 0);
            check_equal(captures[2].failures, 0);
            turbo_media_source_stats_t stats;
            check_equal(turbo_media_source_get_stats(source, &stats), TURBO_MEDIA_OK);
            check_equal(stats.frames_published, 2u);
            check_equal(stats.frames_delivered, 4u);
            check_equal(stats.subscriptions_failed, 1u);
            check_equal(stats.subscriber_count, 2u);
            check_equal(turbo_media_source_unsubscribe(source, ids[1]), TURBO_MEDIA_ERR_NOT_FOUND);
            check_equal(turbo_media_source_unsubscribe(source, ids[0]), TURBO_MEDIA_OK);
            /* Explicit unsubscribe is silent, failure is never notified
             * twice, and the remaining live endpoint receives source end. */
            turbo_media_source_destroy(source);
            check_equal(captures[0].ended, 0);
            check_equal(captures[1].ended, 0);
            check_equal(captures[1].failures, 1);
            check_equal(captures[2].ended, 1);
            check_equal(captures[2].failures, 0);
            check_equal(captures[2].error, TURBO_MEDIA_OK);
        }

        it("replays cached GOP from the latest video keyframe") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_track_info_t track = video_track();
            frame_capture_t replay;
            int track_id = -1;
            uint8_t prekey[] = {0x10};
            uint8_t keyframe[] = {0x20};
            uint8_t delta[] = {0x30};
            turbo_media_frame_t frame;

            memset(&replay, 0, sizeof(replay));
            check_equal(turbo_media_source_key_init(&key, "default", "live", "video"), TURBO_MEDIA_OK);
            turbo_media_source_t *source = turbo_media_source_create(&key, &config);
            check_not_null(source);

            check_equal(turbo_media_source_add_track(source, &track, &track_id), TURBO_MEDIA_OK);
            frame = media_frame(track_id, prekey, sizeof(prekey), 10, 0);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);
            frame = media_frame(track_id, keyframe, sizeof(keyframe), 20, 1);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);
            frame = media_frame(track_id, delta, sizeof(delta), 30, 0);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);

            const turbo_media_delivery_endpoint_t endpoint = {
                capture_frame_cb, capture_terminal, &replay
            };
            check_equal(turbo_media_source_subscribe(source, &endpoint, 1, NULL), TURBO_MEDIA_OK);
            check_equal(replay.count, 2);
            check_equal(replay.first_byte[0], 0x20);
            check_equal(replay.keyframe[0], 1);
            check_equal(replay.first_byte[1], 0x30);
            check_equal(replay.pts[1], 30);

            turbo_media_source_destroy(source);
            check_equal(replay.ended, 1);
            check_equal(replay.failures, 0);
        }

        it("does not leave a subscriber when cached replay fails") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_track_info_t track = audio_track();
            turbo_media_source_stats_t stats;
            int track_id = -1;
            uint8_t data[] = {0x44};
            turbo_media_frame_t frame;

            check_equal(turbo_media_source_key_init(&key, "default", "live", "fail"), TURBO_MEDIA_OK);
            turbo_media_source_t *source = turbo_media_source_create(&key, &config);
            check_not_null(source);

            check_equal(turbo_media_source_add_track(source, &track, &track_id), TURBO_MEDIA_OK);
            frame = media_frame(track_id, data, sizeof(data), 1, 0);
            check_equal(turbo_media_source_publish(source, &frame), TURBO_MEDIA_OK);
            frame_capture_t rejected = {0};
            uint64_t subscription = 0;
            const turbo_media_delivery_endpoint_t endpoint = {
                failing_frame_cb, capture_terminal, &rejected
            };
            check_equal(turbo_media_source_subscribe(source, &endpoint, 1, &subscription), -77);
            check_equal(subscription, 0u);
            check_equal(rejected.count, 1);
            check_equal(rejected.failures, 0); /* Open failed, never admitted. */

            check_equal(turbo_media_source_get_stats(source, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriber_count, 0);

            turbo_media_source_destroy(source);
            check_equal(rejected.ended, 0);
            check_equal(rejected.failures, 0);
        }
    }

    group("registry") {
        it("keeps one source per stream key") {
            turbo_media_source_key_t key;
            turbo_media_source_config_t config = small_source_config();
            turbo_media_source_t *first = NULL;
            turbo_media_source_t *second = NULL;

            check_equal(turbo_media_source_key_init(&key, "default", "live", "camera"), TURBO_MEDIA_OK);
            turbo_media_registry_t *registry = turbo_media_registry_create(2);
            check_not_null(registry);

            first = turbo_media_source_create(&key, &config);
            second = turbo_media_source_create(&key, &config);
            check_not_null(first);
            check_not_null(second);
            check_equal(turbo_media_registry_insert(registry, first), TURBO_MEDIA_OK);
            check_equal(turbo_media_registry_insert(registry, second), TURBO_MEDIA_ERR_EXISTS);
            turbo_media_source_destroy(second);
            check_equal(turbo_media_registry_count(registry), 1);
            check_equal((const void *)turbo_media_registry_find(registry, &key),
                        (const void *)first);

            check_equal(turbo_media_registry_remove(registry, &key), TURBO_MEDIA_OK);
            check_equal(turbo_media_registry_count(registry), 0);
            check_null(turbo_media_registry_find(registry, &key));

            turbo_media_registry_destroy(registry);
        }

        it("indexes many stream keys and preserves removal semantics") {
            turbo_media_source_config_t config = small_source_config();
            turbo_media_source_key_t keys[REGISTRY_STRESS_SOURCE_COUNT];
            turbo_media_source_t *sources[REGISTRY_STRESS_SOURCE_COUNT];
            turbo_media_registry_t *registry =
                turbo_media_registry_create(REGISTRY_STRESS_SOURCE_COUNT);
            size_t i;

            check_not_null(registry);
            memset(sources, 0, sizeof(sources));

            for (i = 0; i < REGISTRY_STRESS_SOURCE_COUNT; ++i) {
                char stream[TURBO_MEDIA_MAX_STREAM_LEN];
                snprintf(stream, sizeof(stream), "camera-%zu", i);
                check_equal(turbo_media_source_key_init(&keys[i], "default", "live", stream), TURBO_MEDIA_OK);
                sources[i] = turbo_media_source_create(&keys[i], &config);
                check_not_null(sources[i]);
                check_equal(turbo_media_registry_insert(registry, sources[i]), TURBO_MEDIA_OK);
            }

            check_equal(turbo_media_registry_count(registry),
                          REGISTRY_STRESS_SOURCE_COUNT);
            for (i = 0; i < REGISTRY_STRESS_SOURCE_COUNT; ++i) {
                check_equal((const void *)turbo_media_registry_find(registry, &keys[i]),
                            (const void *)sources[i]);
            }

            for (i = 0; i < REGISTRY_STRESS_SOURCE_COUNT; i += 2) {
                check_equal(turbo_media_registry_remove(registry, &keys[i]), TURBO_MEDIA_OK);
                check_null(turbo_media_registry_find(registry, &keys[i]));
            }

            check_equal(turbo_media_registry_count(registry),
                          REGISTRY_STRESS_SOURCE_COUNT / 2);
            for (i = 1; i < REGISTRY_STRESS_SOURCE_COUNT; i += 2) {
                check_equal((const void *)turbo_media_registry_find(registry, &keys[i]),
                            (const void *)sources[i]);
            }

            turbo_media_registry_destroy(registry);
        }
    }
}
