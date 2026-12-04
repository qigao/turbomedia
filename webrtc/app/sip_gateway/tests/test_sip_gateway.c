#include "gateway.h"
#include "rtc_leg.h"
#include "tinytest.h"
#include "turbo_peer_connection.h"
#include "turbo_rtp_packet.h"
#include "video_relay.h"

#include <cnet/cnet.h>
#include <core/clock.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <threads/threads.h>

enum {
    SETUP_MS = 12000, MEDIA_MS = 3500, CLOSE_MS = 3000,
    PCM_RATE = 8000, OPUS_RATE = 48000, FRAME_MS = 20, TEST_AUDIO_SAMPLES = 2880
};

typedef struct endpoint {
    sip_gateway *gateway;
    struct endpoint *other_session;
    turbo_peer_connection_t *peer;
    turbo_media_track_t *track;
    turbo_media_track_t *video_track;
    char offer[GATEWAY_SDP_BYTES];
    uint64_t browser_id;
    uint64_t call;
    uint64_t next_pcm;
    atomic_int rtc_connected;
    atomic_int pcm_received;
    atomic_int video_received;
    int started;
    int accepted;
    int incoming;
    int ringing;
    int connected;
    int digit_count;
    char digit;
    int ended;
    int ended_code;
    int remote_tone;
    int tone;
    turbo_codec_type_t codec;
    int rate;
    int send_frame_ms;
    int tone_period;
    int remote_period;
    int error;
    uint8_t video_pt;
    uint8_t video_sample;
    uint8_t remote_video_sample;
    int video_sent;
} endpoint;

static endpoint alice, bob, alice_parallel, bob_parallel;

static void unexpected_receive(void *user, cnet_datagram *socket, const cnet_datagram_peer *peer,
                               const cnet_receive_view *view)
{
    (void)user;
    (void)socket;
    (void)peer;
    (void)view;
}

static void unexpected_send(void *user, cnet_datagram *socket, const cnet_datagram_peer *peer,
                            size_t size, int status, uint64_t tag)
{
    (void)user;
    (void)socket;
    (void)peer;
    (void)size;
    (void)status;
    (void)tag;
}

static void release_ports(cnet_datagram sockets[2])
{
    for (size_t i = 0; i < 2; ++i) {
        if (!sockets[i].impl)
            continue;
        int status = cnet_datagram_stop(&sockets[i], CLOSE_MS);
        check_equal(status, SALTS_OK);
        check_equal(cnet_datagram_destroy(&sockets[i]), SALTS_OK);
    }
}

static void test_ports(uint16_t ports[2])
{
    cnet_datagram sockets[2] = {0};
    cnet_datagram_config config = CNET_DATAGRAM_CONFIG_INIT;
    config.host = "127.0.0.1";
    config.send_capacity = 1;
    config.request_capacity = 2;
    config.completion_batch_capacity = 2;
    config.max_datagram_bytes = 512;
    config.receive_buffer_bytes = 512;
    config.observer.on_receive = unexpected_receive;
    config.observer.on_send = unexpected_send;
#if defined(_WIN32)
    config.backend = NATIVE_IO_BACKEND_IOCP;
#else
    config.backend = NATIVE_IO_BACKEND_EPOLL;
#endif
    int status = SALTS_OK;
    for (size_t i = 0; i < 2 && status == SALTS_OK; ++i) {
        status = cnet_datagram_init(&sockets[i], &config);
        if (status == SALTS_OK)
            status = cnet_datagram_port(&sockets[i], &ports[i]);
    }
    release_ports(sockets);
    check_equal(status, SALTS_OK);
}

