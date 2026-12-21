#include "turbo_rtp_packet.h"
#include "rtp-payload.h"
#include "sip-agent.h"
#include "sip-digest-auth.h"
#include "sip-header.h"
#include "sip-internal.h"
#include "sip-register-digest.h"
#include "sip-uac-transaction.h"
#include "sip-uas.h"
#include "tinytest.h"
#include "turbo_sdp.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char caller[] = "Alice <sip:alice@127.0.0.1:5060>";
static const char callee[] = "sip:bob@127.0.0.1:5070";
static const char offer[] =
    "v=0\r\n"
    "o=alice 1 1 IN IP4 127.0.0.1\r\n"
    "s=Audio\r\n"
    "c=IN IP4 127.0.0.1\r\n"
    "t=0 0\r\n"
    "m=audio 40000 RTP/AVP 0 8\r\n"
    "a=rtpmap:0 PCMU/8000\r\n"
    "a=rtpmap:8 PCMA/8000\r\n";
static const char answer[] =
    "v=0\r\n"
    "o=bob 2 2 IN IP4 127.0.0.1\r\n"
    "s=Audio\r\n"
    "c=IN IP4 127.0.0.1\r\n"
    "t=0 0\r\n"
    "m=audio 40002 RTP/AVP 0\r\n"
    "a=rtpmap:0 PCMU/8000\r\n"
    "a=sendrecv\r\n";

enum { PCMU_FRAME_BYTES = 160 };

struct captured_rtp {
    unsigned char data[RTP_HEADER_SIZE + PCMU_FRAME_BYTES];
    int size;
    uint32_t timestamp;
    int flags;
    int count;
};

static struct sip_fixture {
    struct sip_agent_t *agent;
    struct sip_uac_transaction_t *transaction;
    struct sip_message_t *reply;
    char wire[UDP_PACKET_SIZE];
    size_t wire_size;
    int sent;
    int replies;
    int status;
    int dialog_confirmed;
    int sdp_result;
    sdp_session_t remote_sdp;
    struct captured_rtp encoded;
    struct captured_rtp decoded;
    void *encoder;
    void *decoder;
} sip;

static void set_up(void)
{
    struct sip_uas_handler_t handlers = {0};
    memset(&sip, 0, sizeof(sip));
    sip.agent = sip_agent_create(&handlers);
}

static void tear_down(void)
{
    struct sip_uac_transaction_t *transaction = sip.transaction;
    if (sip.decoder)
        rtp_payload_decode_destroy(sip.decoder);
    if (sip.encoder)
        rtp_payload_encode_destroy(sip.encoder);
    if (sip.reply)
        sip_message_destroy(sip.reply);

    if (transaction) {
        int linked;
        /* Drain through the real transaction timers without waiting out Timer M. */
        sync_mutex_lock(&transaction->locker);
        linked = transaction->linked;
        if (linked) {
            if (transaction->status <= SIP_UAC_TRANSACTION_PROCEEDING) {
                sip_uac_transaction_timeout(transaction, 1);
            } else {
                sip_uac_stop_timer(sip.agent, transaction, &transaction->timerd);
                sip_uac_transaction_timewait(transaction, 1);
            }
        }
        sync_mutex_unlock(&transaction->locker);
        for (unsigned i = 0; linked && i < 1000; ++i) {
            sleep_ms(1);
            sync_mutex_lock(&transaction->locker);
            linked = transaction->linked;
            sync_mutex_unlock(&transaction->locker);
        }
        sip_uac_transaction_release(transaction);
        check_equal(linked, 0);
    }
    if (sip.agent)
        sip_agent_destroy(sip.agent);
}

static int local_via(void *context, const char *destination, char protocol[16],
                     char local[128], char dns[128])
{
    static const char address[] = "127.0.0.1:5060";
    (void)context;
    (void)destination;
    memcpy(protocol, "TCP", sizeof("TCP"));
    memcpy(local, address, sizeof(address));
    memcpy(dns, address, sizeof(address));
    return 0;
}

static int capture_request(void *context, const void *data, size_t bytes)
{
    struct sip_fixture *fixture = context;
    if (bytes >= sizeof(fixture->wire))
        return -1;
    memcpy(fixture->wire, data, bytes);
    fixture->wire[bytes] = '\0';
    fixture->wire_size = bytes;
    ++fixture->sent;
    return 0;
}

