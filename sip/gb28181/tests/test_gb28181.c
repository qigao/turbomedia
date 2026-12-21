#include "tinytest.h"
#include "gb28181.h"
#include "device.h"
#include "preview_udp.h"
#include "registrar.h"
#include "registry.h"
#include "sip-dialog.h"
#include "sip-message.h"
#include "sip-registration.h"
#include "sip-transport.h"
#include "sip-uas.h"
#include <core/fmt.h>
#include <core/platform.h>
#include <crypto/sha256.h>
#include <errno.h>
#include <string.h>
#include <threads/threads.h>

#define PLATFORM_ID "34020000002000000001"
#define DEVICE_ID   "34020000001110000001"
#define CHANNEL_ID  "34020000001320000001"
#define CHANNEL_2   "34020000001320000002"
#define CHANNEL_3   "34020000001320000003"
#define CHANNEL_4   "34020000001320000004"
#define PLATFORM_URI "sip:" PLATFORM_ID "@127.0.0.1:5060"
#define DEVICE_URI "sip:" DEVICE_ID "@127.0.0.1:5061"
#define CHANNEL_URI "sip:" CHANNEL_ID "@127.0.0.1:5061"

static const gb28181_live_sdp_t offer = {PLATFORM_ID, "127.0.0.1", 30000, 96, 20001234, 0};
static const gb28181_live_sdp_t answer = {DEVICE_ID, "127.0.0.1", 40000, 96, 20001234, 1};

struct packet {
    char data[SIP_DATAGRAM_MAX_BYTES];
    size_t size;
};

static struct {
    struct sip_agent_t* platform;
    struct sip_agent_t* device;
    struct sip_uac_transaction_t* transaction;
    struct sip_dialog_t* dialog;
    sip_registration_t* registration;
    gb28181_device_t* endpoint;
    gb28181_registrar_t* registrar;
    gb28181_preview_udp_t* media_rx;
    gb28181_preview_udp_t* media_tx;
    struct packet request;
    struct packet response;
    gb28181_manscdp_t received;
    gb28181_live_sdp_t remote;
    gb28181_live_sdp_t local_offer;
    gb28181_live_sdp_t local_answer;
    gb28181_live_sdp_t remote_offer;
    gb28181_live_subject_t subject;
    int code;
    int result;
    int acks;
    int byes;
    int admit_registration;
    int registration_callbacks;
    uint64_t register_route;
    unsigned pictures;
    uint64_t now;
} fixture;

static gb28181_registry_t* registry;

static const uint8_t preview_picture[] = {
    0, 0, 0, 1, 0x09, 0xf0, 0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x0a,
    0, 0, 0, 1, 0x68, 0xce, 0x0f, 0xc8, 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x27
};

static int on_picture(void* context, const gb28181_preview_frame_t* frame)
{
    (void)context;
    if (frame->bytes != sizeof(preview_picture) || !frame->keyframe || frame->pts != 3600 ||
        memcmp(frame->annexb, preview_picture, sizeof(preview_picture))) return -EBADMSG;
    ++fixture.pictures;
    return 0;
}

static int via(void* context, const char* destination, char protocol[16], char local[128], char dns[128])
{
    (void)context;
    (void)destination;
    memcpy(protocol, "TCP", sizeof("TCP"));
    memcpy(local, "127.0.0.1:5060", sizeof("127.0.0.1:5060"));
    memcpy(dns, local, sizeof("127.0.0.1:5060"));
    return 0;
}

static int capture_packet(void* context, const void* data, size_t size)
{
    struct packet* packet = context;
    if (size >= sizeof(packet->data)) return -E2BIG;
    memcpy(packet->data, data, size);
    packet->data[size] = 0;
    packet->size = size;
    return 0;
}

static int send_reply(void* context, const vstr* protocol, const vstr* url,
                      const vstr* received, int rport, const void* data, int size)
{
    (void)context; (void)protocol; (void)url; (void)received; (void)rport;
    return capture_packet(&fixture.response, data, (size_t)size);
}

static int on_message(void* context, const struct sip_message_t* request,
                      struct sip_uas_transaction_t* tx, const void* data, int size)
{
    (void)data; (void)size;
    if (fixture.endpoint) {
        vstr target;
        if (!sip_uri_username(&request->u.c.uri, &target) && vstr_eq(target, vstr_from_cstr(DEVICE_ID)))
            return gb28181_device_reply_message(fixture.endpoint, request, tx, context);
        return gb28181_registry_reply_message(registry, request, tx, 1, fixture.now, context);
    }
    fixture.result = gb28181_read_message(request, &fixture.received);
    return sip_uas_reply(tx, fixture.result ? 400 : 200, NULL, 0, context);
}

static int on_register(void* context, const struct sip_message_t* request,
                       struct sip_uas_transaction_t* tx, const char* user,
                       const char* location, int expires)
{
    (void)user; (void)location; (void)expires;
    ++fixture.registration_callbacks;
    uint64_t route = fixture.register_route ? fixture.register_route : 1;
    if (fixture.registrar)
        return gb28181_registrar_reply(fixture.registrar, request, tx, route, fixture.now, context);
    return gb28181_registry_reply_register(registry, request, tx,
        fixture.admit_registration ? DEVICE_ID : NULL, route, fixture.now, context);
}

static int on_invite(void* context, const struct sip_message_t* request,
                     struct sip_uas_transaction_t* tx, struct sip_dialog_t* redialog,
                     const vstr* id, const void* data, int size)
{
    (void)redialog; (void)id; (void)data; (void)size;
    int result = gb28181_read_invite(request, &fixture.subject, &fixture.remote_offer);
    if (result) return sip_uas_reply(tx, 488, NULL, 0, context);
    return gb28181_reply_invite(tx, &fixture.remote_offer, &fixture.local_answer, context);
}

