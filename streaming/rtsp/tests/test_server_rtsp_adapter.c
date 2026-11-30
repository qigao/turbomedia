#include "turbo_media_server.h"
#include "core/uuid.h"
#include "turbo_rtsp_parser.h"
#include "turbo_rtsp_rtp.h"
#include <turbo_rtcp_cname.h>
#include <core/clock.h>
#include <memory/buffer.h>
#include <stdio.h>
#include <threads/threads.h>
#include <tinytest.h>

#include <stdint.h>
#include <string.h>

enum {
    RTSP_ADAPTER_LIFECYCLE_PORT = 20610,
    RTSP_ADAPTER_E2E_PORT = 20611,
    RTSP_ADAPTER_OWNER_A_PORT = 20613,
    RTSP_ADAPTER_OWNER_B_PORT = 20614,
    RTSP_ADAPTER_LIVE_PRESSURE_PORT = 20622,
    RTSP_ADAPTER_TIMEOUT_MS = 3000,
    RTSP_ADAPTER_WAIT_ATTEMPTS = 1000
};

#define RTSP_ADAPTER_E2E_URI "rtsp://127.0.0.1:20611/live/cam"
#define RTSP_ADAPTER_SESSION_PREFIX "adapter-e2e"
#define RTSP_OWNER_A_PUBLISH "rtsp://127.0.0.1:20613/live/a"
#define RTSP_OWNER_B_PUBLISH "rtsp://127.0.0.1:20614/live/b"
#define RTSP_OWNER_A_PLAY_B "rtsp://127.0.0.1:20613/live/b"
#define RTSP_OWNER_B_PLAY_A "rtsp://127.0.0.1:20614/live/a"

static turbo_media_server_config_t adapter_server_config(void) {
    turbo_media_server_config_t config;
    memset(&config, 0, sizeof(config));
    config.max_sources = 4;
    config.command_capacity = 32;
    config.max_frame_bytes = 1024u * 1024u;
    config.source_config.max_tracks = 8;
    config.source_config.max_subscribers = 4;
    config.source_config.gop_capacity = 4;
    return config;
}

static turbo_rtsp_server_config_t adapter_rtsp_config(int port) {
    turbo_rtsp_server_config_t config;
    memset(&config, 0, sizeof(config));
    config.bind_host = "127.0.0.1";
    config.port = port;
    config.client_timeout_ms = RTSP_ADAPTER_TIMEOUT_MS;
    config.connection_capacity = 8u;
    config.send_queue_capacity = 32u;
    config.send_queue_bytes = 512u * 1024u;
    return config;
}

static turbo_media_rtsp_server_adapter_config_t adapter_config(const char *session_id) {
    turbo_media_rtsp_server_adapter_config_t config;
    memset(&config, 0, sizeof(config));
    config.vhost = "default";
    config.session_id = session_id;
    config.replay_cached = 0;
    return config;
}

static turbo_rtsp_client_t *adapter_client_connect(int port) {
    turbo_rtsp_client_config_t config;
    turbo_rtsp_client_t *client;
    memset(&config, 0, sizeof(config));
    config.host = "127.0.0.1";
    config.port = port;
    config.timeout_ms = RTSP_ADAPTER_TIMEOUT_MS;
    config.control_transport = TURBO_RTSP_CONTROL_TRANSPORT_TCP;
    client = turbo_rtsp_client_create(&config);
    if (!client || turbo_rtsp_client_connect(client) != 0) {
        turbo_rtsp_client_destroy(client);
        return NULL;
    }
    return client;
}

static int adapter_session_has_uuid_suffix(
    const turbo_rtsp_session_header_t *session,
    const char *prefix) {
    uuid_t uuid;
    const size_t prefix_len = prefix ? strlen(prefix) : 0u;
    if (!session || !prefix || strncmp(session->id, prefix, prefix_len) != 0 ||
        session->id[prefix_len] != '-') {
        return 0;
    }
    return uuid_parse_text(session->id + prefix_len + 1u, uuid) == SALTS_OK;
}

static int adapter_wait_for_frames(
    turbo_media_server_runtime_t *runtime,
    uint64_t expected,
    turbo_media_server_stats_t *stats) {
    int attempts;
    for (attempts = 0; attempts < RTSP_ADAPTER_WAIT_ATTEMPTS; ++attempts) {
        if (turbo_media_server_runtime_get_stats(runtime, stats) == TURBO_MEDIA_OK &&
            stats->frames_published >= expected) {
            return 0;
        }
        sleep_ms(1u);
    }
    return -1;
}

/* These clients run the actual RTSP protocol over TCP. The controller
 * owns each client for its entire lifetime; the two independent listener
 * workers are the concurrent network owners submitting Runtime commands. */
