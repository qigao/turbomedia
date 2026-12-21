#ifndef IVR_SIP_CALLER_H
#define IVR_SIP_CALLER_H

#include "gateway.h"
#include <cnet/cnet.h>
#include <core/clock.h>
#include <core/error_codes.h>
#include <core/platform.h>

/* Loopback trunk for the RoomService integration suite. Its sockets and
 * gateway all progress on the test owner. No direct browser is registered. */
static struct {
    cnet_datagram sip, rtp;
    cnet_datagram_peer signaling, media;
    sip_gateway *gateway;
    uint16_t source_port, audio_port, sequence;
    uint32_t timestamp;
    char to[256];
    int error, ringing, answered, hung_up;
    unsigned audible, dialog;
} trunk;

static void unexpected_browser_event(void *context, const gateway_event *event) {
    (void)context;
    (void)event;
    trunk.error = 1;
}

static void trunk_sent(void *context, cnet_datagram *socket, const cnet_datagram_peer *peer,
                       size_t size, int status, uint64_t tag) {
    (void)context;
    (void)socket;
    (void)peer;
    (void)size;
    (void)tag;
    if (status != SALTS_OK) trunk.error = 1;
}

static void trunk_received(void *context, cnet_datagram *socket, const cnet_datagram_peer *peer,
                           const cnet_receive_view *view) {
    (void)context;
    if (cnet_datagram_receive(socket, 1) != SALTS_OK) trunk.error = 1;
    if (socket == &trunk.rtp) {
        rtp_packet_t packet = {0};
        if (peer->port != trunk.media.port || rtp_packet_parse(&packet, view->data, view->size) ||
            packet.header.payload_type != 0 || packet.payload_len != 160) {
            trunk.error = 1;
            return;
        }
        /* Exclude both polarities of G.711 mu-law silence and low-level noise. */
        for (size_t i = 0; i < packet.payload_len; ++i) {
            if ((packet.payload[i] & 127u) < 90u) {
                ++trunk.audible;
                break;
            }
        }
        return;
    }
    char reply[4096];
    if (peer->port != trunk.signaling.port || view->size >= sizeof(reply)) {
        trunk.error = 1;
        return;
    }
    memcpy(reply, view->data, view->size);
    reply[view->size] = '\0';
    if (!strncmp(reply, "SIP/2.0 100 ", 12)) return;
    if (!strncmp(reply, "SIP/2.0 180 ", 12)) {
        trunk.ringing = 1;
    } else if (!strncmp(reply, "SIP/2.0 200 ", 12) && strstr(reply, "2 BYE\r\n")) {
        trunk.hung_up = 1;
    } else if (!strncmp(reply, "SIP/2.0 200 ", 12) && strstr(reply, "1 INVITE\r\n")) {
        const char *to = strstr(reply, "\r\nTo: ");
        const char *audio = strstr(reply, "\r\nm=audio ");
        const char *end = to ? strstr(to + 6, "\r\n") : NULL;
        unsigned port;
        if (!audio || !end || (size_t)(end - to - 6) >= sizeof(trunk.to) ||
            sscanf(audio, "\r\nm=audio %u", &port) != 1 || !port || port > UINT16_MAX ||
            !strstr(reply, "telephone-event/8000")) {
            trunk.error = 1;
            return;
        }
        memcpy(trunk.to, to + 6, (size_t)(end - to - 6));
        trunk.to[end - to - 6] = '\0';
        trunk.media.port = (uint16_t)port;
        trunk.answered = 1;
    } else {
        trunk.error = 1;
    }
}

static void trunk_socket(cnet_datagram *socket, uint16_t *port) {
    cnet_datagram_config config = CNET_DATAGRAM_CONFIG_INIT;
#ifdef _WIN32
    config.backend = NATIVE_IO_BACKEND_IOCP;
#else
    config.backend = NATIVE_IO_BACKEND_EPOLL;
#endif
    config.host = "127.0.0.1";
    config.send_capacity = 8;
    config.request_capacity = 16;
    config.completion_batch_capacity = 16;
    config.max_datagram_bytes = 4096;
    config.receive_buffer_bytes = 4096;
    config.observer.on_receive = trunk_received;
    config.observer.on_send = trunk_sent;
    check_equal(cnet_datagram_init(socket, &config), SALTS_OK);
    check_equal(cnet_datagram_port(socket, port), SALTS_OK);
    check_equal(cnet_datagram_receive(socket, 8), SALTS_OK);
}