static int on_ack(void* context, const struct sip_message_t* request,
                  struct sip_uas_transaction_t* tx, struct sip_dialog_t* dialog,
                  const vstr* id, int code, const void* data, int size)
{
    (void)context; (void)request; (void)tx; (void)dialog; (void)id; (void)data; (void)size;
    if (request && dialog && code == 200) ++fixture.acks;
    return 0;
}

static int on_reply(void* context, const struct sip_message_t* reply,
                    struct sip_uac_transaction_t* tx, int code)
{
    (void)context; (void)reply; (void)tx;
    fixture.code = code;
    return 0;
}

static int on_bye(void* context, const struct sip_message_t* request,
                  struct sip_uas_transaction_t* tx, const vstr* id)
{
    (void)request; (void)id;
    ++fixture.byes;
    return sip_uas_reply(tx, 200, NULL, 0, context);
}

static int on_answer(void* context, const struct sip_message_t* reply,
                     struct sip_uac_transaction_t* tx, struct sip_dialog_t* dialog,
                     const vstr* id, int code)
{
    (void)context; (void)tx; (void)id;
    fixture.code = code;
    fixture.result = gb28181_read_answer(reply, &fixture.local_offer, &fixture.remote);
    if (!fixture.result && dialog && !fixture.dialog) {
        sip_dialog_addref(dialog);
        fixture.dialog = dialog;
    }
    return 0;
}

static int deliver(struct sip_agent_t* agent, const struct packet* packet)
{
    struct sip_message_t* parsed = sip_message_parse_datagram(packet->data, packet->size);
    if (!parsed) return -EINVAL;
    int result = sip_agent_input(agent, parsed, &fixture);
    sip_message_destroy(parsed);
    return result;
}

static int extract_nonce(const char* response, char* out, size_t capacity)
{
    const char* start = strstr(response, "nonce=\"");
    if (!start) return 0;
    start += sizeof("nonce=\"") - 1;
    const char* end = strchr(start, '"');
    if (!end || (size_t)(end - start) >= capacity) return 0;
    memcpy(out, start, (size_t)(end - start));
    out[end - start] = 0;
    return 1;
}

static int sha256_hex(const char* text, char out[65])
{
    uint8_t digest[SALTS_CRYPTO_SHA256_DIGEST_SIZE];
    if (salts_crypto_sha256(text, strlen(text), digest) != SALTS_CRYPTO_OK) return 0;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 15u];
    }
    out[64] = 0;
    return 1;
}

static int make_sha256_auth_header(const char* username, const char* realm, const char* password,
                                   const char* uri, const char* nonce, const char* nc,
                                   const char* cnonce, char* out, size_t capacity)
{
    char input[512], a1[65], a2[65], response[65];
    int n = fmt(input, sizeof(input), "{}:{}:{}", username, realm, password);
    if (n <= 0 || (size_t)n >= sizeof(input) || !sha256_hex(input, a1)) return 0;
    n = fmt(input, sizeof(input), "REGISTER:{}", uri);
    if (n <= 0 || (size_t)n >= sizeof(input) || !sha256_hex(input, a2)) return 0;
    n = fmt(input, sizeof(input), "{}:{}:{}:{}:auth:{}", a1, nonce, nc, cnonce, a2);
    if (n <= 0 || (size_t)n >= sizeof(input) || !sha256_hex(input, response)) return 0;
    n = fmt(out, capacity,
            "Digest username=\"{}\", realm=\"{}\", nonce=\"{}\", uri=\"{}\", "
            "response=\"{}\", algorithm=SHA-256, qop=auth, nc={}, cnonce=\"{}\"",
            username, realm, nonce, uri, response, nc, cnonce);
    return n > 0 && (size_t)n < capacity;
}

static int make_register_packet(struct packet* out, const char* device_id, const char* call_id,
                                unsigned cseq, const char* branch, const char* expires,
                                const char* authorization)
{
    char auth_line[768] = "";
    if (authorization) {
        int an = fmt(auth_line, sizeof(auth_line), "Authorization: {}\r\n", authorization);
        if (an <= 0 || (size_t)an >= sizeof(auth_line)) return 0;
    }
    int n = fmt(out->data, sizeof(out->data),
                "REGISTER " PLATFORM_URI " SIP/2.0\r\n"
                "Via: SIP/2.0/TCP 127.0.0.1:5061;branch=z9hG4bK{}\r\n"
                "Max-Forwards: 70\r\n"
                "From: <sip:{}@127.0.0.1:5061>;tag=t1\r\n"
                "To: <sip:{}@127.0.0.1:5061>\r\n"
                "Call-ID: {}\r\n"
                "CSeq: {} REGISTER\r\n"
                "Contact: <sip:{}@127.0.0.1:5061>\r\n"
                "Expires: {}\r\n"
                "{}"
                "Content-Length: 0\r\n\r\n",
                branch, device_id, device_id, call_id, cseq, device_id, expires, auth_line);
    if (n <= 0 || (size_t)n >= sizeof(out->data)) return 0;
    out->size = (size_t)n;
    return 1;
}