static void on_gateway_event(void *user, const gateway_event *event)
{
    endpoint *side = user;
    if (side->browser_id != event->browser_id)
        side = side->other_session;
    if (!side || side->browser_id != event->browser_id)
        return;
    side->call = event->call_id;
    switch (event->type) {
    case GATEWAY_INCOMING:
        ++side->incoming;
        break;
    case GATEWAY_ANSWER:
        if ((side->codec == TURBO_CODEC_OPUS && !strstr(event->sdp.data, " opus/48000/2")) ||
            (side->codec == TURBO_CODEC_PCMA && !strstr(event->sdp.data, "a=rtpmap:8 PCMA/8000")))
            side->error = -EPROTO;
        else
            side->error = turbo_peer_connection_set_remote_description(side->peer, "answer", event->sdp.data);
        ++side->accepted;
        break;
    case GATEWAY_RINGING:
        ++side->ringing;
        break;
    case GATEWAY_CONNECTED:
        ++side->connected;
        break;
    case GATEWAY_DTMF:
        ++side->digit_count;
        side->digit = event->digit;
        break;
    case GATEWAY_ENDED:
        ++side->ended;
        side->ended_code = event->sip_code;
        break;
    }
}

static void on_browser_state(turbo_peer_connection_t *peer, turbo_peer_state_t state, void *user)
{
    endpoint *side = user;
    (void)peer;
    atomic_store(&side->rtc_connected, state == TURBO_PEER_STATE_CONNECTED);
}

static void on_browser_pcm(turbo_media_track_t *track, const uint8_t *data, size_t len,
                           uint64_t stamp, void *user)
{
    endpoint *side = user;
    int16_t sample;
    (void)track;
    (void)stamp;
    const size_t sample_count = (size_t)side->rate * FRAME_MS / 1000u;
    if (len != sample_count * sizeof(sample))
        return;
    if (side->remote_period) {
        int sign = 0;
        int crossings = 0;
        for (size_t i = 0; i < sample_count; ++i) {
            memcpy(&sample, data + i * sizeof(sample), sizeof(sample));
            const int next_sign = sample > 1000 ? 1 : sample < -1000 ? -1 : 0;
            if (!next_sign)
                continue;
            if (sign && next_sign != sign)
                ++crossings;
            sign = next_sign;
        }
        const int expected = 2 * GATEWAY_PCM_SAMPLES / side->remote_period;
        if (crossings >= expected - 2 && crossings <= expected + 2)
            atomic_fetch_add(&side->pcm_received, 1);
        return;
    }
    memcpy(&sample, data, sizeof(sample));
    if (sample == side->remote_tone)
        atomic_store(&side->pcm_received, 1);
}

static void setup_gateway(endpoint *side, uint16_t local, uint16_t remote,
                          const char *did, const char *dial_number, gateway_trunk_codec trunk_codec,
                          int enable_video)
{
    const gateway_config config = {
        .sip_host = "127.0.0.1", .sip_port = local, .trunk_host = "127.0.0.1", .trunk_port = remote,
        .call_capacity = 2, .trunk_codec = trunk_codec, .enable_video = enable_video,
        .did = did, .dial_number = dial_number, .event = on_gateway_event, .user = side
    };
    side->gateway = gateway_create(&config);
    check_not_null(side->gateway);
    side->browser_id = 1;
    check_equal(gateway_set_session(side->gateway, side->browser_id, 1), 0);
}

static void setup_trunks(gateway_trunk_codec outgoing, gateway_trunk_codec incoming, int enable_video)
{
    check_equal(gateway_destroy(alice.gateway), 0);
    alice.gateway = NULL;
    check_equal(gateway_destroy(bob.gateway), 0);
    bob.gateway = NULL;
    uint16_t ports[2] = {0};
    test_ports(ports);
    setup_gateway(&alice, ports[0], ports[1], "1001", "1002", outgoing, enable_video);
    setup_gateway(&bob, ports[1], ports[0], "1002", "1001", incoming, enable_video);
}

static void on_browser_video(turbo_media_track_t *track, const uint8_t *wire, size_t bytes, void *user)
{
    endpoint *side = user;
    rtp_packet_t packet;
    (void)track;
    if (rtp_packet_parse(&packet, wire, bytes) == 0 && packet.header.payload_type == side->video_pt &&
        packet.header.marker && packet.header.timestamp == 90000 && packet.payload_len == 2u &&
        packet.payload[0] == 0x65 && packet.payload[1] == side->remote_video_sample)
        atomic_store(&side->video_received, 1);
}