static turbo_rtsp_client_t *adapter_open_recorder(int port, const char *uri,
                                                const char *control_uri) {
    static const char sdp[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=owner\r\nt=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n";
    const turbo_rtsp_push_announce_t announce = {
        .uri = uri, .sdp = sdp, .sdp_len = sizeof(sdp) - 1u
    };
    const turbo_rtsp_push_track_t track = {
        .control_uri = control_uri, .rtp_channel = 0u, .rtcp_channel = 1u
    };
    turbo_rtsp_client_t *client = adapter_client_connect(port);
    if (!client) return NULL;
    if (turbo_rtsp_client_announce(client, &announce) != 0 ||
        turbo_rtsp_client_setup_interleaved(client, &track) != 0 ||
        turbo_rtsp_client_record(client) != 0) {
        turbo_rtsp_client_destroy(client);
        return NULL;
    }
    return client;
}

static turbo_rtsp_client_t *adapter_prepare_player(int port, const char *uri) {
    turbo_rtsp_client_t *client = adapter_client_connect(port);
    if (!client) return NULL;
    if (turbo_rtsp_client_describe(client, uri) != 0 ||
        turbo_rtsp_client_get_media_track_count(client) != 1u ||
        turbo_rtsp_client_setup_play_interleaved_track_index(client, 0u, 6u, 7u) != 0) {
        turbo_rtsp_client_destroy(client);
        return NULL;
    }
    return client;
}

static int adapter_receive_packet(turbo_rtsp_client_t *player, uint8_t expected_channel,
                                  const uint8_t *bytes, size_t size) {
    uint8_t channel;
    uint8_t received[64];
    size_t length;
    const int rc = turbo_rtsp_client_recv_interleaved_frame(
        player, &channel, received, sizeof(received), &length);
    if (rc != 0) return rc;
    return channel == expected_channel && length == size && memcmp(received, bytes, size) == 0
        ? 0 : -1;
}

/* Parse the actual RTCP record and require a compound SR + SDES for the
 * exact forwarded RTP SSRC, counts, and subscription-wide CNAME. */
static int adapter_receive_sender_report(turbo_rtsp_client_t *player,
    uint8_t expected_channel, const turbo_rtsp_rtcp_sender_info_t *expected,
    const char *expected_cname) {
    uint8_t channel, bytes[128];
    size_t length, count, consumed, blocks, cname_len;
    uint32_t cname_ssrc;
    const char *cname;
    turbo_rtsp_rtcp_header_t header;
    turbo_rtsp_rtcp_sender_info_t actual;
    if (turbo_rtsp_client_recv_interleaved_frame(player, &channel, bytes, sizeof(bytes), &length) != 0 ||
        channel != expected_channel ||
        turbo_rtsp_rtcp_validate_compound(bytes, length, &count) != 0 || count != 2u ||
        turbo_rtsp_rtcp_next_packet(bytes, length, &header, &consumed) != 0 ||
        turbo_rtsp_rtcp_parse_sender_report(bytes, consumed, &actual, NULL, 0, &blocks) != 0 ||
        blocks != 0u ||
        actual.ssrc != expected->ssrc || actual.ntp_timestamp != expected->ntp_timestamp ||
        actual.rtp_timestamp != expected->rtp_timestamp || actual.packet_count != expected->packet_count ||
        actual.octet_count != expected->octet_count ||
        rtcp_sdes_find_cname(bytes + consumed, length - consumed,
            NULL, &cname_ssrc, &cname, &cname_len) != 0 ||
        cname_ssrc != expected->ssrc || cname_len != strlen(expected_cname) ||
        memcmp(cname, expected_cname, cname_len) != 0)
        return -1;
    return 0;
}

typedef struct {
    unsigned count;
    size_t size;
    uint8_t last;
    int64_t pts, dts;
    uint64_t sender_ntp;
    int has_sender_ntp;
    int track_id, is_keyframe;
    int error;
} adapter_delivery_capture_t;

static int adapter_capture_delivery(const turbo_media_frame_t *frame, void *context) {
    adapter_delivery_capture_t *capture = context;
    ++capture->count;
    capture->size = frame->size;
    capture->last = frame->data[frame->size - 1u];
    capture->pts = frame->pts;
    capture->dts = frame->dts;
    capture->sender_ntp = frame->sender_ntp;
    capture->has_sender_ntp = frame->has_sender_ntp;
    capture->track_id = frame->track_id;
    capture->is_keyframe = frame->is_keyframe;
    return TURBO_MEDIA_OK;
}

static void adapter_capture_terminal(int error, void *context) {
    adapter_delivery_capture_t *capture = context;
    capture->error = error;
}

/* This peer performs real RTSP control exchanges through CNet, then
 * issues no receive demand at all while the media source publishes. */
typedef struct {
    cnet_connection handle;
    unsigned connected, terminal, received, invalid;
    size_t used;
    char reply[4096];
} adapter_stalled_peer_t;

static void adapter_stalled_state(void *user, cnet_connection handle,
                                  cnet_connection_state state, const cnet_error *error) {
    adapter_stalled_peer_t *peer = user;
    (void)error;
    if (handle.slot != peer->handle.slot || handle.generation != peer->handle.generation) {
        ++peer->invalid;
        return;
    }
    if (state == CNET_CONNECTION_CONNECTED) ++peer->connected;
    else if (state == CNET_CONNECTION_CLOSED || state == CNET_CONNECTION_FAILED) ++peer->terminal;
}

static void adapter_stalled_receive(void *user, cnet_connection handle,
                                    const cnet_receive_view *view) {
    adapter_stalled_peer_t *peer = user;
    if (handle.slot != peer->handle.slot || handle.generation != peer->handle.generation ||
        !view || !view->data || view->size > sizeof(peer->reply) - peer->used) {
        ++peer->invalid;
        return;
    }
    memcpy(peer->reply + peer->used, view->data, view->size);
    peer->used += view->size;
    ++peer->received;
}

static int adapter_stalled_connect(cnet_client *client, adapter_stalled_peer_t *peer) {
    cnet_client_config config = {0};
#if defined(_WIN32)
    config.backend = NATIVE_IO_BACKEND_IOCP;
#elif defined(__linux__)
    config.backend = NATIVE_IO_BACKEND_EPOLL;
#else
    config.backend = NATIVE_IO_BACKEND_KQUEUE;
#endif
    config.connection_capacity = 1u;
    config.command_capacity = 16u;
    config.request_capacity = 8u;
    config.completion_batch_capacity = 8u;
    config.event_capacity = 16u;
    config.max_send_bytes = 4096u;
    config.receive_buffer_bytes = 4096u;
    config.connect_timeout_ms = RTSP_ADAPTER_TIMEOUT_MS;
    config.read_timeout_ms = RTSP_ADAPTER_TIMEOUT_MS;
    config.write_timeout_ms = RTSP_ADAPTER_TIMEOUT_MS;
    cnet_stream_socket_options socket_options = CNET_STREAM_SOCKET_OPTIONS_INIT;
    socket_options.receive_buffer_bytes = 4096u;
    const cnet_connect_options options = {
        .uri = "tcp://127.0.0.1:20622",
        .observer = {.on_state = adapter_stalled_state, .on_receive = adapter_stalled_receive,
                     .user = peer}
    };
    if (cnet_client_init(client, &config) != SALTS_OK ||
        cnet_client_set_stream_socket_options(client, &socket_options) != SALTS_OK ||
        cnet_connect(client, &options, &peer->handle) != SALTS_OK) return -1;
    const uint64_t start = monotonic_ms();
    while (!peer->connected && !peer->terminal && !peer->invalid &&
           monotonic_ms() - start < RTSP_ADAPTER_TIMEOUT_MS) {
        size_t events = 0;
        if (cnet_client_poll(client, 10u, &events) != SALTS_OK) return -1;
    }
    return peer->connected == 1u && !peer->terminal && !peer->invalid ? 0 : -1;
}

/* One complete RTSP response per control transaction. Receive demand is
 * explicitly replenished only for a partial response, never after PLAY. */
static int adapter_stalled_request(cnet_client *client, adapter_stalled_peer_t *peer,
                                   const char *request, char *session_id) {
    peer->used = 0u;
    const size_t length = strlen(request);
    mem_buffer_t *buffer = mem_get_buffer(mem_global(), length);
    if (!buffer) return -1;
    memcpy(mem_buffer_data(buffer), request, length);
    mem_set_used(buffer, length);
    const int send_status = cnet_send_buffer(client, peer->handle, buffer);
    mem_buffer_release(buffer);
    if (send_status != SALTS_OK) return -1;
    const uint64_t start = monotonic_ms();
    while (!peer->terminal && !peer->invalid &&
           monotonic_ms() - start < RTSP_ADAPTER_TIMEOUT_MS) {
        const unsigned previous = peer->received;
        if (cnet_receive(client, peer->handle, 1u) != SALTS_OK) return -1;
        while (peer->received == previous && !peer->terminal && !peer->invalid &&
               monotonic_ms() - start < RTSP_ADAPTER_TIMEOUT_MS) {
            size_t events = 0;
            if (cnet_client_poll(client, 10u, &events) != SALTS_OK) return -1;
        }
        if (peer->received == previous || peer->invalid || peer->terminal) return -1;
        turbo_rtsp_response_view_t response;
        size_t consumed = 0u;
        const int parsed = turbo_rtsp_parse_response(peer->reply, peer->used, &consumed, &response);
        if (parsed == TURBO_RTSP_PARSE_PARTIAL) continue;
        if (parsed != TURBO_RTSP_PARSE_OK || consumed != peer->used || response.status_code != 200)
            return -1;
        if (session_id) {
            const turbo_rtsp_header_view_t *header = turbo_rtsp_response_find_header(&response, "Session");
            if (!header) return -1;
            const char *end = memchr(header->value, ';', header->value_len);
            const size_t size = end ? (size_t)(end - header->value) : header->value_len;
            if (!size || size >= TURBO_RTSP_MAX_HEADER_VALUE_LEN) return -1;
            memcpy(session_id, header->value, size);
            session_id[size] = '\0';
        }
        return 0;
    }
    return -1;
}

static int adapter_stalled_play(cnet_client *client, adapter_stalled_peer_t *peer) {
    static const char describe[] =
        "DESCRIBE rtsp://127.0.0.1:20622/live/pressure RTSP/1.0\r\n"
        "CSeq: 1\r\nAccept: application/sdp\r\n\r\n";
    static const char setup[] =
        "SETUP rtsp://127.0.0.1:20622/live/pressure/trackID=0 RTSP/1.0\r\n"
        "CSeq: 2\r\nTransport: RTP/AVP/TCP;unicast;interleaved=6-7\r\n\r\n";
    char session_id[TURBO_RTSP_MAX_HEADER_VALUE_LEN], play[1024];
    if (adapter_stalled_connect(client, peer) != 0 ||
        adapter_stalled_request(client, peer, describe, NULL) != 0 ||
        adapter_stalled_request(client, peer, setup, session_id) != 0) return -1;
    const int n = snprintf(play, sizeof(play),
        "PLAY rtsp://127.0.0.1:20622/live/pressure RTSP/1.0\r\n"
        "CSeq: 3\r\nSession: %s\r\nRange: npt=0-\r\n\r\n", session_id);
    return n > 0 && (size_t)n < sizeof(play) ?
        adapter_stalled_request(client, peer, play, NULL) : -1;
}

suite("turbo_media_server_rtsp_adapter") {
    group("lifecycle") {
        it("creates, starts, and idempotently stops the Salts RTSP adapter") {
            turbo_media_server_config_t server_config = adapter_server_config();
            turbo_rtsp_server_config_t rtsp_config =
                adapter_rtsp_config(RTSP_ADAPTER_LIFECYCLE_PORT);
            turbo_media_rtsp_server_adapter_config_t bridge_config =
                adapter_config("adapter-test");
            turbo_media_server_runtime_t *runtime =
                turbo_media_server_runtime_create(&server_config);
            turbo_media_rtsp_server_adapter_t *adapter;

            check_not_null(runtime);
            adapter = turbo_media_server_rtsp_adapter_create(
                runtime, &rtsp_config, &bridge_config);
            check_not_null(adapter);
            check_not_null(turbo_media_server_rtsp_adapter_rtsp_server(adapter));
            check_equal(turbo_media_server_rtsp_adapter_start(adapter), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_rtsp_adapter_stop(adapter), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_rtsp_adapter_stop(adapter), TURBO_MEDIA_OK);

            turbo_media_server_rtsp_adapter_destroy(adapter);
            turbo_media_server_runtime_destroy(runtime);
        }
    }

    group("end-to-end") {
        it("relays exact dual-track RTP and rebuilds RTCP SR/SDES with a shared CNAME") {
            static const char sdp[] =
                "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=push\r\nt=0 0\r\n"
                "m=audio 0 RTP/AVP 111\r\na=rtpmap:111 opus/48000/2\r\n"
                "a=control:trackID=0\r\n"
                "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                "a=control:trackID=1\r\n";
            static const uint8_t video_first[] = {
                0x80, 0xe0, 0, 1, 0, 1, 0x58, 0x88, 1, 2, 3, 4, 0x65, 0x98};
            static const uint8_t expected_payload[] = {
                0x80, 0xe0, 0, 2, 0, 1, 0x5f, 0x90, 1, 2, 3, 4, 0x65, 0x99};
            static const uint8_t audio_first[] = {
                0x80, 0x6f, 0, 1, 0, 0, 0xb7, 0xc0, 5, 6, 7, 8, 0xf8, 0xff, 0xfe};
            /* Two padding bytes are not included in the SR octet count. */
            static const uint8_t audio_next[] = {
                0xa0, 0xef, 0, 2, 0, 0, 0xbb, 0x80, 5, 6, 7, 8, 0xf8, 0xff, 0xfe, 0, 2};
            /* SR (RTP 88200, NTP 0x1234567800000000) + SDES CNAME.
             * The subsequent RTP 90000 is exactly 20 ms later. */
            static const uint8_t sender_report[] = {
                0x80, 200, 0, 6, 1, 2, 3, 4,
                0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0,
                0, 1, 0x58, 0x88, 0, 0, 0, 1, 0, 0, 0, 2,
                0x81, 202, 0, 2, 1, 2, 3, 4, 1, 1, 'x', 0
            };
            static const uint8_t audio_report[] = {
                0x80, 200, 0, 6, 5, 6, 7, 8,
                0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0,
                0, 0, 0xb7, 0xc0, 0, 0, 0, 1, 0, 0, 0, 3,
                0x81, 202, 0, 2, 5, 6, 7, 8, 1, 1, 'x', 0
            };
            turbo_media_server_config_t server_config = adapter_server_config();
            turbo_rtsp_server_config_t rtsp_config =
                adapter_rtsp_config(RTSP_ADAPTER_E2E_PORT);
            turbo_media_rtsp_server_adapter_config_t bridge_config =
                adapter_config(RTSP_ADAPTER_SESSION_PREFIX);
            turbo_media_server_runtime_t *runtime =
                turbo_media_server_runtime_create(&server_config);
            turbo_media_rtsp_server_adapter_t *adapter;
            turbo_rtsp_client_t *publisher;
            turbo_rtsp_client_t *player;
            turbo_rtsp_push_announce_t announce;
            turbo_rtsp_push_track_t publish_track;
            turbo_rtsp_session_header_t publisher_session;
            turbo_rtsp_session_header_t player_session;
            turbo_media_server_stats_t stats;

            check_not_null(runtime);
            adapter = turbo_media_server_rtsp_adapter_create(
                runtime, &rtsp_config, &bridge_config);
            check_not_null(adapter);
            check_equal(turbo_media_server_rtsp_adapter_start(adapter), TURBO_MEDIA_OK);

            publisher = adapter_client_connect(RTSP_ADAPTER_E2E_PORT);
            check_not_null(publisher);
            memset(&announce, 0, sizeof(announce));
            announce.uri = RTSP_ADAPTER_E2E_URI;
            announce.sdp = sdp;
            announce.sdp_len = sizeof(sdp) - 1u;
            check_equal(turbo_rtsp_client_announce(publisher, &announce), 0);
            memset(&publish_track, 0, sizeof(publish_track));
            publish_track.control_uri = RTSP_ADAPTER_E2E_URI "/trackID=0";
            publish_track.rtp_channel = 0u;
            publish_track.rtcp_channel = 1u;
            check_equal(turbo_rtsp_client_setup_interleaved(publisher, &publish_track), 0);
            publish_track.control_uri = RTSP_ADAPTER_E2E_URI "/trackID=1";
            publish_track.rtp_channel = 2u;
            publish_track.rtcp_channel = 3u;
            check_equal(turbo_rtsp_client_setup_interleaved(publisher, &publish_track), 0);
            check_equal(turbo_rtsp_client_record(publisher), 0);
            check_equal(turbo_rtsp_client_get_session(publisher, &publisher_session), 0);

            player = adapter_client_connect(RTSP_ADAPTER_E2E_PORT);
            check_not_null(player);
            check_equal(turbo_rtsp_client_describe(player, RTSP_ADAPTER_E2E_URI), 0);
            check_equal(turbo_rtsp_client_get_media_track_count(player), 2u);
            check_equal(turbo_rtsp_client_setup_play_interleaved_track_index(
                            player, 0u, 4u, 5u), 0);
            check_equal(turbo_rtsp_client_setup_play_interleaved_track_index(
                            player, 1u, 6u, 7u), 0);
            check_equal(turbo_rtsp_client_play(player, "npt=0-"), 0);
            check_equal(turbo_rtsp_client_get_session(player, &player_session), 0);

            /* A second owner endpoint sees the same admitted RTP clock
             * metadata, not just the original wire bytes on the RTSP leg. */
            turbo_media_source_key_t key;
            turbo_media_track_metadata_t metadata[2];
            turbo_media_source_description_t description = {0};
            turbo_media_protocol_session_t *observer = NULL;
            adapter_delivery_capture_t capture = {0};
            check_equal(turbo_media_source_key_init(&key, "default", "live", "cam"), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 2u,
                &description), TURBO_MEDIA_OK);
            check_equal(metadata[0].clock_rate, 48000);
            check_equal(metadata[1].clock_rate, 90000);
            const turbo_media_protocol_session_config_t observe = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
                .key = key, .source_generation = description.generation,
                .delivery = {adapter_capture_delivery, adapter_capture_terminal, &capture}
            };
            check_equal(turbo_media_server_protocol_session_open(runtime, &observe, &observer), TURBO_MEDIA_OK);

            /* No valid source SR: only RTP, no invented wall-clock report. */
            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 0u, audio_first, sizeof(audio_first)), 0);
            check_equal(adapter_receive_packet(player, 4u, audio_first, sizeof(audio_first)), 0);
            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 2u, video_first, sizeof(video_first)), 0);
            check_equal(adapter_receive_packet(player, 6u, video_first, sizeof(video_first)), 0);

            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 1u, audio_report, sizeof(audio_report)), 0);
            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 3u, sender_report, sizeof(sender_report)), 0);
            const char *cname = player_session.id + strlen(RTSP_ADAPTER_SESSION_PREFIX) + 1u;
            const turbo_rtsp_rtcp_sender_info_t expected_audio = {
                .ssrc = UINT32_C(0x05060708), .ntp_timestamp = UINT64_C(0x12345678051eb851),
                .rtp_timestamp = 48000u, .packet_count = 2u, .octet_count = 6u
            };
            const turbo_rtsp_rtcp_sender_info_t expected_video = {
                .ssrc = UINT32_C(0x01020304), .ntp_timestamp = UINT64_C(0x12345678051eb851),
                .rtp_timestamp = 90000u, .packet_count = 2u, .octet_count = 4u
            };
            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 0u, audio_next, sizeof(audio_next)), 0);
            check_equal(adapter_receive_packet(player, 4u, audio_next, sizeof(audio_next)), 0);
            check_equal(adapter_receive_sender_report(player, 5u, &expected_audio, cname), 0);
            check_equal(turbo_rtsp_client_send_interleaved_frame(
                publisher, 2u, expected_payload, sizeof(expected_payload)), 0);
            check_equal(adapter_receive_packet(player, 6u, expected_payload, sizeof(expected_payload)), 0);
            check_equal(adapter_receive_sender_report(player, 7u, &expected_video, cname), 0);
            check_equal(adapter_wait_for_frames(runtime, 4u, &stats), 0);

            check_true(adapter_session_has_uuid_suffix(
                &publisher_session, RTSP_ADAPTER_SESSION_PREFIX));
            check_true(adapter_session_has_uuid_suffix(
                &player_session, RTSP_ADAPTER_SESSION_PREFIX));
            check_true(strcmp(publisher_session.id, player_session.id) != 0);
            check_equal(stats.source_count, 1u);
            check_equal(stats.frames_published, 4u);
            check_equal(stats.tracks_registered, 2u);
            check_equal(stats.subscriptions_created, 2u);
            turbo_media_server_protocol_session_close(observer);
            check_equal(capture.count, 4u);
            check_equal(capture.track_id, 1);
            check_equal(capture.pts, 90000);
            check_equal(capture.dts, 90000);
            check_equal(capture.has_sender_ntp, 1);
            check_equal(capture.sender_ntp, UINT64_C(0x12345678051eb851));
            check_true(capture.is_keyframe);
            check_equal(capture.error, TURBO_MEDIA_OK);

            check_equal(turbo_rtsp_client_teardown(player), 0);
            check_equal(turbo_rtsp_client_teardown(publisher), 0);
            turbo_rtsp_client_destroy(player);
            turbo_rtsp_client_destroy(publisher);
            /* Final exact counts are checked after the RTSP owner has joined.
             * The live frames poll above continues to exercise concurrent stats. */
            check_equal(turbo_media_server_rtsp_adapter_stop(adapter), TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.subscriptions_removed, 2u);
            check_equal(stats.sources_removed, 1u);

            turbo_media_server_rtsp_adapter_destroy(adapter);
            turbo_media_server_runtime_destroy(runtime);
        }
        it("aborts failed RTSP delivery and partial replay without losing healthy subscribers") {
            /* The source can admit a larger frame than the 16-bit RTSP
             * interleaved wire length. This is deterministic real adapter
             * rejection, not a fabricated server queue below its minimum. */
            static const uint8_t large[UINT16_MAX + 1u] = {
                0x80, 0xe0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0xa1, 0x65,
                [UINT16_MAX] = 0xa1
            };
            static const uint8_t small[] = {
                0x80, 0xe0, 0, 2, 0, 0, 0, 2, 0, 0, 0, 0xa1, 0x65, 0xa2
            };
            turbo_media_server_config_t config = adapter_server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_rtsp_server_config_t rtsp = adapter_rtsp_config(RTSP_ADAPTER_OWNER_A_PORT);
            rtsp.client_timeout_ms = 15000u;
            /* One native session slot: the next successful connection proves
             * actual retirement, not merely a rejected RTSP request. */
            rtsp.connection_capacity = 1u;
            turbo_media_rtsp_server_adapter_config_t bridge = adapter_config("isolation");
            bridge.replay_cached = 1;
            turbo_media_rtsp_server_adapter_t *server = NULL;
            turbo_rtsp_client_t *rejected = NULL, *healthy = NULL, *partial = NULL, *replacement = NULL;
            turbo_media_protocol_session_t *publisher = NULL, *observer = NULL;
            turbo_media_source_key_t key;
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t description = {0};
            turbo_media_server_stats_t stats = {0};
            adapter_delivery_capture_t capture = {0};
            const turbo_media_track_info_t track = {
                .track_id = 0, .type = TURBO_MEDIA_TRACK_VIDEO, .codec_name = "H264",
                .payload_type = 96, .clock_rate = 90000
            };
            check_not_null(runtime);
            if (!runtime) goto delivery_cleanup;
            check_equal(turbo_media_source_key_init(&key, "default", "live", "a"), TURBO_MEDIA_OK);
            const turbo_media_protocol_session_config_t publish = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
                .key = key, .tracks = &track, .track_count = 1
            };
            int rc = turbo_media_server_protocol_session_open(runtime, &publish, &publisher);
            check_equal(rc, TURBO_MEDIA_OK);
            if (rc) goto delivery_cleanup;
            server = turbo_media_server_rtsp_adapter_create(runtime, &rtsp, &bridge);
            check_not_null(server);
            if (!server) goto delivery_cleanup;
            rc = turbo_media_server_rtsp_adapter_start(server);
            check_equal(rc, TURBO_MEDIA_OK);
            if (rc) goto delivery_cleanup;
            rejected = adapter_prepare_player(RTSP_ADAPTER_OWNER_A_PORT, RTSP_OWNER_A_PUBLISH);
            check_not_null(rejected);
            if (!rejected) goto delivery_cleanup;
            rc = turbo_rtsp_client_play(rejected, "npt=0-");
            check_equal(rc, 0);
            if (rc) goto delivery_cleanup;
            check_equal(turbo_rtsp_client_get_parameter(rejected, NULL, NULL, 0), 0);
            check_equal(turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1, &description), TURBO_MEDIA_OK);
            const turbo_media_protocol_session_config_t observe = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
                .key = key, .source_generation = description.generation,
                .delivery = {adapter_capture_delivery, adapter_capture_terminal, &capture}
            };
            rc = turbo_media_server_protocol_session_open(runtime, &observe, &observer);
            check_equal(rc, TURBO_MEDIA_OK);
            if (rc) goto delivery_cleanup;
            turbo_media_frame_t frame = {.track_id = 0, .data = large, .size = sizeof(large)};
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(capture.count, 1u);
            check_equal(capture.size, sizeof(large));
            check_equal(capture.last, 0xa1);
            check_equal(capture.error, TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriptions_failed, 1u);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(stats.source_count, 1u);
            /* No historical GET_PARAMETER error response and no client-side
             * close to release the server's only slot. */
            uint8_t channel = 0, received[64];
            size_t received_size = 0;
            check_not_equal(turbo_rtsp_client_recv_interleaved_frame(
                rejected, &channel, received, sizeof(received), &received_size), 0);
            check_equal(turbo_rtsp_client_teardown(rejected), -1);
            healthy = adapter_prepare_player(RTSP_ADAPTER_OWNER_A_PORT, RTSP_OWNER_A_PUBLISH);
            check_not_null(healthy);
            if (!healthy) goto delivery_cleanup;
            rc = turbo_rtsp_client_play(healthy, "npt=0-");
            check_equal(rc, 0);
            if (rc) goto delivery_cleanup;
            frame.data = small;
            frame.size = sizeof(small);
            frame.is_keyframe = 1;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(adapter_receive_packet(healthy, 6u, small, sizeof(small)), 0);
            check_equal(capture.count, 2u);
            check_equal(capture.size, sizeof(small));
            check_equal(capture.last, 0xa2);
            check_equal(turbo_rtsp_client_teardown(healthy), 0);
            turbo_rtsp_client_destroy(healthy);
            healthy = NULL;

            /* Cache contains a representable keyframe followed by an
             * unrepresentable frame. PLAY admits the first record, then
             * fails before the subscription is created. Its owner is still
             * waiting for the Runtime open result, so nothing may drain. */
            frame.data = large;
            frame.size = sizeof(large);
            frame.is_keyframe = 0;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(capture.count, 3u);
            partial = adapter_prepare_player(RTSP_ADAPTER_OWNER_A_PORT, RTSP_OWNER_A_PUBLISH);
            check_not_null(partial);
            if (!partial) goto delivery_cleanup;
            check_equal(turbo_rtsp_client_play(partial, "npt=0-"), -1);
            check_not_equal(turbo_rtsp_client_recv_interleaved_frame(
                partial, &channel, received, sizeof(received), &received_size), 0);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.subscriptions_created, 3u);
            check_equal(stats.subscriptions_removed, 2u);
            check_equal(stats.subscriptions_failed, 1u);

            /* Replace the GOP, reuse the sole RTSP slot without destroying
             * the failed replay client, and receive only the fresh cache. */
            frame.data = small;
            frame.size = sizeof(small);
            frame.is_keyframe = 1;
            check_equal(turbo_media_server_protocol_session_publish(publisher, &frame), TURBO_MEDIA_OK);
            check_equal(capture.count, 4u);
            check_equal(capture.error, TURBO_MEDIA_OK);
            replacement = adapter_prepare_player(RTSP_ADAPTER_OWNER_A_PORT, RTSP_OWNER_A_PUBLISH);
            check_not_null(replacement);
            if (!replacement) goto delivery_cleanup;
            rc = turbo_rtsp_client_play(replacement, "npt=0-");
            check_equal(rc, 0);
            if (rc) goto delivery_cleanup;
            check_equal(adapter_receive_packet(replacement, 6u, small, sizeof(small)), 0);
            check_equal(turbo_rtsp_client_teardown(replacement), 0);
            turbo_media_server_protocol_session_close(observer);
            observer = NULL;
            turbo_media_server_protocol_session_close(publisher);
            publisher = NULL;
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.frames_published, 4u);
            check_equal(stats.subscriptions_created, 4u);
            check_equal(stats.subscriptions_removed, 4u);
            check_equal(stats.subscriptions_failed, 1u);
        delivery_cleanup:
            turbo_rtsp_client_destroy(replacement);
            turbo_rtsp_client_destroy(partial);
            turbo_rtsp_client_destroy(healthy);
            turbo_rtsp_client_destroy(rejected);
            turbo_media_server_rtsp_adapter_destroy(server);
            if (observer) turbo_media_server_protocol_session_close(observer);
            if (publisher) turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
        }

        it("isolates live RTSP TCP pressure from a healthy subscriber and publisher") {
            static const char uri[] = "rtsp://127.0.0.1:20622/live/pressure";
            turbo_media_server_config_t config = adapter_server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_rtsp_server_config_t rtsp = adapter_rtsp_config(RTSP_ADAPTER_LIVE_PRESSURE_PORT);
            rtsp.connection_capacity = 2u;
            rtsp.send_queue_capacity = 8u;
            rtsp.peer_send_queue_capacity = 3u;
            rtsp.peer_send_queue_bytes = 256u * 1024u;
            rtsp.client_timeout_ms = 60000u;
            const turbo_media_rtsp_server_adapter_config_t bridge = adapter_config("live-pressure");
            turbo_media_rtsp_server_adapter_t *server = NULL;
            turbo_media_protocol_session_t *publisher = NULL, *observer = NULL;
            turbo_rtsp_client_t *healthy = NULL;
            cnet_client slow = {0};
            adapter_stalled_peer_t peer = {0};
            adapter_delivery_capture_t capture = {0};
            turbo_media_source_key_t key;
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t original = {0}, after = {0};
            turbo_media_server_stats_t stats = {0};
            const turbo_media_track_info_t track = {
                .track_id = 0, .type = TURBO_MEDIA_TRACK_VIDEO, .codec_name = "H264",
                .payload_type = 96, .clock_rate = 90000
            };
            uint8_t payload[60000] = {0x80, 0xe0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0x65};
            uint8_t received[sizeof(payload)];
            uint64_t published = 0;
            int result = -1;
            if (!runtime ||
                turbo_media_source_key_init(&key, "default", "live", "pressure") != TURBO_MEDIA_OK)
                goto live_cleanup;
            const turbo_media_protocol_session_config_t publish = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER,
                .key = key, .tracks = &track, .track_count = 1u
            };
            if (turbo_media_server_protocol_session_open(runtime, &publish, &publisher) != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1u, &original) != TURBO_MEDIA_OK)
                goto live_cleanup;
            server = turbo_media_server_rtsp_adapter_create(runtime, &rtsp, &bridge);
            if (!server || turbo_media_server_rtsp_adapter_start(server) != TURBO_MEDIA_OK)
                goto live_cleanup;
            if (adapter_stalled_play(&slow, &peer) != 0) goto live_cleanup;
            healthy = adapter_prepare_player(RTSP_ADAPTER_LIVE_PRESSURE_PORT, uri);
            if (!healthy || turbo_rtsp_client_play(healthy, "npt=0-") != 0) goto live_cleanup;
            const turbo_media_protocol_session_config_t observe = {
                .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE, .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER,
                .key = key, .source_generation = original.generation,
                .delivery = {adapter_capture_delivery, adapter_capture_terminal, &capture}
            };
            if (turbo_media_server_protocol_session_open(runtime, &observe, &observer) != TURBO_MEDIA_OK ||
                turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.subscriptions_created != 3u || stats.subscriptions_removed != 0u)
                goto live_cleanup;

            /* Real live media, not cached PLAY or oversized wire records.
             * Each round receives the complete healthy wire packet before
             * publishing again; only the stalled TCP peer stops consuming. */
            turbo_media_frame_t frame = {.track_id = 0, .data = payload, .size = sizeof(payload)};
            const uint64_t start = monotonic_ms();
            while (published < 512u && monotonic_ms() - start < 15000u) {
                payload[2] = (uint8_t)(published >> 8u);
                payload[3] = (uint8_t)published;
                payload[sizeof(payload)-1u] = (uint8_t)published;
                uint8_t channel = 0;
                size_t size = 0;
                if (turbo_media_server_protocol_session_publish(publisher, &frame) != TURBO_MEDIA_OK ||
                    turbo_rtsp_client_recv_interleaved_frame(healthy, &channel, received,
                        sizeof(received), &size) != 0 || channel != 6u ||
                    size != sizeof(payload) || memcmp(received, payload, size) != 0)
                    goto live_cleanup;
                ++published;
                if (turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK)
                    goto live_cleanup;
                if (stats.subscriptions_failed != 0u) break;
            }
            /* The failure must be recorded while the slow client is still
             * alive, with no client close and no explicit server abort. */
            if (stats.subscriptions_failed != 1u || stats.subscriptions_removed != 1u ||
                stats.subscriptions_ended != 0u || stats.source_count != 1u ||
                stats.frames_published != published || capture.count != published ||
                capture.error != TURBO_MEDIA_OK || peer.terminal != 0u || peer.invalid != 0u)
                goto live_cleanup;
            static const uint8_t fresh[] = {
                0x80, 0xe0, 0, 7, 0, 0, 0, 7, 0, 0, 0, 1, 0x65, 0xa7
            };
            frame.data = fresh;
            frame.size = sizeof(fresh);
            if (turbo_media_server_protocol_session_publish(publisher, &frame) != TURBO_MEDIA_OK ||
                adapter_receive_packet(healthy, 6u, fresh, sizeof(fresh)) != 0 ||
                turbo_media_server_runtime_describe_source(runtime, &key, metadata, 1u, &after) != TURBO_MEDIA_OK ||
                after.generation != original.generation || capture.count != published + 1u ||
                capture.last != 0xa7u || capture.error != TURBO_MEDIA_OK)
                goto live_cleanup;
            ++published;
            if (turbo_rtsp_client_teardown(healthy) != 0) goto live_cleanup;
            turbo_media_server_protocol_session_close(observer);
            observer = NULL;
            turbo_media_server_protocol_session_close(publisher);
            publisher = NULL;
            if (turbo_media_server_runtime_get_stats(runtime, &stats) != TURBO_MEDIA_OK ||
                stats.source_count != 0u || stats.sources_removed != 1u ||
                stats.frames_published != published || stats.subscriptions_created != 3u ||
                stats.subscriptions_removed != 3u || stats.subscriptions_failed != 1u ||
                stats.subscriptions_ended != 0u)
                goto live_cleanup;
            result = 0;
        live_cleanup:
            turbo_rtsp_client_destroy(healthy);
            if (slow.impl) {
                check_equal(cnet_client_stop(&slow, RTSP_ADAPTER_TIMEOUT_MS), SALTS_OK);
                check_equal(cnet_client_destroy(&slow), SALTS_OK);
            }
            turbo_media_server_rtsp_adapter_destroy(server);
            if (observer) turbo_media_server_protocol_session_close(observer);
            if (publisher) turbo_media_server_protocol_session_close(publisher);
            turbo_media_server_runtime_destroy(runtime);
            check_equal(result, 0);
        }

        it("ends an old RTSP player across independent owners and rejects stale PLAY") {
            static const uint8_t a_first[] = {
                0x80, 0xe0, 0x00, 0x01, 0, 0, 0, 1, 0, 0, 0, 0xa1, 0x65, 0xa1
            };
            static const uint8_t b_first[] = {
                0x80, 0xe0, 0x00, 0x01, 0, 0, 0, 2, 0, 0, 0, 0xb1, 0x65, 0xb1
            };
            static const uint8_t a_replaced[] = {
                0x80, 0xe0, 0x00, 0x02, 0, 0, 0, 3, 0, 0, 0, 0xa2, 0x65, 0xa2
            };
            static const uint8_t b_continued[] = {
                0x80, 0xe0, 0x00, 0x02, 0, 0, 0, 4, 0, 0, 0, 0xb1, 0x65, 0xb2
            };
            turbo_media_server_config_t config = adapter_server_config();
            turbo_media_server_runtime_t *runtime = turbo_media_server_runtime_create(&config);
            turbo_rtsp_server_config_t config_a = adapter_rtsp_config(RTSP_ADAPTER_OWNER_A_PORT);
            turbo_rtsp_server_config_t config_b = adapter_rtsp_config(RTSP_ADAPTER_OWNER_B_PORT);
            /* Several control sessions remain live while the replacement
             * is negotiated; retain a bounded, explicit idle lifetime. */
            config_a.client_timeout_ms = 15000u;
            config_b.client_timeout_ms = 15000u;
            /* pub_b, play_a and negotiated stale occupy all three slots.
             * A new player requires actual server-side retirement of play_a. */
            config_b.connection_capacity = 3u;
            const turbo_media_rtsp_server_adapter_config_t bridge_a = adapter_config("owner-a");
            const turbo_media_rtsp_server_adapter_config_t bridge_b = adapter_config("owner-b");
            turbo_media_rtsp_server_adapter_t *server_a = NULL, *server_b = NULL;
            turbo_rtsp_client_t *pub_a = NULL, *pub_b = NULL;
            turbo_rtsp_client_t *play_a = NULL, *play_b = NULL;
            turbo_rtsp_client_t *stale = NULL, *replacement = NULL, *new_player = NULL;
            turbo_media_source_key_t key_a;
            turbo_media_track_metadata_t metadata[1];
            turbo_media_source_description_t before = {0}, after = {0};
            turbo_media_server_stats_t stats = {0};

            check_not_null(runtime);
            if (!runtime) goto generation_cleanup;
            server_a = turbo_media_server_rtsp_adapter_create(runtime, &config_a, &bridge_a);
            server_b = turbo_media_server_rtsp_adapter_create(runtime, &config_b, &bridge_b);
            check_not_null(server_a);
            check_not_null(server_b);
            if (!server_a || !server_b) goto generation_cleanup;
            int rc_a = turbo_media_server_rtsp_adapter_start(server_a);
            int rc_b = turbo_media_server_rtsp_adapter_start(server_b);
            check_equal(rc_a, TURBO_MEDIA_OK);
            check_equal(rc_b, TURBO_MEDIA_OK);
            if (rc_a != TURBO_MEDIA_OK || rc_b != TURBO_MEDIA_OK) goto generation_cleanup;

            pub_a = adapter_open_recorder(RTSP_ADAPTER_OWNER_A_PORT,
                RTSP_OWNER_A_PUBLISH, RTSP_OWNER_A_PUBLISH "/trackID=0");
            pub_b = adapter_open_recorder(RTSP_ADAPTER_OWNER_B_PORT,
                RTSP_OWNER_B_PUBLISH, RTSP_OWNER_B_PUBLISH "/trackID=0");
            check_not_null(pub_a);
            check_not_null(pub_b);
            if (!pub_a || !pub_b) goto generation_cleanup;

            /* Each listener consumes media published through the other. */
            play_a = adapter_prepare_player(RTSP_ADAPTER_OWNER_B_PORT, RTSP_OWNER_B_PLAY_A);
            play_b = adapter_prepare_player(RTSP_ADAPTER_OWNER_A_PORT, RTSP_OWNER_A_PLAY_B);
            stale = adapter_prepare_player(RTSP_ADAPTER_OWNER_B_PORT, RTSP_OWNER_B_PLAY_A);
            check_not_null(play_a);
            check_not_null(play_b);
            check_not_null(stale);
            if (!play_a || !play_b || !stale) goto generation_cleanup;
            rc_a = turbo_rtsp_client_play(play_a, "npt=0-");
            rc_b = turbo_rtsp_client_play(play_b, "npt=0-");
            check_equal(rc_a, 0);
            check_equal(rc_b, 0);
            if (rc_a || rc_b) goto generation_cleanup;

            /* Submit on both wire connections before waiting on either
             * player. Both actual server workers share the media owner. */
            check_equal(turbo_rtsp_client_send_interleaved_frame(pub_a, 0u, a_first, sizeof(a_first)), 0);
            check_equal(turbo_rtsp_client_send_interleaved_frame(pub_b, 0u, b_first, sizeof(b_first)), 0);
            check_equal(adapter_receive_packet(play_a, 6u, a_first, sizeof(a_first)), 0);
            check_equal(adapter_receive_packet(play_b, 6u, b_first, sizeof(b_first)), 0);
            check_equal(adapter_wait_for_frames(runtime, 2u, &stats), 0);
            check_equal(stats.source_count, 2u);
            check_equal(stats.frames_published, 2u);
            check_equal(stats.subscriptions_created, 2u);

            check_equal(turbo_media_source_key_init(&key_a, "default", "live", "a"),
                        TURBO_MEDIA_OK);
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key_a, metadata, 1u, &before), TURBO_MEDIA_OK);
            check_equal(turbo_rtsp_client_teardown(pub_a), 0);
            turbo_rtsp_client_destroy(pub_a);
            pub_a = NULL;
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key_a, metadata, 1u, &after), TURBO_MEDIA_ERR_NOT_FOUND);
            /* Publisher TEARDOWN is synchronous with Runtime source-end
             * admission, not necessarily the transport terminal callback. */
            uint8_t ended_channel = 0, ended_bytes[32];
            size_t ended_size = 0;
            check_not_equal(turbo_rtsp_client_recv_interleaved_frame(
                play_a, &ended_channel, ended_bytes, sizeof(ended_bytes), &ended_size), 0);
            check_equal(turbo_rtsp_client_teardown(play_a), -1);

            replacement = adapter_open_recorder(RTSP_ADAPTER_OWNER_A_PORT,
                RTSP_OWNER_A_PUBLISH, RTSP_OWNER_A_PUBLISH "/trackID=0");
            check_not_null(replacement);
            if (!replacement) goto generation_cleanup;
            check_equal(turbo_media_server_runtime_describe_source(
                runtime, &key_a, metadata, 1u, &after), TURBO_MEDIA_OK);
            check_true(before.generation != after.generation);

            /* SETUP negotiated against the removed generation. A protocol
             * 404, not a timeout/transport failure, must reject its PLAY. */
            check_equal(turbo_rtsp_client_play(stale, "npt=0-"), -1);
            check_equal(turbo_rtsp_client_get_last_response(stale)->status_code, 404);
            new_player = adapter_prepare_player(RTSP_ADAPTER_OWNER_B_PORT, RTSP_OWNER_B_PLAY_A);
            check_not_null(new_player);
            if (!new_player) goto generation_cleanup;
            rc_a = turbo_rtsp_client_play(new_player, "npt=0-");
            check_equal(rc_a, 0);
            if (rc_a) goto generation_cleanup;

            /* The old client object was kept alive through admission of the
             * replacement. Its delayed destroy cannot touch the new generation. */
            turbo_rtsp_client_destroy(play_a);
            play_a = NULL;
            check_equal(turbo_rtsp_client_send_interleaved_frame(replacement, 0u, a_replaced, sizeof(a_replaced)), 0);
            check_equal(turbo_rtsp_client_send_interleaved_frame(pub_b, 0u, b_continued, sizeof(b_continued)), 0);
            check_equal(adapter_receive_packet(new_player, 6u, a_replaced, sizeof(a_replaced)), 0);
            check_equal(adapter_receive_packet(play_b, 6u, b_continued, sizeof(b_continued)), 0);
            check_equal(adapter_wait_for_frames(runtime, 4u, &stats), 0);
            check_equal(stats.source_count, 2u);
            check_equal(stats.frames_published, 4u);
            check_equal(stats.tracks_registered, 3u);
            check_equal(stats.subscriptions_created, 3u);
            check_equal(stats.subscriptions_removed, 1u);
            check_equal(stats.subscriptions_ended, 1u);
            check_equal(stats.subscriptions_failed, 0u);
            check_equal(stats.sources_removed, 1u);

            check_equal(turbo_rtsp_client_teardown(new_player), 0);
            check_equal(turbo_rtsp_client_teardown(play_b), 0);
            check_equal(turbo_rtsp_client_teardown(replacement), 0);
            check_equal(turbo_rtsp_client_teardown(pub_b), 0);
            check_equal(turbo_media_server_runtime_get_stats(runtime, &stats), TURBO_MEDIA_OK);
            check_equal(stats.source_count, 0u);
            check_equal(stats.frames_published, 4u);
            check_equal(stats.subscriptions_removed, 3u);
            check_equal(stats.subscriptions_ended, 1u);
            check_equal(stats.subscriptions_failed, 0u);
            check_equal(stats.sources_removed, 3u);

        generation_cleanup:
            turbo_rtsp_client_destroy(new_player);
            turbo_rtsp_client_destroy(stale);
            turbo_rtsp_client_destroy(play_a);
            turbo_rtsp_client_destroy(play_b);
            turbo_rtsp_client_destroy(replacement);
            turbo_rtsp_client_destroy(pub_a);
            turbo_rtsp_client_destroy(pub_b);
            turbo_media_server_rtsp_adapter_destroy(server_b);
            turbo_media_server_rtsp_adapter_destroy(server_a);
            turbo_media_server_runtime_destroy(runtime);
        }
    }
}