static struct sip_transport_t transport = {local_via, capture_request};

static int on_message_reply(void *context, const struct sip_message_t *reply,
                            struct sip_uac_transaction_t *transaction, int code)
{
    struct sip_fixture *fixture = context;
    if (transaction == fixture->transaction && reply) {
        ++fixture->replies;
        fixture->status = code;
    }
    return 0;
}

static int on_invite_reply(void *context, const struct sip_message_t *reply,
                           struct sip_uac_transaction_t *transaction,
                           struct sip_dialog_t *dialog, const vstr *id, int code)
{
    struct sip_fixture *fixture = context;
    on_message_reply(context, reply, transaction, code);
    if (code == 200 && reply) {
        fixture->dialog_confirmed = dialog && id && id->len > 0;
        fixture->sdp_result = reply->payload && reply->size > 0
            ? sdp_parse(reply->payload, (size_t)reply->size, &fixture->remote_sdp)
            : -1;
    }
    return 0;
}

static void create_ok_reply(void)
{
    sip.reply = sip_message_create(SIP_MESSAGE_REPLY);
    check(sip.reply != NULL);
    check_equal(sip_message_init3(sip.reply, sip.transaction->req, NULL), 0);
    sip.reply->u.s.code = 200;
}

static void check_request(const char *request_line, const char *content_type,
                          const void *body, size_t bytes)
{
    char content_length[64];
    const char *wire_body;
    check_equal(strncmp(sip.wire, request_line, strlen(request_line)), 0);
    if (content_type)
        check(strstr(sip.wire, content_type) != NULL);
    snprintf(content_length, sizeof(content_length), "\r\nContent-Length: %zu\r\n", bytes);
    check(strstr(sip.wire, content_length) != NULL);
    wire_body = strstr(sip.wire, "\r\n\r\n");
    check(wire_body != NULL);
    wire_body += 4;
    check_equal(sip.wire_size - (size_t)(wire_body - sip.wire), bytes);
    if (bytes)
        check_equal(wire_body, body, bytes);
}

static void *allocate_packet(void *context, int bytes)
{
    (void)context;
    return malloc((size_t)bytes);
}

static void release_packet(void *context, void *packet)
{
    (void)context;
    free(packet);
}

static int capture_packet(void *context, const void *data, int bytes,
                          uint32_t timestamp, int flags)
{
    struct captured_rtp *capture = context;
    if (bytes < 0 || (size_t)bytes > sizeof(capture->data))
        return -1;
    memcpy(capture->data, data, (size_t)bytes);
    capture->size = bytes;
    capture->timestamp = timestamp;
    capture->flags = flags;
    ++capture->count;
    return 0;
}

static void check_pcmu_rtp(const sdp_codec_t *codec)
{
    static struct rtp_payload_t callbacks = {allocate_packet, release_packet, capture_packet};
    const uint16_t first_sequence = 300;
    const uint32_t first_timestamp = 8000;
    const uint32_t ssrc = 0x12345678;
    unsigned char frame[PCMU_FRAME_BYTES];

    sip.encoder = rtp_payload_encode_create(codec->payload_type, codec->name,
                                            first_sequence, ssrc, &callbacks, &sip.encoded);
    sip.decoder = rtp_payload_decode_create(codec->payload_type, codec->name, &callbacks, &sip.decoded);
    check(sip.encoder != NULL);
    check(sip.decoder != NULL);

    for (unsigned packet = 0; packet < 2; ++packet) {
        rtp_packet_t header;
        uint32_t timestamp = first_timestamp + packet * (uint32_t)(codec->clock_rate / 50);
        for (unsigned sample = 0; sample < sizeof(frame); ++sample)
            frame[sample] = (unsigned char)(sample + packet);

        check_equal(rtp_payload_encode_input(sip.encoder, frame, sizeof(frame), timestamp), 0);
        check_equal(sip.encoded.count, (int)packet + 1);
        check_equal(rtp_packet_parse(&header, sip.encoded.data, sip.encoded.size), 0);
        check_equal((int)header.header.version, RTP_VERSION);
        check_equal((int)header.header.payload_type, codec->payload_type);
        check_equal((unsigned)header.header.sequence, first_sequence + packet);
        check_equal(header.header.ssrc, ssrc);
        check_equal(header.header.timestamp, timestamp);
        check_equal(header.payload_len, PCMU_FRAME_BYTES);

        check_equal(rtp_payload_decode_input(sip.decoder, sip.encoded.data, sip.encoded.size), 1);
        check_equal(sip.decoded.count, (int)packet + 1);
        check_equal(sip.decoded.timestamp, timestamp);
        check_equal(sip.decoded.flags, 0);
        check_equal(sip.decoded.size, PCMU_FRAME_BYTES);
        check_equal(sip.decoded.data, frame, sizeof(frame));
    }
}