static void prepare_browser_codec(endpoint *side, turbo_codec_type_t codec, int frame_ms,
                                  int tone, int remote_tone)
{
    side->tone = tone;
    side->remote_tone = remote_tone;
    side->codec = codec;
    side->rate = codec == TURBO_CODEC_OPUS ? OPUS_RATE : PCM_RATE;
    side->send_frame_ms = frame_ms;
    const turbo_peer_config_t config = {
        .allow_loopback = 1, .disable_datachannel = 1, .user_data = side
    };
    const turbo_peer_callbacks_t callbacks = { .on_state_change = on_browser_state };
    const turbo_media_track_config_t media = {
        .type = TURBO_RTC_MEDIA_TRACK_AUDIO, .direction = TURBO_MEDIA_DIRECTION_SENDRECV,
        .codec = codec, .audio = { .sample_rate = side->rate, .channels = 1, .frame_size_ms = frame_ms }
    };
    side->peer = turbo_peer_connection_create(&config, &callbacks);
    check_not_null(side->peer);
    side->track = turbo_peer_connection_add_track_ex(side->peer, &media);
    check_not_null(side->track);
    turbo_media_track_set_user_data(side->track, side);
    turbo_media_track_on_frame(side->track, on_browser_pcm);
    if (side->video_pt) {
        const turbo_media_track_config_t video = {
            .type = TURBO_RTC_MEDIA_TRACK_VIDEO, .direction = TURBO_MEDIA_DIRECTION_SENDRECV,
            .codec = TURBO_CODEC_H264,
            .video = {.width = 320, .height = 240, .framerate = 30, .bitrate = 200000,
                      .keyframe_interval = 30}
        };
        side->video_track = turbo_peer_connection_add_track_ex(side->peer, &video);
        check_not_null(side->video_track);
        turbo_media_track_set_user_data(side->video_track, side);
        turbo_media_track_on_rtp_packet(side->video_track, on_browser_video);
    }
    check(turbo_peer_connection_create_offer(side->peer, side->offer, sizeof(side->offer)) > 0);
    if (side->video_track) {
        sdp_session_t *sdp = malloc(sizeof(*sdp));
        check_not_null(sdp);
        const int parsed = sdp_parse(side->offer, strlen(side->offer), sdp);
        int generated = -1;
        if (parsed == 0 && sdp->media_count == 2 && sdp->media[1].type == SDP_MEDIA_VIDEO &&
            sdp->media[1].codec_count == 1) {
            sdp->media[1].codecs[0].payload_type = side->video_pt;
            generated = sdp_generate(sdp, side->offer, sizeof(side->offer));
        }
        free(sdp);
        check(generated > 0);
    }
}

static void prepare_browser(endpoint *side, int tone, int remote_tone)
{
    prepare_browser_codec(side, TURBO_CODEC_PCMU, FRAME_MS, tone, remote_tone);
}

static void tick_peer(endpoint *side)
{
    check_equal(side->error, 0);
    if (!side->peer)
        return;
    check_equal(turbo_peer_connection_poll(side->peer), 0);
    if (!atomic_load(&side->rtc_connected))
        return;
    if (!side->started) {
        check_equal(turbo_media_track_start(side->track), 0);
        if (side->video_track)
            check_equal(turbo_media_track_start(side->video_track), 0);
        side->started = 1;
    }
    uint64_t now = monotonic_ms();
    if (side->connected && !side->ended && now >= side->next_pcm) {
        const int count = side->rate * side->send_frame_ms / 1000;
        int16_t samples[TEST_AUDIO_SAMPLES];
        check(count <= TEST_AUDIO_SAMPLES);
        if (side->tone_period) {
            const int period = side->rate / PCM_RATE * side->tone_period;
            for (int i = 0; i < count; ++i) {
                const int phase = i % period;
                const int half = phase * 2 < period ? phase : period - phase;
                samples[i] = (int16_t)((4 * half - period) * side->tone / period);
            }
        } else {
            for (int i = 0; i < count; ++i)
                samples[i] = (int16_t)side->tone;
        }
        check_equal(turbo_media_track_send_frame(side->track, (const uint8_t *)samples,
                                                 (size_t)count * sizeof(samples[0]), 0), 0);
        side->next_pcm = now + (uint64_t)side->send_frame_ms;
    }
    if (side->connected && !side->ended && side->video_track && !side->video_sent) {
        const uint8_t payload[] = {0x65, side->video_sample};
        uint8_t wire[RTP_HEADER_SIZE + sizeof(payload)];
        rtp_packet_t packet;
        const int bytes = rtp_packet_build(&packet, side->video_pt, 21, 90000, 87, 1,
                                           payload, sizeof(payload), wire, sizeof(wire));
        check(bytes > 0);
        check_equal(turbo_media_track_send_rtp_packet(side->video_track, wire, (size_t)bytes, NULL), 0);
        side->video_sent = 1;
    }
}