static void trunk_tick(unsigned ms) {
    const uint64_t start = monotonic_ms();
    do {
        size_t count;
        check_equal(gateway_poll(trunk.gateway), 0);
        check_equal(cnet_datagram_poll(&trunk.sip, 0, &count), SALTS_OK);
        check_equal(cnet_datagram_poll(&trunk.rtp, 0, &count), SALTS_OK);
        check_equal(trunk.error, 0);
        proc_sleep(2u);
    } while (monotonic_ms() - start < ms);
}

static void trunk_request(const char *method, unsigned seq, const char *body) {
    char message[2048];
    const int n = fmt(message, sizeof(message),
        "{} sip:1001@127.0.0.1:{} SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-{}-{}\r\n"
        "From: <sip:1002@127.0.0.1>;tag=pbx-{}\r\nTo: {}\r\nCall-ID: ivr-{}@127.0.0.1\r\n"
        "CSeq: {} {}\r\nContact: <sip:1002@127.0.0.1:{}>\r\nMax-Forwards: 70\r\n"
        "{}{}Content-Length: {}\r\n\r\n{}", method, (unsigned)trunk.signaling.port,
        (unsigned)trunk.source_port, trunk.dialog, method, trunk.dialog, trunk.to, trunk.dialog,
        seq, method, (unsigned)trunk.source_port, trunk.dialog == 2 ? "Privacy: id\r\n" : "",
        *body ? "Content-Type: application/sdp\r\n" : "", strlen(body), body);
    check_true(n > 0 && (size_t)n < sizeof(message));
    check_equal(cnet_datagram_send(&trunk.sip, &trunk.signaling, message, (size_t)n, 0), SALTS_OK);
}

static void trunk_start(const char *token) {
    trunk_socket(&trunk.sip, &trunk.source_port);
    trunk_socket(&trunk.rtp, &trunk.audio_port);
    const gateway_config config = {
        .sip_host = "127.0.0.1", .trunk_host = "127.0.0.1", .trunk_port = trunk.source_port,
        .did = "1001", .dial_number = "1002", .event = unexpected_browser_event,
        .desk = {.control_url = "http://127.0.0.1:17933", .sfu_url = "http://127.0.0.1:17932",
                 .room = "room-42", .participant = {"call-42"}, .token = {token}, .caller_lookup = 1}
    };
    trunk.gateway = gateway_create(&config);
    check_not_null(trunk.gateway);
    trunk.signaling = (cnet_datagram_peer){
        .family = CNET_DATAGRAM_ADDRESS_IPV4, .address = {127,0,0,1}, .port = gateway_sip_port(trunk.gateway)
    };
    trunk.media = trunk.signaling;
}

static void trunk_invite(void) {
    ++trunk.dialog;
    trunk.ringing = trunk.answered = trunk.hung_up = trunk.audible = 0;
    int n = fmt(trunk.to, sizeof(trunk.to), "<sip:1001@127.0.0.1:{}>", (unsigned)trunk.signaling.port);
    check_true(n > 0 && (size_t)n < sizeof(trunk.to));
    char offer[512];
    n = fmt(offer, sizeof(offer),
        "v=0\r\no=pbx 1 1 IN IP4 127.0.0.1\r\ns=Support\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
        "m=audio {} RTP/AVP 0 101\r\na=rtpmap:0 PCMU/8000\r\na=rtpmap:101 telephone-event/8000\r\n"
        "a=fmtp:101 0-15\r\na=sendrecv\r\n", (unsigned)trunk.audio_port);
    check_true(n > 0 && (size_t)n < sizeof(offer));
    trunk_request("INVITE", 1u, offer);
    const uint64_t start = monotonic_ms();
    while (!trunk.answered && monotonic_ms() - start < 15000u) trunk_tick(4u);
    check_true(trunk.ringing && trunk.answered);
    trunk_request("ACK", 1u, "");
}

static void trunk_packet(uint8_t pt, int marker, const uint8_t *payload, size_t size) {
    uint8_t wire[512];
    rtp_packet_t packet;
    const int n = rtp_packet_build(&packet, pt, ++trunk.sequence, trunk.timestamp, 707u + trunk.dialog,
                                   marker, payload, size, wire, sizeof(wire));
    check_true(n > 0);
    check_equal(cnet_datagram_send(&trunk.rtp, &trunk.media, wire, (size_t)n, 0), SALTS_OK);
}

static void trunk_close(void) {
    if (trunk.gateway) check_equal(gateway_destroy(trunk.gateway), 0);
    cnet_datagram *sockets[] = {&trunk.sip, &trunk.rtp};
    for (unsigned i = 0; i < 2; ++i) {
        if (!sockets[i]->impl) continue;
        check_equal(cnet_datagram_stop(sockets[i], 2000u), SALTS_OK);
        check_equal(cnet_datagram_destroy(sockets[i]), SALTS_OK);
    }
    memset(&trunk, 0, sizeof(trunk));
}
#endif