static struct sip_message_t *make_register_request(const char *auth1, const char *auth2)
{
    struct sip_message_t *req = sip_message_create(SIP_MESSAGE_REQUEST);
    check(req != NULL);
    check_equal(sip_message_init(req, SIP_METHOD_REGISTER, "sip:registrar.example.com",
                                 "sip:alice@registrar.example.com",
                                 "sip:alice@registrar.example.com"), 0);
    if (auth1)
        check_equal(sip_message_add_header(req, "Authorization", auth1), 0);
    if (auth2)
        check_equal(sip_message_add_header(req, "Authorization", auth2), 0);
    return req;
}

struct uas_probe {
    int fail_callback;
    int sends;
    int acks;
    char reply_wire[UDP_PACKET_SIZE];
    int reply_size;
};

static int uas_probe_send(void *param, const vstr *protocol, const vstr *url,
                          const vstr *received, int rport, const void *data, int bytes)
{
    struct uas_probe *probe = param;
    (void)protocol; (void)url; (void)received; (void)rport;
    ++probe->sends;
    if (bytes > 0 && bytes < (int)sizeof(probe->reply_wire)) {
        memcpy(probe->reply_wire, data, (size_t)bytes);
        probe->reply_wire[bytes] = '\0';
        probe->reply_size = bytes;
    }
    return 0;
}

static int uas_probe_oninvite(void *param, const struct sip_message_t *req,
                              struct sip_uas_transaction_t *t, struct sip_dialog_t *redialog,
                              const vstr *id, const void *data, int bytes)
{
    struct uas_probe *probe = param;
    (void)req; (void)redialog; (void)id; (void)data; (void)bytes;
    if (probe->fail_callback)
        return -EIO;
    return sip_uas_reply(t, 200, NULL, 0, param);
}

static int uas_probe_onack(void *param, const struct sip_message_t *req,
                           struct sip_uas_transaction_t *t, struct sip_dialog_t *dialog,
                           const vstr *id, int code, const void *data, int bytes)
{
    struct uas_probe *probe = param;
    (void)req; (void)t; (void)dialog; (void)id; (void)data; (void)bytes;
    if (code == 200)
        ++probe->acks;
    return 0;
}

static int uas_probe_onmessage(void *param, const struct sip_message_t *req,
                               struct sip_uas_transaction_t *t, const void *data, int bytes)
{
    struct uas_probe *probe = param;
    (void)req; (void)t; (void)data; (void)bytes;
    return probe->fail_callback ? -EIO : sip_uas_reply(t, 200, NULL, 0, param);
}