static void tick(void)
{
    check_equal(gateway_poll(alice.gateway), 0);
    check_equal(gateway_poll(bob.gateway), 0);
    tick_peer(&alice);
    tick_peer(&bob);
    tick_peer(&alice_parallel);
    tick_peer(&bob_parallel);
    sleep_ms(2);
}

static void dial(void)
{
    prepare_browser(&alice, 8316, -8316);
    check_equal(gateway_dial(alice.gateway, alice.browser_id, vstr_from_cstr("9999"),
                             vstr_from_cstr(alice.offer), &alice.call), -EACCES);
    check_equal(gateway_dial(alice.gateway, alice.browser_id, vstr_from_cstr("1002"),
                             vstr_from_cstr(alice.offer), &alice.call), 0);
    uint64_t deadline = monotonic_ms() + SETUP_MS;
    while (!bob.incoming && !alice.ended && monotonic_ms() < deadline)
        tick();
    check_equal(alice.accepted, 1);
    check_equal(bob.incoming, 1);
}

static void add_parallel_call(void)
{
    alice_parallel.gateway = alice.gateway;
    bob_parallel.gateway = bob.gateway;
    alice.other_session = &alice_parallel;
    bob.other_session = &bob_parallel;
    alice_parallel.browser_id = 2;
    bob_parallel.browser_id = 2;
    check_equal(gateway_set_session(alice.gateway, 2, 1), 0);
    check_equal(gateway_set_session(bob.gateway, 2, 1), 0);
    prepare_browser(&alice_parallel, 7932, -7932);
    check_equal(gateway_dial(alice.gateway, 2, vstr_from_cstr("1002"),
                             vstr_from_cstr(alice_parallel.offer), &alice_parallel.call), 0);
    uint64_t deadline = monotonic_ms() + SETUP_MS;
    while ((!bob_parallel.incoming || !alice_parallel.ringing) && monotonic_ms() < deadline)
        tick();
    check_equal(bob_parallel.incoming, 1);
    check_equal(alice_parallel.ringing, 1);
}

static void hangup(endpoint *side)
{
    check_equal(gateway_hangup(side->gateway, side->browser_id, side->call), 0);
    uint64_t deadline = monotonic_ms() + CLOSE_MS;
    while ((!gateway_idle(alice.gateway) || !gateway_idle(bob.gateway)) &&
           monotonic_ms() < deadline)
        tick();
    check_true(gateway_idle(alice.gateway));
    check_true(gateway_idle(bob.gateway));
    check_equal(alice.ended, 1);
    check_equal(bob.ended, 1);
    check_equal(gateway_hangup(side->gateway, side->browser_id, side->call), -ENOENT);
}