spec("GB28181 signaling") {
    group("wire data") {
        it("decodes a paged catalog and preserves UTF-8 names and entity text") {
            const char response[] =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<Response><CmdType>Catalog</CmdType><SN>21</SN><DeviceID>" DEVICE_ID
                "</DeviceID><SumNum>32</SumNum><DeviceList Num=\"1\"><Item><DeviceID>" CHANNEL_ID
                "</DeviceID><Name>\xe5\x85\xa5\xe5\x8f\xa3 &amp; 1</Name><Status>ON</Status>"
                "</Item></DeviceList></Response>";
            gb28181_manscdp_t parsed = {0};
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(response), &parsed), 0);
            check_equal(parsed.command, GB28181_CATALOG_RESPONSE);
            check_equal(parsed.total, 32u);
            check_equal(parsed.count, 1u);
            check_equal(parsed.channels[0].name, "\xe5\x85\xa5\xe5\x8f\xa3 & 1");
            tstr body = NULL;
            check_equal(gb28181_manscdp_write(&parsed, &body), 0);
            int escaped = strstr(body, "&amp;") != NULL;
            tstr_free(body);
            check_true(escaped);
        }
        it("accepts a GB2312 declaration with Chinese catalog names") {
            const char response[] =
                "<?xml version=\"1.0\" encoding=\"GB2312\"?>"
                "<Response><CmdType>Catalog</CmdType><SN>21</SN><DeviceID>" DEVICE_ID
                "</DeviceID><SumNum>1</SumNum><DeviceList Num=\"1\"><Item><DeviceID>" CHANNEL_ID
                "</DeviceID><Name>\xc8\xeb\xbf\xda</Name><Status>OFF</Status></Item></DeviceList></Response>";
            gb28181_manscdp_t parsed = {0};
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(response), &parsed), 0);
            check_equal(parsed.channels[0].name, "\xe5\x85\xa5\xe5\x8f\xa3");
            check_equal(parsed.channels[0].online, 0);
        }
        it("rejects DTDs, duplicate fields, mismatched page counts and oversized bodies") {
            const char dtd[] = "<!DOCTYPE Query [<!ENTITY command 'Catalog'>]>"
                "<Query><CmdType>&command;</CmdType><SN>1</SN><DeviceID>" DEVICE_ID "</DeviceID></Query>";
            const char duplicate[] = "<Query><CmdType>Catalog</CmdType>"
                "<SN>1</SN><SN>2</SN><DeviceID>" DEVICE_ID "</DeviceID></Query>";
            const char missing_item[] = "<Response><CmdType>Catalog</CmdType><SN>1</SN><DeviceID>" DEVICE_ID
                "</DeviceID><SumNum>2</SumNum><DeviceList Num=\"1\"/></Response>";
            const char oversized[GB28181_BODY_BYTES + 1] = {0};
            gb28181_manscdp_t parsed = {.serial = 99};
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(dtd), &parsed), -EINVAL);
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(duplicate), &parsed), -EINVAL);
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(missing_item), &parsed), -EINVAL);
            check_equal(gb28181_manscdp_parse(vstr_from_buf(oversized, sizeof(oversized)), &parsed), -E2BIG);
            check_equal(parsed.serial, 99u);
        }
        it("selects only the advertised PS payload and rejects playback SSRC") {
            const char live[] = "v=0\r\no=" DEVICE_ID " 0 0 IN IP4 127.0.0.1\r\ns=Play\r\n"
                "c=IN IP4 127.0.0.1\r\nt=0 0\r\nm=video 30000 RTP/AVP 98 117\r\n"
                "c=IN IP4 127.0.0.2\r\na=recvonly\r\na=rtpmap:98 H264/90000\r\n"
                "a=rtpmap:117 PS/90000\r\ny=0020001234\r\n";
            char invalid[sizeof(live)];
            memcpy(invalid, live, sizeof(live));
            strstr(invalid, "y=")[2] = '1';
            gb28181_live_sdp_t parsed = {0};
            check_equal(gb28181_live_sdp_parse(vstr_from_cstr(live), &parsed), 0);
            check_equal(parsed.payload_type, 117);
            check_equal(parsed.address, "127.0.0.2");
            check_equal(gb28181_live_sdp_parse(vstr_from_cstr(invalid), &parsed), -EINVAL);
        }
        it("rejects leading-zero IPv4, c= before v=0, trailing m= space, inconsistent catalog and duplicate headers") {
            const char leading_zero[] = "v=0\r\no=" DEVICE_ID " 0 0 IN IP4 127.0.0.1\r\ns=Play\r\n"
                "c=IN IP4 127.0.0.01\r\nt=0 0\r\nm=video 30000 RTP/AVP 96\r\n"
                "a=recvonly\r\na=rtpmap:96 PS/90000\r\ny=0020001234\r\n";
            const char c_before_v[] = "c=IN IP4 127.0.0.1\r\nv=0\r\no=" DEVICE_ID " 0 0 IN IP4 127.0.0.1\r\n"
                "s=Play\r\nt=0 0\r\nm=video 30000 RTP/AVP 96\r\n"
                "a=recvonly\r\na=rtpmap:96 PS/90000\r\ny=0020001234\r\n";
            const char trailing_space[] = "v=0\r\no=" DEVICE_ID " 0 0 IN IP4 127.0.0.1\r\ns=Play\r\n"
                "c=IN IP4 127.0.0.1\r\nt=0 0\r\nm=video 30000 RTP/AVP 96 \r\n"
                "a=recvonly\r\na=rtpmap:96 PS/90000\r\ny=0020001234\r\n";
            gb28181_live_sdp_t parsed = {0};
            check_equal(gb28181_live_sdp_parse(vstr_from_cstr(leading_zero), &parsed), -EINVAL);
            check_equal(gb28181_live_sdp_parse(vstr_from_cstr(c_before_v), &parsed), -EINVAL);
            check_equal(gb28181_live_sdp_parse(vstr_from_cstr(trailing_space), &parsed), -EINVAL);

            const char zero_page[] = "<Response><CmdType>Catalog</CmdType><SN>1</SN><DeviceID>" DEVICE_ID
                "</DeviceID><SumNum>1</SumNum><DeviceList Num=\"0\"/></Response>";
            gb28181_manscdp_t catalog = {0};
            check_equal(gb28181_manscdp_parse(vstr_from_cstr(zero_page), &catalog), -EINVAL);
            catalog.command = GB28181_CATALOG_RESPONSE;
            memcpy(catalog.device_id, DEVICE_ID, sizeof(catalog.device_id));
            catalog.total = 1;
            catalog.count = 0;
            tstr xml = NULL;
            check_equal(gb28181_manscdp_write(&catalog, &xml), -EINVAL);

            const char keepalive_body[] =
                "<Notify><CmdType>Keepalive</CmdType><SN>1</SN><DeviceID>" DEVICE_ID
                "</DeviceID><Status>OK</Status></Notify>";
            char dup_ct_msg[1024];
            int msg_len = fmt(dup_ct_msg, sizeof(dup_ct_msg),
                "MESSAGE " PLATFORM_URI " SIP/2.0\r\n"
                "Via: SIP/2.0/TCP 127.0.0.1:5061;branch=z9hG4bKdupct\r\n"
                "Max-Forwards: 70\r\n"
                "From: <" DEVICE_URI ">;tag=1\r\n"
                "To: <" PLATFORM_URI ">\r\n"
                "Call-ID: dup-ct-1\r\n"
                "CSeq: 1 MESSAGE\r\n"
                "Content-Type: Application/MANSCDP+xml\r\n"
                "c: Application/MANSCDP+xml\r\n"
                "Content-Length: {}\r\n\r\n{}",
                sizeof(keepalive_body) - 1, keepalive_body);
            check_greater(msg_len, 0);
            struct sip_message_t* msg = sip_message_parse_datagram(dup_ct_msg, (size_t)msg_len);
            check_not_null(msg);
            check_equal(gb28181_read_message(msg, &catalog), -EINVAL);
            sip_message_destroy(msg);

            const char sdp_body[] =
                "v=0\r\no=" PLATFORM_ID " 0 0 IN IP4 127.0.0.1\r\ns=Play\r\n"
                "c=IN IP4 127.0.0.1\r\nt=0 0\r\nm=video 30000 RTP/AVP 96\r\n"
                "a=recvonly\r\na=rtpmap:96 PS/90000\r\ny=0020001234\r\n";
            char dup_subj_inv[1024];
            int len = fmt(dup_subj_inv, sizeof(dup_subj_inv),
                "INVITE " CHANNEL_URI " SIP/2.0\r\n"
                "Via: SIP/2.0/TCP 127.0.0.1:5060;branch=z9hG4bKdupsubj\r\n"
                "Max-Forwards: 70\r\n"
                "From: <" PLATFORM_URI ">;tag=1\r\n"
                "To: <" CHANNEL_URI ">\r\n"
                "Call-ID: dup-subj-1\r\n"
                "CSeq: 1 INVITE\r\n"
                "Subject: " CHANNEL_ID ":0020001234," PLATFORM_ID ":0\r\n"
                "s: " CHANNEL_ID ":0020001234," PLATFORM_ID ":0\r\n"
                "Content-Type: application/sdp\r\n"
                "Content-Length: {}\r\n\r\n{}",
                sizeof(sdp_body) - 1, sdp_body);
            check_greater(len, 0);
            struct sip_message_t* inv = sip_message_parse_datagram(dup_subj_inv, (size_t)len);
            check_not_null(inv);
            gb28181_live_subject_t subj = {0};
            check_equal(gb28181_read_invite(inv, &subj, &parsed), -EINVAL);
            sip_message_destroy(inv);
        }
    }
    group("platform directory") {
        before_each() { registry = gb28181_registry_create(1000); }
        after_each() { gb28181_registry_destroy(registry); }
        it("publishes only the complete catalog from the bound route and query") {
            gb28181_manscdp_t page = {.command = GB28181_CATALOG_RESPONSE, .serial = 21,
                .device_id = DEVICE_ID, .total = 2, .count = 1, .channels = {{CHANNEL_ID, "Front", 1}}};
            uint64_t route = 0;
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 10, 10, 0), 0);
            check_equal(gb28181_registry_query(registry, DEVICE_ID, 21, 500, 1), 0);
            check_equal(gb28181_registry_catalog(registry, 11, &page, 2), -EACCES);
            check_equal(gb28181_registry_catalog(registry, 10, &page, 2), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_ID, 3, &route), -ENOENT);
            check_equal(gb28181_registry_catalog(registry, 10, &page, 4), -EALREADY);
            memcpy(page.channels[0].id, CHANNEL_2, sizeof(CHANNEL_2));
            check_equal(gb28181_registry_catalog(registry, 10, &page, 5), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_ID, 6, &route), 0);
            check_equal(route, 10u);
            check_equal(gb28181_registry_query(registry, DEVICE_ID, 21, 500, 6), -EALREADY);
            check_equal(gb28181_registry_query(registry, DEVICE_ID, 22, 20, 6), 0);
            check_equal(gb28181_registry_catalog(registry, 10, &page, 6), -ENOENT);
            page.serial = 22;
            check_equal(gb28181_registry_catalog(registry, 10, &page, 26), -ENOENT);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_2, 26, &route), 0);
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 11, 10, 27), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_2, 28, &route), -ENOENT);
            check_equal(gb28181_registry_catalog(registry, 10, &page, 28), -EACCES);
        }
        it("expires registrations independently of heartbeat and checks the peer on logout") {
            gb28181_manscdp_t heartbeat = {.command = GB28181_KEEPALIVE, .device_id = DEVICE_ID};
            uint64_t route;
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 10, 1, 0), 0);
            check_equal(gb28181_registry_keepalive(registry, 11, &heartbeat, 800), -EACCES);
            check_equal(gb28181_registry_keepalive(registry, 10, &heartbeat, 900), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 1000, &route), -ENOENT);
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 10, 15, 1000), 0);
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 11, 0, 1001), -EACCES);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 2000, &route), -ENOENT);
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 11, 15, 2001), 0);
            check_equal(gb28181_registry_register(registry, DEVICE_ID, 11, 0, 2002), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 2002, &route), -ENOENT);
        }
    }
    group("SIP transactions") {
        before_each() {
            memset(&fixture, 0, sizeof(fixture));
            fixture.local_offer = offer;
            fixture.local_answer = answer;
            registry = gb28181_registry_create(60000);
            struct sip_uas_handler_t handlers = {
                .send = send_reply, .onmessage = on_message, .oninvite = on_invite,
                .onack = on_ack, .onbye = on_bye, .onregister = on_register
            };
            fixture.platform = sip_agent_create_with_registrar_user(&handlers, vstr_from_cstr(PLATFORM_ID));
            fixture.device = sip_agent_create(&handlers);
        }
        after_each() {
            if (fixture.media_tx) check_equal(gb28181_preview_udp_close(&fixture.media_tx, 500), 0);
            if (fixture.media_rx) check_equal(gb28181_preview_udp_close(&fixture.media_rx, 500), 0);
            gb28181_device_destroy(fixture.endpoint);
            sip_registration_destroy(fixture.registration);
            if (fixture.transaction) {
                sip_uac_transaction_abort(fixture.transaction);
                sip_uac_transaction_release(fixture.transaction);
            }
            if (fixture.dialog) sip_dialog_release(fixture.dialog);
            if (fixture.platform) sip_agent_destroy(fixture.platform);
            if (fixture.device) sip_agent_destroy(fixture.device);
            gb28181_registrar_destroy(fixture.registrar);
            gb28181_registry_destroy(registry);
        }
        it("uses SIP registration for device admission, refresh and logout") {
            struct sip_transport_t transport = {via, capture_packet};
            sip_registration_config_t config = {
                .agent = fixture.device, .transport = &transport, .transport_context = &fixture.request,
                .address_of_record = DEVICE_URI, .registrar = "sip:127.0.0.1:5060", .expires_seconds = 10
            };
            sip_registration_status_t status;
            uint64_t route;
            fixture.registration = sip_registration_create(&config);
            check_not_null(fixture.registration);
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(status.sip_code, 403);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 0, &route), -ENOENT);
            sip_registration_destroy(fixture.registration);
            fixture.registration = sip_registration_create(&config);
            fixture.admit_registration = 1;
            check_not_null(fixture.registration);
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(status.state, SIP_REGISTRATION_ACTIVE);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 0, &route), 0);
            fixture.now = status.refresh_at_ms;
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 10000, &route), 0);
            fixture.now = 10000;
            check_equal(sip_registration_unregister(fixture.registration), 0);
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(status.state, SIP_REGISTRATION_INACTIVE);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 10000, &route), -ENOENT);
        }
        it("rejects REGISTER addressed to another platform before its callback") {
            struct sip_transport_t transport = {via, capture_packet};
            sip_registration_config_t config = {.agent = fixture.device, .transport = &transport,
                .transport_context = &fixture.request, .address_of_record = DEVICE_URI,
                .registrar = "sip:34020000002000000002@127.0.0.1:5060", .expires_seconds = 10};
            fixture.registration = sip_registration_create_named(&config);
            check_not_null(fixture.registration);
            sip_registration_status_t status;
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(status.sip_code, 404);
            check_equal(fixture.registration_callbacks, 0);
        }
        it("drives a named REGISTER challenge, timed keepalive and a two-page device catalog") {
            struct sip_transport_t transport = {via, capture_packet};
            const gb28181_channel_t channels[] = {
                {CHANNEL_ID, "Front", 1}, {CHANNEL_2, "Back", 1},
                {CHANNEL_3, "Offline", 0}, {CHANNEL_4, "Door", 1}
            };
            gb28181_device_config_t config = {
                .registration = {
                    .agent = fixture.device, .transport = &transport, .transport_context = &fixture.request,
                    .address_of_record = DEVICE_URI, .registrar = PLATFORM_URI,
                    .username = DEVICE_ID, .password = "test-device", .expires_seconds = 90
                },
                .heartbeat_interval_ms = 30000, .channels = channels,
                .channel_count = sizeof(channels) / sizeof(channels[0])
            };
            const gb28181_account_t account = {DEVICE_ID, "test-device", GB28181_DIGEST_SHA256_AUTH};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            fixture.endpoint = gb28181_device_create(&config);
            check_not_null(fixture.endpoint);
            gb28181_device_status_t status;
            check_equal(gb28181_device_poll(fixture.endpoint, 0, &status), 0);
            check_starts_with(fixture.request.data, "REGISTER " PLATFORM_URI " SIP/2.0");
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(gb28181_device_poll(fixture.endpoint, 1, &status), 0);
            check_not_null(strstr(fixture.request.data, "Authorization: Digest"));
            check_not_null(strstr(fixture.request.data, "uri=\"" PLATFORM_URI "\""));
            struct packet replay = fixture.request;
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            fixture.now = 2;
            check_equal(gb28181_device_poll(fixture.endpoint, fixture.now, &status), 0);
            check_equal(status.registration.state, SIP_REGISTRATION_ACTIVE);
            check_equal(fixture.registration_callbacks, 2);
            check_not_null(strstr(fixture.request.data, "<CmdType>Keepalive</CmdType>"));
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            char* branch = strstr(replay.data, "branch=z9hG4bK");
            check_not_null(branch);
            branch += sizeof("branch=z9hG4bK") - 1;
            *branch = *branch == '0' ? '1' : '0';
            check_equal(deliver(fixture.platform, &replay), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 403");
            fixture.request.size = 0;
            check_equal(gb28181_device_poll(fixture.endpoint, 30001, &status), 0);
            check_equal(status.heartbeat_code, 200);
            check_equal(fixture.request.size, 0u);
            fixture.now = 30002;
            check_equal(gb28181_device_poll(fixture.endpoint, fixture.now, &status), 0);
            check_not_null(strstr(fixture.request.data, "<SN>2</SN>"));
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);

            fixture.now = 30003;
            gb28181_manscdp_t query = {.command = GB28181_CATALOG_QUERY, .serial = 7, .device_id = DEVICE_ID};
            check_equal(gb28181_registry_query(registry, DEVICE_ID, 7, 5000, fixture.now), 0);
            check_equal(gb28181_send_message(fixture.platform, PLATFORM_URI, DEVICE_URI, &query,
                on_reply, NULL, &transport, &fixture.request, &fixture.transaction), 0);
            check_equal(deliver(fixture.device, &fixture.request), 0);
            check_equal(deliver(fixture.platform, &fixture.response), 0);
            check_equal(fixture.code, 200);
            check_equal(gb28181_device_poll(fixture.endpoint, fixture.now, &status), 0);
            check_not_null(strstr(fixture.request.data, "<DeviceList Num=\"3\">"));
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            uint64_t route;
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_ID, fixture.now, &route), -ENOENT);
            ++fixture.now;
            check_equal(gb28181_device_poll(fixture.endpoint, fixture.now, &status), 0);
            check_not_null(strstr(fixture.request.data, "<DeviceList Num=\"1\">"));
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_4, fixture.now, &route), 0);
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, CHANNEL_3, fixture.now, &route), -ENOENT);
            check_equal(gb28181_device_poll(fixture.endpoint, fixture.now, &status), 0);
            check_equal(status.catalog_code, 200);
        }
        it("rejects wrong Digest credentials without creating a device binding") {
            struct sip_transport_t transport = {via, capture_packet};
            const gb28181_account_t account = {DEVICE_ID, "correct-password", GB28181_DIGEST_SHA256_AUTH};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            const sip_registration_config_t config = {
                .agent = fixture.device, .transport = &transport, .transport_context = &fixture.request,
                .address_of_record = DEVICE_URI, .registrar = PLATFORM_URI, .expires_seconds = 90,
                .username = DEVICE_ID, .password = "wrong-password"
            };
            fixture.registration = sip_registration_create_named(&config);
            check_not_null(fixture.registration);
            sip_registration_status_t status;
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 1, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 2, &status), 0);
            check_equal(status.sip_code, 403);
            uint64_t route;
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, 2, &route), -ENOENT);
        }
        it("issues a fresh nonce when a legacy MD5 device refreshes or logs out") {
            struct sip_transport_t transport = {via, capture_packet};
            const gb28181_account_t account = {DEVICE_ID, "test-device", GB28181_DIGEST_MD5_LEGACY};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            sip_registration_config_t config = {
                .agent = fixture.device, .transport = &transport, .transport_context = &fixture.request,
                .address_of_record = DEVICE_URI, .registrar = PLATFORM_URI, .expires_seconds = 10,
                .username = DEVICE_ID, .password = "test-device"
            };
            fixture.registration = sip_registration_create_named(&config);
            check_not_null(fixture.registration);
            sip_registration_status_t status;
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            for (unsigned phase = 0; phase < 3; ++phase) {
                check_equal(deliver(fixture.platform, &fixture.request), 0);
                check_starts_with(fixture.response.data, "SIP/2.0 401");
                if (phase) check_not_null(strstr(fixture.response.data, "stale=true"));
                check_equal(deliver(fixture.device, &fixture.response), 0);
                check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
                check_not_null(strstr(fixture.request.data, "algorithm=MD5"));
                check_null(strstr(fixture.request.data, "qop=auth"));
                check_equal(deliver(fixture.platform, &fixture.request), 0);
                check_equal(deliver(fixture.device, &fixture.response), 0);
                check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
                check_equal(status.sip_code, 200);
                check_equal(status.state, phase == 2 ? SIP_REGISTRATION_INACTIVE : SIP_REGISTRATION_ACTIVE);
                if (phase == 0) {
                    fixture.now = status.refresh_at_ms;
                    check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
                } else if (phase == 1) {
                    check_equal(sip_registration_unregister(fixture.registration), 0);
                    check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
                }
            }
            uint64_t route;
            check_equal(gb28181_registry_lookup(registry, DEVICE_ID, NULL, fixture.now, &route), -ENOENT);
        }
        it("protects in-flight and active nonces from foreign-route unauthenticated REGISTER") {
            struct sip_transport_t transport = {via, capture_packet};
            const gb28181_account_t account = {DEVICE_ID, "test-device", GB28181_DIGEST_SHA256_AUTH};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            sip_registration_config_t config = {
                .agent = fixture.device, .transport = &transport, .transport_context = &fixture.request,
                .address_of_record = DEVICE_URI, .registrar = PLATFORM_URI, .expires_seconds = 10,
                .username = DEVICE_ID, .password = "test-device"
            };
            fixture.registration = sip_registration_create_named(&config);
            check_not_null(fixture.registration);
            sip_registration_status_t status;
            fixture.register_route = 1;
            check_equal(sip_registration_poll(fixture.registration, 0, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");
            struct packet legit_challenge = fixture.response;

            /* Foreign route sends an unauthenticated REGISTER while route 1 is in-flight. */
            struct packet spoof;
            check_true(make_register_packet(&spoof, DEVICE_ID, "spoof-call-1", 1, "spoof1", "60", NULL));
            fixture.register_route = 2;
            check_equal(deliver(fixture.platform, &spoof), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");

            /* Legitimate device on route 1 completes auth with its original challenge. */
            fixture.register_route = 1;
            check_equal(deliver(fixture.device, &legit_challenge), 0);
            check_equal(sip_registration_poll(fixture.registration, 1, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 200");
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, 1, &status), 0);
            check_equal(status.state, SIP_REGISTRATION_ACTIVE);

            /* Foreign route probes again while route 1 holds an active authenticated nonce. */
            check_true(make_register_packet(&spoof, DEVICE_ID, "spoof-call-2", 1, "spoof2", "60", NULL));
            fixture.register_route = 2;
            check_equal(deliver(fixture.platform, &spoof), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");

            /* Route 1 refreshes directly on its active nonce without being forced to re-challenge. */
            fixture.register_route = 1;
            fixture.now = status.refresh_at_ms;
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 200");
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(sip_registration_poll(fixture.registration, fixture.now, &status), 0);
            check_equal(status.state, SIP_REGISTRATION_ACTIVE);

            /* Unknown device gets a dummy 401 before auth and 403 on auth attempt. */
            struct packet unknown;
            check_true(make_register_packet(&unknown, "34020000001110000099", "unk-1", 1, "unk1", "60", NULL));
            check_equal(deliver(fixture.platform, &unknown), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");
            char unk_nonce[64];
            check_true(extract_nonce(fixture.response.data, unk_nonce, sizeof(unk_nonce)));
            char unk_auth[512];
            check_true(make_sha256_auth_header("34020000001110000099", "gb-test", "guess",
                PLATFORM_URI, unk_nonce, "00000001", "cnonce1", unk_auth, sizeof(unk_auth)));
            check_true(make_register_packet(&unknown, "34020000001110000099", "unk-1", 2, "unk2", "60", unk_auth));
            check_equal(deliver(fixture.platform, &unknown), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 403");
        }
        it("forces a fresh stale challenge when Digest nonce count reaches UINT32_MAX") {
            const gb28181_account_t account = {DEVICE_ID, "test-device", GB28181_DIGEST_SHA256_AUTH};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            struct packet req;
            char nonce1[64], nonce2[64], auth[512];
            check_true(make_register_packet(&req, DEVICE_ID, "ncmax-call", 1, "ncm1", "60", NULL));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");
            check_true(extract_nonce(fixture.response.data, nonce1, sizeof(nonce1)));

            /* Authenticate with nc == UINT32_MAX (ffffffff). */
            check_true(make_sha256_auth_header(DEVICE_ID, "gb-test", "test-device",
                PLATFORM_URI, nonce1, "ffffffff", "cnonceA", auth, sizeof(auth)));
            check_true(make_register_packet(&req, DEVICE_ID, "ncmax-call", 2, "ncm2", "60", auth));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 200");

            /* Next request on exhausted nonce gets 401 stale=true with a fresh nonce, not 403. */
            check_true(make_sha256_auth_header(DEVICE_ID, "gb-test", "test-device",
                PLATFORM_URI, nonce1, "ffffffff", "cnonceB", auth, sizeof(auth)));
            check_true(make_register_packet(&req, DEVICE_ID, "ncmax-call", 3, "ncm3", "60", auth));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");
            check_not_null(strstr(fixture.response.data, "stale=true"));
            check_true(extract_nonce(fixture.response.data, nonce2, sizeof(nonce2)));
            check_not_equal(strcmp(nonce1, nonce2), 0);

            /* Authenticate cleanly using the fresh nonce. */
            check_true(make_sha256_auth_header(DEVICE_ID, "gb-test", "test-device",
                PLATFORM_URI, nonce2, "00000001", "cnonceC", auth, sizeof(auth)));
            check_true(make_register_packet(&req, DEVICE_ID, "ncmax-call", 4, "ncm4", "60", auth));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 200");
        }
        it("omits Expires and Contact headers on registry error replies and preserves registrar state on 503") {
            const gb28181_account_t account = {DEVICE_ID, "test-device", GB28181_DIGEST_SHA256_AUTH};
            fixture.registrar = gb28181_registrar_create(registry, "gb-test", 60000, &account, 1);
            check_not_null(fixture.registrar);
            /* Fill all GB28181_MAX_DEVICES slots with other devices. */
            for (unsigned i = 0; i < GB28181_MAX_DEVICES; ++i) {
                char other[GB28181_ID_LENGTH + 1];
                int n = fmt(other, sizeof(other), "34020000001110001{:03d}", i);
                check_equal(n, GB28181_ID_LENGTH);
                check_equal(gb28181_registry_register(registry, other, 100u + i, 60, 0), 0);
            }
            struct packet req;
            char nonce[64], auth[512];
            check_true(make_register_packet(&req, DEVICE_ID, "full-call", 1, "full1", " 90 ", NULL));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 401");
            check_true(extract_nonce(fixture.response.data, nonce, sizeof(nonce)));

            check_true(make_sha256_auth_header(DEVICE_ID, "gb-test", "test-device",
                PLATFORM_URI, nonce, "00000001", "cnonceF", auth, sizeof(auth)));
            check_true(make_register_packet(&req, DEVICE_ID, "full-call", 2, "full2", " 90 ", auth));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 503");
            check_null(strstr(fixture.response.data, "\r\nExpires:"));
            check_null(strstr(fixture.response.data, "\r\nContact:"));

            /* Free one slot and retry with the same CSeq/nc (not corrupted by the 503). */
            check_equal(gb28181_registry_register(registry, "34020000001110001000", 100, 0, 1), 0);
            fixture.now = 1;
            check_true(make_register_packet(&req, DEVICE_ID, "full-call", 2, "full3", " 90 ", auth));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 200");
            check_not_null(strstr(fixture.response.data, "Expires: 90"));
            check_not_null(strstr(fixture.response.data, "Contact:"));

            /* Wrong-route logout replies 403 without Expires or Contact. */
            gb28181_registrar_destroy(fixture.registrar);
            fixture.registrar = NULL;
            fixture.admit_registration = 1;
            fixture.register_route = 2;
            check_true(make_register_packet(&req, DEVICE_ID, "logout-call", 1, "log1", "0", NULL));
            check_equal(deliver(fixture.platform, &req), 0);
            check_starts_with(fixture.response.data, "SIP/2.0 403");
            check_null(strstr(fixture.response.data, "\r\nExpires:"));
            check_null(strstr(fixture.response.data, "\r\nContact:"));
        }
        it("carries a device heartbeat and a platform catalog query in separate MESSAGE transactions") {
            struct sip_transport_t transport = {via, capture_packet};
            gb28181_manscdp_t message = {.command = GB28181_KEEPALIVE, .serial = 5, .device_id = DEVICE_ID};
            check_equal(gb28181_send_message(fixture.device, DEVICE_URI, PLATFORM_URI, &message,
                on_reply, NULL, &transport, &fixture.request, &fixture.transaction), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(fixture.result, 0);
            check_equal(fixture.received.command, GB28181_KEEPALIVE);
            check_equal(deliver(fixture.device, &fixture.response), 0);
            check_equal(fixture.code, 200);
            sip_uac_transaction_abort(fixture.transaction);
            sip_uac_transaction_release(fixture.transaction);
            fixture.transaction = NULL;
            message.command = GB28181_CATALOG_QUERY;
            message.serial = 6;
            check_equal(gb28181_send_message(fixture.platform, PLATFORM_URI, DEVICE_URI, &message,
                on_reply, NULL, &transport, &fixture.request, &fixture.transaction), 0);
            check_equal(deliver(fixture.device, &fixture.request), 0);
            check_equal(fixture.received.command, GB28181_CATALOG_QUERY);
            check_equal(fixture.received.serial, 6u);
            sip_uac_transaction_abort(fixture.transaction);
            sip_uac_transaction_release(fixture.transaction);
            fixture.transaction = NULL;
            message.command = GB28181_CATALOG_RESPONSE;
            message.total = 1;
            message.count = 1;
            message.channels[0] = (gb28181_channel_t){CHANNEL_ID, "Front", 1};
            check_equal(gb28181_send_message(fixture.device, DEVICE_URI, PLATFORM_URI, &message,
                on_reply, NULL, &transport, &fixture.request, &fixture.transaction), 0);
            check_equal(deliver(fixture.platform, &fixture.request), 0);
            check_equal(fixture.result, 0);
            check_equal(fixture.received.channels[0].id, CHANNEL_ID);
        }
        it("negotiates video-only preview, receives a picture over UDP and closes with BYE") {
            struct sip_transport_t transport = {via, capture_packet};
            gb28181_preview_udp_config_t media = {
#if defined(_WIN32)
                .backend = NATIVE_IO_BACKEND_IOCP,
#elif defined(__APPLE__)
                .backend = NATIVE_IO_BACKEND_KQUEUE,
#else
                .backend = NATIVE_IO_BACKEND_EPOLL,
#endif
                .address = "127.0.0.1", .max_au_bytes = 4096, .mtu = 1200, .send_capacity = 4,
                .receiver_ssrc = 18601080, .receive = on_picture
            };
            check_equal(gb28181_preview_udp_bind(&media, &fixture.media_rx, &fixture.local_offer.port), 0);
            check_equal(gb28181_preview_udp_bind(&media, &fixture.media_tx, &fixture.local_answer.port), 0);
            check_equal(gb28181_send_invite(fixture.platform, PLATFORM_URI, CHANNEL_URI, CHANNEL_ID,
                &fixture.local_offer, on_answer, NULL, &transport, &fixture.request, &fixture.transaction), 0);
            check_not_null(strstr(fixture.request.data, "Subject: " CHANNEL_ID ":0020001234," PLATFORM_ID ":0"));
            check_equal(deliver(fixture.device, &fixture.request), 0);
            check_equal(deliver(fixture.platform, &fixture.response), 0);
            check_equal(fixture.code, 200);
            check_equal(fixture.result, 0);
            check_equal(fixture.remote.port, fixture.local_answer.port);
            check_equal(fixture.remote.ssrc, offer.ssrc);
            check_equal(fixture.subject.channel_id, CHANNEL_ID);
            check_equal(fixture.subject.receiver_id, PLATFORM_ID);
            check_equal(sip_uac_ack(fixture.transaction, NULL, 0, NULL), 0);
            check_equal(deliver(fixture.device, &fixture.request), 0);
            check_equal(fixture.acks, 1);
            check_equal(gb28181_preview_udp_start(fixture.media_rx, &fixture.local_offer, &fixture.remote), 0);
            check_equal(gb28181_preview_udp_start(fixture.media_tx, &fixture.local_answer, &fixture.remote_offer), 0);
            const gb28181_preview_frame_t picture = {
                .annexb = preview_picture, .bytes = sizeof(preview_picture), .pts = 3600, .dts = 3600
            };
            check_equal(gb28181_preview_udp_send(fixture.media_tx, &picture), 0);
            uint64_t deadline = monotonic_ms() + 1000;
            do {
                uint64_t now = monotonic_ms();
                check_equal(gb28181_preview_udp_poll(fixture.media_tx, now), 0);
                check_equal(gb28181_preview_udp_poll(fixture.media_rx, now), 0);
                if (!fixture.pictures) sleep_ms(1);
            } while (!fixture.pictures && monotonic_ms() < deadline);
            check_equal(fixture.pictures, 1u);
            sip_uac_transaction_abort(fixture.transaction);
            sip_uac_transaction_release(fixture.transaction);
            check_not_null(fixture.dialog);
            fixture.transaction = sip_uac_bye(fixture.platform, fixture.dialog, on_reply, NULL);
            check_not_null(fixture.transaction);
            check_equal(sip_uac_send(fixture.transaction, NULL, 0, &transport, &fixture.request), 0);
            check_equal(deliver(fixture.device, &fixture.request), 0);
            check_equal(fixture.byes, 1);
            fixture.code = 0;
            check_equal(deliver(fixture.platform, &fixture.response), 0);
            check_equal(fixture.code, 200);
            check_equal(gb28181_preview_udp_close(&fixture.media_rx, 500), 0);
            check_equal(gb28181_preview_udp_close(&fixture.media_tx, 500), 0);
        }
    }
}