spec("sip_uac") {
    before_each() { set_up(); }
    after_each() { tear_down(); }

    it("uses UDP Content-Length to bound an opaque payload and rejects truncation") {
        static const char wire[] =
            "SIP/2.0 200 OK\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bK1234\r\n"
            "From: <sip:alice@127.0.0.1>;tag=alice\r\n"
            "To: <sip:bob@127.0.0.1>;tag=bob\r\n"
            "Call-ID: test@127.0.0.1\r\nCSeq: 17 MESSAGE\r\n"
            "Content-Type: application/octet-stream\r\nl:\r\n\t3\r\n\r\n"
            "X\0Yextra";
        static const char body[] = "X\0Y";
        char invalid[sizeof(wire)];
        sip.reply = sip_message_parse_datagram(wire, sizeof(wire) - 1);
        check(sip.reply != NULL);
        check_equal(sip.reply->u.s.code, 200);
        check_equal(sip.reply->size, 3);
        check_equal(sip.reply->payload, body, 3u);
        check(sip_message_parse_datagram(wire, sizeof(wire) - sizeof("Yextra")) == NULL);
        memcpy(invalid, wire, sizeof(wire));
        invalid[4] = '\0';
        check(sip_message_parse_datagram(invalid, sizeof(invalid) - 1) == NULL);
    };

    it("finds a reliable-transport frame across a split header with another message after it") {
        static const char header[] = "SIP/2.0 200 OK\r\nl:\r\n\t3\r\n\r\n";
        static const char stream[] = "SIP/2.0 200 OK\r\nl:\r\n\t3\r\n\r\nX\0Y"
                                     "SIP/2.0 100 Trying\r\nContent-Length: 0\r\n\r\n";
        const int first_size = (int)sizeof(header) - 1 + 3;
        check_equal(sip_message_stream_size(stream, sizeof(header) - 2), 0);
        check_equal(sip_message_stream_size(stream, sizeof(header) - 1), first_size);
        check_equal(sip_message_stream_size(stream, sizeof(stream) - 1), first_size);
        check_equal(sip_message_stream_size(stream + first_size, sizeof(stream) - 1 - first_size),
                    (int)sizeof(stream) - 1 - first_size);
    };

    it("sends a UTF-8 MESSAGE and accepts only its matching response") {
        static const char body[] = "hello \xe4\xbd\xa0\xe5\xa5\xbd";
        static const char destination[] =
            "<sip:bob@127.0.0.1:5070;transport=tcp;method=MESSAGE?subject=hello>";
        uint32_t sequence;
        check(sip.agent != NULL);
        sip.transaction = sip_uac_message(sip.agent, caller, destination, on_message_reply, &sip);
        check(sip.transaction != NULL);
        check_equal(sip_uac_add_header(sip.transaction, "Content-Type", "text/plain; charset=utf-8"), 0);
        check_equal(sip_uac_send(sip.transaction, body, sizeof(body) - 1, &transport, &sip), 0);
        check_equal(sip.sent, 1);
        check_request("MESSAGE sip:bob@127.0.0.1:5070;transport=tcp SIP/2.0\r\n",
                      "\r\nContent-Type: text/plain; charset=utf-8\r\n", body, sizeof(body) - 1);

        create_ok_reply();
        sequence = sip.reply->cseq.id;
        sip.reply->cseq.id = sequence + 1;
        check_equal(sip_agent_input(sip.agent, sip.reply, NULL), 0);
        check_equal(sip.replies, 0);
        sip.reply->cseq.id = sequence;
        check_equal(sip_agent_input(sip.agent, sip.reply, NULL), 0);
        check_equal(sip.replies, 1);
        check_equal(sip.status, 200);
    };

    it("ACKs the INVITE and round-trips PCMU RTP selected by the SDP answer") {
        const sdp_media_t *audio;
        const sdp_codec_t *codec;
        char ack_cseq[64];
        check(sip.agent != NULL);
        sip.transaction = sip_uac_invite(sip.agent, caller, callee, on_invite_reply, &sip);
        check(sip.transaction != NULL);
        check_equal(sip_uac_add_header(sip.transaction, "Content-Type", "application/sdp"), 0);
        check_equal(sip_uac_send(sip.transaction, offer, sizeof(offer) - 1, &transport, &sip), 0);
        check_request("INVITE sip:bob@127.0.0.1:5070 SIP/2.0\r\n",
                      "\r\nContent-Type: application/sdp\r\n", offer, sizeof(offer) - 1);

        create_ok_reply();
        check_equal(sip_message_add_header(sip.reply, "Contact", "<sip:bob@127.0.0.1:5071>"), 0);
        check_equal(sip_message_add_header(sip.reply, "Content-Type", "application/sdp"), 0);
        sip.reply->payload = answer;
        sip.reply->size = sizeof(answer) - 1;
        check_equal(sip_agent_input(sip.agent, sip.reply, NULL), 0);
        check_equal(sip.replies, 1);
        check_equal(sip.status, 200);
        check_equal(sip.dialog_confirmed, 1);
        check_equal(sip.sdp_result, 0);
        check_equal(sip.remote_sdp.media_count, 1);
        audio = &sip.remote_sdp.media[0];
        check_equal(audio->type, SDP_MEDIA_AUDIO);
        check_equal((int)audio->port, 40002);
        check_equal(audio->protocol, "RTP/AVP");
        check_equal(audio->direction, SDP_DIRECTION_SENDRECV);
        check_equal(audio->codec_count, 1);
        codec = &audio->codecs[0];
        check_equal(codec->name, "PCMU");
        check_equal(codec->payload_type, 0);
        check_equal(codec->clock_rate, 8000);
        check_equal(codec->channels, 1);

        check_equal(sip_uac_ack(sip.transaction, NULL, 0, NULL), 0);
        check_equal(sip.sent, 2);
        check_request("ACK sip:bob@127.0.0.1:5071 SIP/2.0\r\n", NULL, NULL, 0);
        snprintf(ack_cseq, sizeof(ack_cseq), "\r\nCSeq: %u ACK\r\n", (unsigned)sip.reply->cseq.id);
        check(strstr(sip.wire, ack_cseq) != NULL);

        check_pcmu_rtp(codec);
    };

    it("verifies REGISTER Digest headers and prevents username enumeration on stale nonces") {
        struct sip_register_digest digest = {0};
        char header[1024];
        uint32_t count = 99;
        sip_register_auth_t auth = {
            .username = "alice", .realm = "registrar.example.com",
            .nonce = "fresh-nonce", .password = "secret",
            .algorithm = SIP_REGISTER_AUTH_SHA256, .qop_auth = 1
        };

        digest.algorithm = SIP_DIGEST_SHA256;
        strcpy(digest.realm, auth.realm);
        strcpy(digest.nonce, auth.nonce);
        digest.qop = 1;
        check_equal(sip_digest_write(&digest, auth.username, vstr_from_cstr(SIP_METHOD_REGISTER),
                                     auth.password, "sip:registrar.example.com",
                                     header, sizeof(header)), 0);

        struct sip_message_t *req = make_register_request(header, NULL);
        check_equal(sip_register_verify_digest(req, &auth, &count), 0);
        check_equal(count, 1u);

        /* Empty auth configuration fields must be rejected with -EINVAL. */
        sip_register_auth_t bad = auth;
        bad.username = "";
        check_equal(sip_register_verify_digest(req, &bad, &count), -EINVAL);
        bad = auth; bad.realm = "";
        check_equal(sip_register_verify_digest(req, &bad, &count), -EINVAL);
        bad = auth; bad.nonce = "";
        check_equal(sip_register_verify_digest(req, &bad, &count), -EINVAL);
        bad = auth; bad.password = "";
        check_equal(sip_register_verify_digest(req, &bad, &count), -EINVAL);

        /* Duplicate Authorization headers must be rejected. */
        check_equal(sip_message_add_header(req, "Authorization", header), 0);
        check_equal(sip_register_verify_digest(req, &auth, &count), -EACCES);
        sip_message_destroy(req);

        /* Valid legacy MD5 without qop. */
        memset(&digest, 0, sizeof(digest));
        digest.algorithm = SIP_DIGEST_MD5;
        strcpy(digest.realm, auth.realm);
        strcpy(digest.nonce, auth.nonce);
        digest.qop = 0;
        check_equal(sip_digest_write(&digest, auth.username, vstr_from_cstr(SIP_METHOD_REGISTER),
                                     auth.password, "sip:registrar.example.com",
                                     header, sizeof(header)), 0);
        sip_register_auth_t md5_auth = auth;
        md5_auth.algorithm = SIP_REGISTER_AUTH_MD5;
        md5_auth.qop_auth = 0;
        req = make_register_request(header, NULL);
        count = 77;
        check_equal(sip_register_verify_digest(req, &md5_auth, &count), 0);
        check_equal(count, 0u);
        /* qop mismatch: server requires qop_auth=1 while header omits qop. */
        md5_auth.qop_auth = 1;
        check_equal(sip_register_verify_digest(req, &md5_auth, &count), -EACCES);
        sip_message_destroy(req);

        /* Stale nonce must return -EAGAIN before checking username/realm/qop. */
        req = make_register_request(
            "Digest username=\"unknown\", realm=\"wrong\", nonce=\"stale-nonce\", "
            "uri=\"sip:wrong.example\", response=\"00\", algorithm=MD5", NULL);
        check_equal(sip_register_verify_digest(req, &auth, &count), -EAGAIN);
        sip_message_destroy(req);

        /* nc=00000000 must be rejected. */
        req = make_register_request(
            "Digest username=\"alice\", realm=\"registrar.example.com\", nonce=\"fresh-nonce\", "
            "uri=\"sip:registrar.example.com\", response=\"0000000000000000000000000000000000000000000000000000000000000000\", "
            "algorithm=SHA-256, qop=auth, nc=00000000, cnonce=\"abcdef\"", NULL);
        check_equal(sip_register_verify_digest(req, &auth, &count), -EACCES);
        sip_message_destroy(req);

        /* userhash=true must be rejected. */
        req = make_register_request(
            "Digest username=\"alice\", realm=\"registrar.example.com\", nonce=\"fresh-nonce\", "
            "uri=\"sip:registrar.example.com\", response=\"0000000000000000000000000000000000000000000000000000000000000000\", "
            "algorithm=SHA-256, qop=auth, nc=00000001, cnonce=\"abcdef\", userhash=true", NULL);
        check_equal(sip_register_verify_digest(req, &auth, &count), -EACCES);
        sip_message_destroy(req);

        /* qop mismatch: server disables qop while header supplies qop=auth. */
        sip_register_auth_t no_qop_sha = auth;
        no_qop_sha.qop_auth = 0;
        req = make_register_request(
            "Digest username=\"alice\", realm=\"registrar.example.com\", nonce=\"fresh-nonce\", "
            "uri=\"sip:registrar.example.com\", response=\"0000000000000000000000000000000000000000000000000000000000000000\", "
            "algorithm=SHA-256, qop=auth, nc=00000001, cnonce=\"abcdef\"", NULL);
        check_equal(sip_register_verify_digest(req, &no_qop_sha, &count), -EACCES);
        sip_message_destroy(req);
    };

    it("sends INVITE safely when From URI has no userinfo or empty username") {
        struct sip_uri_t empty_user_uri;
        vstr user = {0};
        const char *empty_user = "sip:@127.0.0.1:5060";
        check_equal(sip_header_uri(empty_user, empty_user + strlen(empty_user), &empty_user_uri), 0);
        check(sip_uri_username(&empty_user_uri, &user) != 0);
        sip_uri_free(&empty_user_uri);

        sip.transaction = sip_uac_invite(sip.agent, "<sip:127.0.0.1:5060>", callee, on_invite_reply, &sip);
        check(sip.transaction != NULL);
        check_equal(sip_uac_send(sip.transaction, NULL, 0, &transport, &sip), 0);
        check_equal(sip.sent, 1);
        check(strstr(sip.wire, "\r\nContact: <sip:127.0.0.1:5060>\r\n") != NULL);

        /* Clean up first transaction and test empty username before '@'. */
        sip_uac_transaction_abort(sip.transaction);
        sip_uac_transaction_release(sip.transaction);
        sip.transaction = NULL;

        sip.transaction = sip_uac_invite(sip.agent, "<sip:@127.0.0.1:5060>", callee, on_invite_reply, &sip);
        check(sip.transaction != NULL);
        check_equal(sip_uac_send(sip.transaction, NULL, 0, &transport, &sip), 0);
        check_equal(sip.sent, 2);
        check(strstr(sip.wire, "\r\nContact: <sip:127.0.0.1:5060>\r\n") != NULL);
    };

    it("terminates UAS transactions immediately when callback fails without replying") {
        struct uas_probe probe = {.fail_callback = 1};
        struct sip_uas_handler_t handlers = {
            .send = uas_probe_send, .oninvite = uas_probe_oninvite, .onmessage = uas_probe_onmessage
        };
        check(sip_agent_create(NULL) == NULL);
        struct sip_agent_t *uas = sip_agent_create_owner(&handlers);
        check(uas != NULL);

        static const char invite_wire[] =
            "INVITE sip:bob@127.0.0.1:5070 SIP/2.0\r\n"
            "Via: SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bKfailinv\r\n"
            "From: <sip:alice@127.0.0.1>;tag=a1\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: fail-invite@test\r\n"
            "CSeq: 1 INVITE\r\n"
            "Contact: <sip:alice@127.0.0.1:5060>\r\n"
            "Max-Forwards: 70\r\n"
            "Content-Length: 0\r\n\r\n";
        struct sip_message_t *inv = sip_message_parse_datagram(invite_wire, sizeof(invite_wire) - 1);
        check(inv != NULL);
        check_equal(sip_agent_input(uas, inv, &probe), -EIO);
        sip_message_destroy(inv);
        check_equal(vec_size(&uas->uas), 0u);
        check(uas->deadlines == NULL);

        static const char msg_wire[] =
            "MESSAGE sip:bob@127.0.0.1:5070 SIP/2.0\r\n"
            "Via: SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bKfailmsg\r\n"
            "From: <sip:alice@127.0.0.1>;tag=a2\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: fail-msg@test\r\n"
            "CSeq: 1 MESSAGE\r\n"
            "Max-Forwards: 70\r\n"
            "Content-Length: 0\r\n\r\n";
        struct sip_message_t *msg = sip_message_parse_datagram(msg_wire, sizeof(msg_wire) - 1);
        check(msg != NULL);
        check_equal(sip_agent_input(uas, msg, &probe), -EIO);
        sip_message_destroy(msg);
        check_equal(vec_size(&uas->uas), 0u);
        check(uas->deadlines == NULL);

        check_equal(sip_agent_destroy(uas), 0);
    };

    it("rejects oversized SIP message serialization with -E2BIG") {
        struct sip_message_t *msg = sip_message_create(SIP_MESSAGE_REQUEST);
        uint8_t tiny[32];
        uint8_t exact[512];
        char payload[600];
        struct sip_event_t evt;
        struct sip_substate_t sub;
        char small_hdr[4];
        const char *evt_s = "presence;id=abcdef";
        const char *sub_s = "active;expires=3600";

        memset(payload, 'A', sizeof(payload));
        check(msg != NULL);
        check_equal(sip_message_init(msg, SIP_METHOD_MESSAGE, callee, caller, callee), 0);
        check_equal(sip_message_add_header(msg, "Via", "SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bK1"), 0);
        check_equal(sip_message_write(msg, tiny, 0), -E2BIG);
        check_equal(sip_message_write(msg, tiny, (int)sizeof(tiny)), -E2BIG);

        msg->payload = payload;
        msg->size = (int)sizeof(payload);
        check_equal(sip_message_write(msg, exact, (int)sizeof(exact)), -E2BIG);
        sip_message_destroy(msg);

        check_equal(sip_header_event(evt_s, evt_s + strlen(evt_s), &evt), 0);
        check_equal(sip_event_write(&evt, small_hdr, small_hdr + sizeof(small_hdr)), (int)sizeof(small_hdr));
        sip_event_free(&evt);

        check_equal(sip_header_substate(sub_s, sub_s + strlen(sub_s), &sub), 0);
        check_equal(sip_substate_write(&sub, small_hdr, small_hdr + sizeof(small_hdr)), (int)sizeof(small_hdr));
        sip_substate_free(&sub);
    };

    it("compares SIP URIs symmetrically and case-insensitively per RFC 3261") {
        struct sip_uri_t a, b;
        const char *s1 = "SIP:alice@AtLanTa.CoM;Transport=TCP;Maddr=Example.COM";
        const char *s2 = "sip:alice@atlanta.com;maddr=example.com;transport=tcp";
        check_equal(sip_header_uri(s1, s1 + strlen(s1), &a), 0);
        check_equal(sip_header_uri(s2, s2 + strlen(s2), &b), 0);
        check_equal(sip_uri_equal(&a, &b), 1);
        check_equal(sip_uri_equal(&b, &a), 1);
        sip_uri_free(&a);
        sip_uri_free(&b);

        s1 = "sip:bob@biloxi.com;transport=udp";
        s2 = "sip:bob@biloxi.com";
        check_equal(sip_header_uri(s1, s1 + strlen(s1), &a), 0);
        check_equal(sip_header_uri(s2, s2 + strlen(s2), &b), 0);
        check_equal(sip_uri_equal(&a, &b), 0);
        check_equal(sip_uri_equal(&b, &a), 0);
        sip_uri_free(&a);
        sip_uri_free(&b);

        s1 = "sip:Alice@biloxi.com";
        s2 = "sip:alice@biloxi.com";
        check_equal(sip_header_uri(s1, s1 + strlen(s1), &a), 0);
        check_equal(sip_header_uri(s2, s2 + strlen(s2), &b), 0);
        check_equal(sip_uri_equal(&a, &b), 0);
        check_equal(sip_uri_equal(&b, &a), 0);
        sip_uri_free(&a);
        sip_uri_free(&b);
    };

    it("parses comma-separated Via headers without overrun and rejects empty Event/Substate") {
        struct sip_vias_t vias = {0};
        struct sip_event_t evt = {0};
        struct sip_substate_t sub = {0};
        const char *via_s = "SIP/2.0/UDP first.example:5060,SIP/2.0/TCP second.example:5061;branch=z9hG4bK2";
        sip_vias_init(&vias);
        check_equal(sip_header_vias(via_s, via_s + strlen(via_s), &vias), 0);
        check_equal(sip_vias_count(&vias), 2);
        check_equal(sip_sv_compare_cstr(&sip_vias_get(&vias, 0)->host, "first.example:5060"), 0);
        check_equal(sip_sv_compare_cstr(&sip_vias_get(&vias, 1)->transport, "TCP"), 0);
        check_equal(sip_sv_compare_cstr(&sip_vias_get(&vias, 1)->host, "second.example:5061"), 0);
        check_equal(sip_sv_compare_cstr(&sip_vias_get(&vias, 1)->branch, "z9hG4bK2"), 0);
        sip_vias_free(&vias);

        const char *bad_evt1 = ";id=1";
        const char *bad_evt2 = "   ";
        const char *bad_sub1 = ";expires=10";
        const char *bad_sub2 = "  ";
        check(sip_header_event(NULL, NULL, &evt) != 0);
        check(sip_header_event(bad_evt1, bad_evt1 + 5, &evt) != 0);
        check(sip_header_event(bad_evt2, bad_evt2 + 3, &evt) != 0);
        check(sip_header_substate(NULL, NULL, &sub) != 0);
        check(sip_header_substate(bad_sub1, bad_sub1 + 11, &sub) != 0);
        check(sip_header_substate(bad_sub2, bad_sub2 + 2, &sub) != 0);
    };

    it("accepts ACK with Max-Forwards 0 without sending 483") {
        struct uas_probe probe = {0};
        struct sip_uas_handler_t handlers = {
            .send = uas_probe_send, .oninvite = uas_probe_oninvite, .onack = uas_probe_onack
        };
        struct sip_agent_t *uas = sip_agent_create_owner(&handlers);
        check(uas != NULL);

        static const char invite_wire[] =
            "INVITE sip:bob@127.0.0.1:5070 SIP/2.0\r\n"
            "Via: SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bKackmf0\r\n"
            "From: <sip:alice@127.0.0.1>;tag=alice1\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: ack-mf0@test\r\n"
            "CSeq: 1 INVITE\r\n"
            "Contact: <sip:alice@127.0.0.1:5060>\r\n"
            "Max-Forwards: 70\r\n"
            "Content-Length: 0\r\n\r\n";
        struct sip_message_t *inv = sip_message_parse_datagram(invite_wire, sizeof(invite_wire) - 1);
        check(inv != NULL);
        check_equal(sip_agent_input(uas, inv, &probe), 0);
        sip_message_destroy(inv);
        check_equal(probe.sends, 1);

        struct sip_message_t *ok = sip_message_parse_datagram(probe.reply_wire, (size_t)probe.reply_size);
        check(ok != NULL);
        check_equal(ok->u.s.code, 200);
        check(ok->to.tag.len > 0);

        char ack_wire[512];
        int ack_len = snprintf(ack_wire, sizeof(ack_wire),
            "ACK sip:bob@127.0.0.1:5070 SIP/2.0\r\n"
            "Via: SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bKackmf0-2\r\n"
            "From: <sip:alice@127.0.0.1>;tag=alice1\r\n"
            "To: <sip:bob@127.0.0.1>;tag=%.*s\r\n"
            "Call-ID: ack-mf0@test\r\n"
            "CSeq: 1 ACK\r\n"
            "Max-Forwards: 0\r\n"
            "Content-Length: 0\r\n\r\n",
            (int)ok->to.tag.len, ok->to.tag.data);
        sip_message_destroy(ok);
        check(ack_len > 0 && (size_t)ack_len < sizeof(ack_wire));

        struct sip_message_t *ack = sip_message_parse_datagram(ack_wire, (size_t)ack_len);
        check(ack != NULL);
        check_equal(sip_agent_input(uas, ack, &probe), 0);
        sip_message_destroy(ack);
        check_equal(probe.acks, 1);
        check_equal(probe.sends, 1);

        sip_agent_abort_transactions(uas);
        check_equal(sip_agent_destroy(uas), 0);
    };
}