spec("SIP RTC gateway over real UDP and DTLS-SRTP") {
    before_each() {
        memset(&alice, 0, sizeof(alice));
        memset(&bob, 0, sizeof(bob));
        memset(&alice_parallel, 0, sizeof(alice_parallel));
        memset(&bob_parallel, 0, sizeof(bob_parallel));
        atomic_init(&alice.rtc_connected, 0);
        atomic_init(&bob.rtc_connected, 0);
        atomic_init(&alice.pcm_received, 0);
        atomic_init(&bob.pcm_received, 0);
        atomic_init(&alice.video_received, 0);
        atomic_init(&bob.video_received, 0);
        atomic_init(&alice_parallel.rtc_connected, 0);
        atomic_init(&bob_parallel.rtc_connected, 0);
        atomic_init(&alice_parallel.pcm_received, 0);
        atomic_init(&bob_parallel.pcm_received, 0);
        setup_trunks(GATEWAY_TRUNK_PCMU, GATEWAY_TRUNK_PCMU, 0);
    }
    after_each() {
        check_equal(gateway_destroy(alice.gateway), 0);
        check_equal(gateway_destroy(bob.gateway), 0);
        if (alice.peer)
            check_equal(turbo_peer_connection_destroy(alice.peer), 0);
        if (bob.peer)
            check_equal(turbo_peer_connection_destroy(bob.peer), 0);
        if (alice_parallel.peer)
            check_equal(turbo_peer_connection_destroy(alice_parallel.peer), 0);
        if (bob_parallel.peer)
            check_equal(turbo_peer_connection_destroy(bob_parallel.peer), 0);
    }

    it("connects a browser-originated call to a SIP ingress and bridges both directions") {
        dial();
        prepare_browser(&bob, -8316, 8316);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call + 1, vstr_from_cstr(bob.offer)), -EINVAL);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call, vstr_from_cstr(bob.offer)), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.connected || !bob.connected) && !alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(alice.connected, 1);
        check_equal(bob.connected, 1);
        deadline = monotonic_ms() + MEDIA_MS;
        while ((!atomic_load(&alice.pcm_received) || !atomic_load(&bob.pcm_received)) &&
               monotonic_ms() < deadline)
            tick();
        check_true(atomic_load(&alice.pcm_received));
        check_true(atomic_load(&bob.pcm_received));

        check_equal(gateway_dtmf(alice.gateway, alice.browser_id, alice.call + 1u, '#'), -ENOTCONN);
        check_equal(gateway_dtmf(alice.gateway, alice.browser_id, alice.call, '#'), 0);
        check_equal(gateway_dtmf(alice.gateway, alice.browser_id, alice.call, '3'), -EAGAIN);
        check_equal(gateway_dtmf(bob.gateway, bob.browser_id, bob.call, '8'), 0);
        deadline = monotonic_ms() + 400u;
        while (monotonic_ms() < deadline)
            tick();
        check_equal(alice.digit_count, 1);
        check_equal(alice.digit, '8');
        check_equal(bob.digit_count, 1);
        check_equal(bob.digit, '#');
        hangup(&bob);
    }

    it("cancels a ringing SIP call and releases both legs") {
        dial();
        uint64_t deadline = monotonic_ms() + CLOSE_MS;
        while (!alice.ringing && monotonic_ms() < deadline)
            tick();
        check_equal(alice.ringing, 1);
        hangup(&alice);
        check_equal(alice.connected, 0);
        check_equal(bob.connected, 0);
    }

    it("bridges bidirectional H264 with independent browser payload types and audio") {
        setup_trunks(GATEWAY_TRUNK_PCMU, GATEWAY_TRUNK_PCMU, 1);
        alice.video_pt = 109;
        bob.video_pt = 112;
        alice.video_sample = bob.remote_video_sample = 17;
        bob.video_sample = alice.remote_video_sample = 29;
        dial();
        prepare_browser(&bob, -8316, 8316);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call, vstr_from_cstr(bob.offer)), 0);
        const uint64_t deadline = monotonic_ms() + SETUP_MS + MEDIA_MS;
        while ((!atomic_load(&alice.video_received) || !atomic_load(&bob.video_received) ||
                !atomic_load(&alice.pcm_received) || !atomic_load(&bob.pcm_received)) &&
               !alice.ended && !bob.ended && monotonic_ms() < deadline)
            tick();
        check_equal(alice.connected, 1);
        check_equal(bob.connected, 1);
        check_true(atomic_load(&alice.video_received));
        check_true(atomic_load(&bob.video_received));
        check_true(atomic_load(&alice.pcm_received));
        check_true(atomic_load(&bob.pcm_received));
        hangup(&alice);
    }

    it("ends the outbound call when the SIP answer declines its video section") {
        setup_trunks(GATEWAY_TRUNK_PCMU, GATEWAY_TRUNK_PCMU, 1);
        alice.video_pt = 109;
        dial();
        prepare_browser(&bob, -8316, 8316);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call, vstr_from_cstr(bob.offer)), 0);
        const uint64_t deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.ended || !bob.ended) && monotonic_ms() < deadline)
            tick();
        check_equal(alice.ended, 1);
        check_equal(alice.ended_code, 488);
        check_equal(alice.connected, 0);
        check_equal(bob.ended, 1);
        check_true(gateway_idle(alice.gateway));
        check_true(gateway_idle(bob.gateway));
    }

    it("bridges Opus to PCMU and converts a 60 ms Opus packet into SIP audio frames") {
        alice.tone_period = bob.remote_period = 20;
        bob.tone_period = alice.remote_period = 40;
        prepare_browser_codec(&alice, TURBO_CODEC_OPUS, 60, 8000, 0);
        check_equal(gateway_dial(alice.gateway, 1, vstr_from_cstr("1002"),
                                 vstr_from_cstr(alice.offer), &alice.call), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while (!bob.incoming && !alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(bob.incoming, 1);
        prepare_browser(&bob, 8000, 0);
        check_equal(gateway_accept(bob.gateway, 1, bob.call, vstr_from_cstr(bob.offer)), 0);
        deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.connected || !bob.connected) && !alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(alice.connected, 1);
        check_equal(bob.connected, 1);
        deadline = monotonic_ms() + MEDIA_MS;
        while ((!atomic_load(&alice.pcm_received) || !atomic_load(&bob.pcm_received)) &&
               monotonic_ms() < deadline)
            tick();
        check_true(atomic_load(&alice.pcm_received));
        check_true(atomic_load(&bob.pcm_received));
        /* One PCMU frame per Opus packet would deliver only about eight
         * frames in this interval. Allow jitter while requiring re-framing. */
        int first_pcmu_count = atomic_load(&bob.pcm_received);
        deadline = monotonic_ms() + 480u;
        while (monotonic_ms() < deadline)
            tick();
        check_true(atomic_load(&bob.pcm_received) - first_pcmu_count >= 12);
        hangup(&alice);
    }

    it("bridges Opus and browser PCMA over a PCMA trunk with DTMF") {
        setup_trunks(GATEWAY_TRUNK_PCMA, GATEWAY_TRUNK_PCMA, 0);
        alice.tone_period = bob.remote_period = 20;
        bob.tone_period = alice.remote_period = 40;
        prepare_browser_codec(&alice, TURBO_CODEC_OPUS, FRAME_MS, 8000, 0);
        check_equal(gateway_dial(alice.gateway, alice.browser_id, vstr_from_cstr("1002"),
                                 vstr_from_cstr(alice.offer), &alice.call), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while (!bob.incoming && !alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(bob.incoming, 1);

        prepare_browser_codec(&bob, TURBO_CODEC_PCMA, FRAME_MS, 8000, 0);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call, vstr_from_cstr(bob.offer)), 0);
        deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.connected || !bob.connected) && !alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(alice.connected, 1);
        check_equal(bob.connected, 1);

        check_equal(gateway_dtmf(bob.gateway, bob.browser_id, bob.call, '6'), 0);
        deadline = monotonic_ms() + MEDIA_MS;
        while ((!atomic_load(&alice.pcm_received) || !atomic_load(&bob.pcm_received) ||
                !alice.digit_count) && monotonic_ms() < deadline)
            tick();
        check_true(atomic_load(&alice.pcm_received));
        check_true(atomic_load(&bob.pcm_received));
        check_equal(alice.digit_count, 1);
        check_equal(alice.digit, '6');
        hangup(&bob);
    }

    it("returns SIP 488 when the trunk shares DTMF and has no common speech codec") {
        setup_trunks(GATEWAY_TRUNK_PCMU, GATEWAY_TRUNK_PCMA, 0);
        dial();
        prepare_browser(&bob, -8316, 8316);
        check_equal(gateway_accept(bob.gateway, bob.browser_id, bob.call, vstr_from_cstr(bob.offer)), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.ended || !bob.ended) && monotonic_ms() < deadline)
            tick();
        check_equal(alice.ended_code, 488);
        check_equal(bob.ended_code, 488);
        check_equal(alice.connected, 0);
        check_equal(bob.connected, 0);
        check_true(gateway_idle(alice.gateway));
        check_true(gateway_idle(bob.gateway));
    }

    it("keeps the second call active when the first browser disconnects") {
        dial();
        add_parallel_call();
        check_not_equal(alice_parallel.call, alice.call);
        check_not_equal(bob_parallel.call, bob.call);
        check_equal(gateway_set_session(alice.gateway, 3, 1), 0);
        uint64_t unused = 0;
        check_equal(gateway_dial(alice.gateway, 3, vstr_from_cstr("1002"),
                                 vstr_from_cstr(alice.offer), &unused), -EBUSY);
        check_equal(gateway_hangup(alice.gateway, 2, alice.call), -ENOENT);

        prepare_browser(&bob, -8316, 8316);
        prepare_browser(&bob_parallel, -7932, 7932);
        check_equal(gateway_accept(bob.gateway, 1, bob_parallel.call, vstr_from_cstr(bob.offer)), -EINVAL);
        check_equal(gateway_accept(bob.gateway, 1, bob.call, vstr_from_cstr(bob.offer)), 0);
        check_equal(gateway_accept(bob.gateway, 2, bob_parallel.call,
                                   vstr_from_cstr(bob_parallel.offer)), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while ((!atomic_load(&alice.pcm_received) || !atomic_load(&bob.pcm_received) ||
                !atomic_load(&alice_parallel.pcm_received) || !atomic_load(&bob_parallel.pcm_received)) &&
               monotonic_ms() < deadline)
            tick();
        check_true(atomic_load(&alice.pcm_received));
        check_true(atomic_load(&bob.pcm_received));
        check_true(atomic_load(&alice_parallel.pcm_received));
        check_true(atomic_load(&bob_parallel.pcm_received));

        check_equal(gateway_set_session(alice.gateway, alice.browser_id, 0), 0);
        deadline = monotonic_ms() + CLOSE_MS;
        while ((!alice.ended || !bob.ended) && monotonic_ms() < deadline)
            tick();
        check_equal(alice.ended, 1);
        check_equal(bob.ended, 1);
        check_equal(alice_parallel.ended, 0);
        check_equal(bob_parallel.ended, 0);

        atomic_store(&alice_parallel.pcm_received, 0);
        atomic_store(&bob_parallel.pcm_received, 0);
        check_equal(gateway_dtmf(alice.gateway, 2, alice_parallel.call, '5'), 0);
        deadline = monotonic_ms() + MEDIA_MS;
        while ((!atomic_load(&alice_parallel.pcm_received) || !atomic_load(&bob_parallel.pcm_received) ||
                !bob_parallel.digit_count) && monotonic_ms() < deadline)
            tick();
        check_equal(bob_parallel.digit_count, 1);
        check_equal(bob_parallel.digit, '5');
        check_equal(bob.digit_count, 0);
        check_true(atomic_load(&alice_parallel.pcm_received));
        check_true(atomic_load(&bob_parallel.pcm_received));
        check_equal(gateway_hangup(bob.gateway, 2, bob_parallel.call), 0);
        deadline = monotonic_ms() + CLOSE_MS;
        while ((!gateway_idle(alice.gateway) || !gateway_idle(bob.gateway)) && monotonic_ms() < deadline)
            tick();
        check_true(gateway_idle(alice.gateway));
        check_true(gateway_idle(bob.gateway));
    }

    it("matches CANCEL to one of two pending inbound transactions") {
        dial();
        add_parallel_call();
        check_equal(alice.ringing, 1);
        check_equal(gateway_hangup(alice.gateway, 2, alice_parallel.call), 0);
        uint64_t deadline = monotonic_ms() + CLOSE_MS;
        while ((!alice_parallel.ended || !bob_parallel.ended) && monotonic_ms() < deadline)
            tick();
        check_equal(alice_parallel.ended, 1);
        check_equal(bob_parallel.ended, 1);
        check_equal(bob_parallel.ended_code, 487);
        check_equal(alice.ended, 0);
        check_equal(bob.ended, 0);

        prepare_browser(&bob, -8316, 8316);
        check_equal(gateway_accept(bob.gateway, 1, bob.call, vstr_from_cstr(bob.offer)), 0);
        deadline = monotonic_ms() + SETUP_MS;
        while ((!alice.connected || !bob.connected) && monotonic_ms() < deadline)
            tick();
        check_equal(alice.connected, 1);
        check_equal(bob.connected, 1);
        hangup(&alice);
    }

    it("rejects calls to an unconfigured Request-URI user before ringing") {
        const uint16_t bob_port = gateway_sip_port(bob.gateway);
        check_equal(gateway_destroy(bob.gateway), 0);
        bob.gateway = NULL;
        setup_gateway(&bob, bob_port, gateway_sip_port(alice.gateway), "7777", "1001", GATEWAY_TRUNK_PCMU, 0);
        prepare_browser(&alice, 8316, -8316);
        check_equal(gateway_dial(alice.gateway, 1, vstr_from_cstr("1002"),
                                 vstr_from_cstr(alice.offer), &alice.call), 0);
        uint64_t deadline = monotonic_ms() + SETUP_MS;
        while (!alice.ended && monotonic_ms() < deadline)
            tick();
        check_equal(alice.ended, 1);
        check_equal(alice.ended_code, 404);
        check_equal(alice.ringing, 0);
        check_equal(bob.incoming, 0);
        check_true(gateway_idle(alice.gateway));
        check_true(gateway_idle(bob.gateway));
    }
}

static void push_video(gateway_video_queue *queue, uint16_t sequence, uint32_t timestamp, int marker,
                       const uint8_t *payload, size_t size)
{
    rtp_packet_t packet;
    uint8_t wire[RTP_HEADER_SIZE + 8u];
    const int bytes = rtp_packet_build(&packet, 102, sequence, timestamp, 11, marker,
                                       payload, size, wire, sizeof(wire));
    check(bytes > 0);
    gateway_video_queue_push(queue, wire, (size_t)bytes, 102);
}

spec("SIP RTC gateway video queue") {
    it("keeps a queued IDR until the consumer can forward it") {
        static gateway_video_queue queue;
        const uint8_t idr_aggregate[] = {0x78, 0, 1, 0x67, 0, 1, 0x65};
        const uint8_t delta[] = {0x61, 0x2};
        gateway_video_queue_init(&queue);

        push_video(&queue, 10, 90000, 1, idr_aggregate, sizeof(idr_aggregate));
        push_video(&queue, 11, 93000, 1, delta, sizeof(delta));
        const gateway_video_frame *frame = gateway_video_queue_take(&queue);
        check_not_null(frame);
        check_equal(frame->count, 1u);
        check_equal(frame->packets[0].wire[RTP_HEADER_SIZE], idr_aggregate[0]);
        gateway_video_queue_release(&queue);

        push_video(&queue, 12, 96000, 1, delta, sizeof(delta));
        frame = gateway_video_queue_take(&queue);
        check_not_null(frame);
        check_equal(frame->packets[0].wire[RTP_HEADER_SIZE], delta[0]);
        gateway_video_queue_release(&queue);
        gateway_video_queue_destroy(&queue);
    }

    it("discards a fragmented access unit with a gap and recovers across sequence wrap") {
        static gateway_video_queue queue;
        const uint8_t start[] = {0x7c, 0x85, 0x1};
        const uint8_t end[] = {0x7c, 0x45, 0x2};
        const uint8_t idr[] = {0x65, 0x3};
        gateway_video_queue_init(&queue);

        push_video(&queue, 65532, 90000, 0, start, sizeof(start));
        push_video(&queue, 65534, 90000, 1, end, sizeof(end));
        check_true(gateway_video_queue_take(&queue) == NULL);

        push_video(&queue, 65535, 93000, 0, start, sizeof(start));
        push_video(&queue, 0, 93000, 1, end, sizeof(end));
        const gateway_video_frame *frame = gateway_video_queue_take(&queue);
        check_not_null(frame);
        check_equal(frame->count, 2u);
        push_video(&queue, 1, 96000, 1, idr, sizeof(idr));
        check_equal(frame->count, 2u);
        gateway_video_queue_release(&queue);
        frame = gateway_video_queue_take(&queue);
        check_not_null(frame);
        check_equal(frame->count, 1u);
        gateway_video_queue_release(&queue);
        gateway_video_queue_destroy(&queue);
    }
}
