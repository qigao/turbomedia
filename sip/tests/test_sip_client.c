#include "tinytest.h"

#include <turbo_sip_client.h>
#include <sip-message.h>
#include <core/fmt.h>
#include <errno.h>
#include <string.h>

enum { TEST_PACKETS = 16, TEST_AUDIO_SAMPLES = 160 };

struct datagram {
    size_t size;
    unsigned char data[SIP_DATAGRAM_MAX_BYTES];
};

struct endpoint {
    turbo_sip_client_t* client;
    turbo_sip_call_t* call;
    turbo_sip_call_state_t state;
    sip_registration_state_t registration;
    int code;
    int send_error;
    unsigned sends;
    unsigned rtp_count;
    unsigned rtcp_count;
    unsigned active_count;
    unsigned incoming_messages;
    unsigned message_results;
    unsigned media_closes;
    unsigned media_starts;
    unsigned sdes_installs;
    uint8_t local_key[TURBO_SIP_SDES_KEY_BYTES];
    uint8_t remote_key[TURBO_SIP_SDES_KEY_BYTES];
    uint64_t reply_route;
    int stream_transport;
    const char* via_protocol;
    int trust_asserted_identity;
    int caller_id_restricted;
    const char* expected_caller_number;
    const char* expected_caller_name;
    uint16_t sip_port;
    uint16_t media_port;
    struct datagram outbound[TEST_PACKETS];
    unsigned outbound_count;
    unsigned char media[2048];
    size_t media_size;
    int16_t pcm[TEST_AUDIO_SAMPLES];
    size_t pcm_count;
};

static struct endpoint caller, peer;
static struct sip_message_t* requests[4];
static struct datagram captured[4];

static int via(void* context, const char* destination, char protocol[16], char local[128], char dns[128])
{
    struct endpoint* endpoint = context;
    (void)destination;
    const char* selected = endpoint->via_protocol ? endpoint->via_protocol
                                                  : (endpoint->stream_transport ? "TLS" : "UDP");
    strcpy(protocol, selected);
    fmt(local, 128, "127.0.0.1:{}", (unsigned)endpoint->sip_port);
    strcpy(dns, local);
    return 0;
}

static int send_packet(void* context, const void* data, size_t bytes)
{
    struct endpoint* endpoint = context;
    ++endpoint->sends;
    if (endpoint->send_error) return endpoint->send_error;
    if (endpoint->outbound_count == TEST_PACKETS || bytes > SIP_DATAGRAM_MAX_BYTES) return -ENOSPC;
    struct datagram* packet = &endpoint->outbound[endpoint->outbound_count++];
    packet->size = bytes;
    memcpy(packet->data, data, bytes);
    return 0;
}

static int send_reply(void* context, const vstr* protocol, const vstr* sent_by,
                      const vstr* received, int rport, const void* data, int bytes)
{
    (void)protocol; (void)sent_by; (void)received; (void)rport;
    return send_packet(context, data, (size_t)bytes);
}

static int send_stream_reply(void* context, uint64_t route, const void* data, size_t bytes)
{
    struct endpoint* endpoint = context;
    endpoint->reply_route = route;
    return send_packet(context, data, bytes);
}

static int prepare_media(void* context, turbo_sip_call_t* call, int offerer, sdp_media_t* local)
{
    struct endpoint* endpoint = context;
    (void)call; (void)offerer;
    local->port = endpoint->media_port;
    local->rtcp_mux = 1;
    strcpy(local->connection_addr, "127.0.0.1");
    return 0;
}

static int start_media(void* context, turbo_sip_call_t* call, const sdp_media_t* local, const sdp_media_t* remote)
{
    struct endpoint* endpoint = context;
    (void)call;
    if (local->port != endpoint->media_port || !remote->port ||
        remote->port == local->port || remote->port == endpoint->sip_port)
        return -EINVAL;
    ++endpoint->media_starts;
    return 0;
}

static int send_media(void* context, turbo_sip_call_t* call, turbo_sip_packet_kind_t kind, const void* packet, size_t bytes)
{
    struct endpoint* endpoint = context;
    (void)call;
    if (bytes > sizeof(endpoint->media)) return -E2BIG;
    if (kind == TURBO_SIP_RTP) ++endpoint->rtp_count;
    else ++endpoint->rtcp_count;
    endpoint->media_size = bytes;
    memcpy(endpoint->media, packet, bytes);
    return 0;
}

static void close_media(void* context, turbo_sip_call_t* call)
{
    struct endpoint* endpoint = context;
    (void)call;
    ++endpoint->media_closes;
}

static void on_event(void* context, const turbo_sip_event_t* event)
{
    struct endpoint* endpoint = context;
    endpoint->code = event->sip_code;
    if (event->type == TURBO_SIP_CALL_CHANGED) {
        endpoint->call = event->call;
        endpoint->state = event->call_state;
        if (event->call_state == TURBO_SIP_CALL_INCOMING && endpoint->expected_caller_number) {
            turbo_sip_caller_id_t caller_id;
            check_equal(turbo_sip_call_caller_id(event->call, endpoint->trust_asserted_identity, &caller_id), 0);
            check_equal(caller_id.restricted, endpoint->caller_id_restricted);
            check(vstr_eq(caller_id.number, vstr_from_cstr(endpoint->expected_caller_number)));
            check(vstr_eq(caller_id.name, vstr_from_cstr(endpoint->expected_caller_name)));
        }
        if (endpoint->state == TURBO_SIP_CALL_ACTIVE) ++endpoint->active_count;
    } else if (event->type == TURBO_SIP_REGISTRATION) {
        endpoint->registration = event->registration.state;
    } else if (event->type == TURBO_SIP_MESSAGE_RECEIVED) {
        const unsigned char body[] = {0xE4, 0xBD, 0xA0, 0xE5, 0xA5, 0xBD};
        check_equal(event->body.len, sizeof(body));
        check_equal(event->body.data, body, sizeof(body));
        ++endpoint->incoming_messages;
    } else if (event->type == TURBO_SIP_MESSAGE_RESULT) {
        ++endpoint->message_results;
    }
}

static void on_pcm(void* context, turbo_sip_call_t* call, const int16_t* pcm, size_t count)
{
    struct endpoint* endpoint = context;
    (void)call;
    check_equal(count, (size_t)TEST_AUDIO_SAMPLES);
    endpoint->pcm_count = count;
    memcpy(endpoint->pcm, pcm, count * sizeof(*pcm));
}

static void start_endpoint(struct endpoint* endpoint, const char* aor, const char* contact,
                           uint16_t sip, uint16_t media, const char* audio_codec)
{
    endpoint->sip_port = sip;
    endpoint->media_port = media;
    const turbo_sip_client_config_t config = {
        .address_of_record = aor, .contact = contact,
        .registrar = "sip:127.0.0.1:5070", .username = "test-user", .password = "test-password",
        .audio_codec = audio_codec,
        .signaling = {.request = {via, send_packet}, .reply = send_reply, .context = endpoint},
        .media = {prepare_media, start_media, send_media, close_media, endpoint},
        .on_event = on_event, .on_pcm = on_pcm, .context = endpoint
    };
    endpoint->client = turbo_sip_client_create(&config);
    check_not_null(endpoint->client);
    check_equal(turbo_sip_client_poll(endpoint->client, 1000), 0);
}

static void start_pair(const char* audio_codec)
{
    memset(&caller, 0, sizeof(caller));
    memset(&peer, 0, sizeof(peer));
    start_endpoint(&caller, "sip:alice@127.0.0.1:5071", "<sip:alice@127.0.0.1:5071>",
                   5071, 12000, audio_codec);
    start_endpoint(&peer, "sip:bob@127.0.0.1:5072", "<sip:bob@127.0.0.1:5072>",
                   5072, 12002, audio_codec);
}

static struct datagram pop_packet(struct endpoint* endpoint)
{
    check(endpoint->outbound_count > 0);
    struct datagram packet = endpoint->outbound[0];
    --endpoint->outbound_count;
    memmove(endpoint->outbound, endpoint->outbound + 1, endpoint->outbound_count * sizeof(packet));
    return packet;
}

static void transfer(struct endpoint* source, struct endpoint* target)
{
    struct datagram packet = pop_packet(source);
    check_equal(turbo_sip_client_input(target->client, packet.data, packet.size, "127.0.0.1", source->sip_port), 0);
}

static int install_sdes(void* context, turbo_sip_call_t* call, sdp_media_type_t media,
                        const uint8_t* local, const uint8_t* remote)
{
    struct endpoint* endpoint = context;
    (void)call;
    if (media != SDP_MEDIA_AUDIO) return -EINVAL;
    memcpy(endpoint->local_key, local, sizeof(endpoint->local_key));
    memcpy(endpoint->remote_key, remote, sizeof(endpoint->remote_key));
    ++endpoint->sdes_installs;
    return 0;
}

static void enable_sdes(struct endpoint* endpoint)
{
    endpoint->stream_transport = 1;
    check_equal(turbo_sip_client_set_stream_reply(endpoint->client, send_stream_reply), 0);
    check_equal(turbo_sip_client_require_sdes(endpoint->client, install_sdes), 0);
}

static void input_stream(struct endpoint* endpoint, const struct datagram* packet)
{
    check_equal(turbo_sip_client_input_stream(endpoint->client, packet->data, packet->size,
                                             "127.0.0.1", UINT64_C(0x100000001)), 0);
}

static void transfer_stream(struct endpoint* source, struct endpoint* target)
{
    const struct datagram packet = pop_packet(source);
    input_stream(target, &packet);
}

static struct datagram replace_sdp_packet(const struct datagram* src, const char* sdp, size_t sdp_len)
{
    struct datagram out = {0};
    const vstr wire = vstr_from_buf((const char*)src->data, src->size);
    const size_t cl = vstr_find(wire, vstr_from_cstr("\r\nContent-Length:"));
    check(cl < src->size);
    check(cl < sizeof(out.data));
    memcpy(out.data, src->data, cl);
    int n = fmt((char*)out.data + cl, sizeof(out.data) - cl, "\r\nContent-Length: {}\r\n\r\n", sdp_len);
    check(n > 0 && cl + (size_t)n + sdp_len <= sizeof(out.data));
    memcpy(out.data + cl + (size_t)n, sdp, sdp_len);
    out.size = cl + (size_t)n + sdp_len;
    return out;
}

static struct sip_message_t* capture_sip_request(unsigned i)
{
    captured[i] = pop_packet(&caller);
    requests[i] = sip_message_parse_datagram(captured[i].data, captured[i].size);
    check_not_null(requests[i]);
    return requests[i];
}

static void mock_response(const struct sip_message_t* request, int code, const char* to,
                          const char* name, const char* value, const char* body)
{
    struct sip_message_t* response = sip_message_create(SIP_MESSAGE_REPLY);
    check_not_null(response);
    check_equal(sip_message_init3(response, request, NULL), 0);
    if (to) check_equal(sip_message_add_header(response, "To", to), 0);
    if (name) check_equal(sip_message_add_header(response, name, value), 0);
    if (body) {
        check_equal(sip_message_add_header(response, "Content-Type", "application/sdp"), 0);
        response->payload = body;
        response->size = (int)strlen(body);
    }
    response->u.s.code = code;
    response->u.s.reason = vstr_from_cstr("Test");
    unsigned char packet[SIP_DATAGRAM_MAX_BYTES];
    int bytes = sip_message_write(response, packet, sizeof(packet));
    sip_message_destroy(response);
    check(bytes > 0);
    if (caller.stream_transport)
        check_equal(turbo_sip_client_input_stream(caller.client, packet, (size_t)bytes, "127.0.0.1", 1), 0);
    else
        check_equal(turbo_sip_client_input(caller.client, packet, (size_t)bytes, "127.0.0.1", peer.sip_port), 0);
}

suite("installed SIP client API") {
    before_each() {
        start_pair(NULL);
    }

    after_each() {
        turbo_sip_client_destroy(caller.client);
        turbo_sip_client_destroy(peer.client);
        for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
            sip_message_destroy(requests[i]);
            requests[i] = NULL;
        }
    }

    it("registers and explicitly withdraws the same binding") {
        check_equal(turbo_sip_client_register(caller.client), 0);
        check_equal(turbo_sip_client_poll(caller.client, 1001), 0);
        struct sip_message_t* initial = capture_sip_request(0);
        mock_response(initial, 401, NULL, "WWW-Authenticate",
                      "Digest realm=\"local-test\", nonce=\"registration\", algorithm=SHA-256, qop=\"auth\"", NULL);
        check_equal(turbo_sip_client_poll(caller.client, 1002), 0);
        struct sip_message_t* binding = capture_sip_request(1);
        check_not_null(sip_message_get_header_by_name(binding, "Authorization"));
        mock_response(binding, 200, NULL, "Contact", "<sip:alice@127.0.0.1:5071>;expires=60", NULL);
        check_equal(turbo_sip_client_poll(caller.client, 1003), 0);
        check_equal(caller.registration, SIP_REGISTRATION_ACTIVE);

        check_equal(turbo_sip_client_unregister(caller.client), 0);
        check_equal(turbo_sip_client_poll(caller.client, 1004), 0);
        struct sip_message_t* leaving = capture_sip_request(2);
        check(sip_sv_equal(&binding->callid, &leaving->callid));
        check_equal(leaving->cseq.id, binding->cseq.id + 1);
        check_equal(sip_sv_compare_cstr(sip_message_get_header_by_name(leaving, "Expires"), "0"), 0);
        check_not_null(sip_message_get_header_by_name(leaving, "Authorization"));
        mock_response(leaving, 200, NULL, NULL, NULL, NULL);
        check_equal(turbo_sip_client_poll(caller.client, 1005), 0);
        check_equal(caller.registration, SIP_REGISTRATION_INACTIVE);
        check_equal(turbo_sip_client_poll(caller.client, 50000), 0);
        check_equal(caller.outbound_count, 0u);
    }

    it("refreshes the TLS contact that matches the registrar's observed endpoint") {
        enable_sdes(&caller);
        check_equal(turbo_sip_client_register(caller.client), 0);
        check_equal(turbo_sip_client_poll(caller.client, 1001), 0);
        struct sip_message_t* binding = capture_sip_request(0);
        const struct sip_via_t* via = sip_vias_get(&binding->vias, 0);
        check_not_null(via);
        check_not_null(sip_params_find(&via->params, "rport", 5));
        check_equal(sip_message_set_rport(binding, "203.0.113.44", 5078), 0);
        const char* contacts = "<sip:alice@203.0.113.44:5090>;expires=300, "
                               "<sip:alice@203.0.113.44:5078>;expires=5";
        mock_response(binding, 200, NULL, "Contact", contacts, NULL);
        check_equal(turbo_sip_client_poll(caller.client, 1002), 0);
        check_equal(caller.registration, SIP_REGISTRATION_ACTIVE);

        check_equal(turbo_sip_client_poll(caller.client, 5000), 0);
        check_equal(caller.outbound_count, 0u);
        check_equal(turbo_sip_client_poll(caller.client, 5001), 0);
        struct sip_message_t* refresh = capture_sip_request(1);
        check(sip_sv_equal(&binding->callid, &refresh->callid));
        check_equal(refresh->cseq.id, binding->cseq.id + 1);
        check_equal(sip_message_set_rport(refresh, "203.0.113.44", 5078), 0);
        mock_response(refresh, 200, NULL, "Contact", contacts, NULL);
        check_equal(turbo_sip_client_poll(caller.client, 5002), 0);
        check_equal(turbo_sip_client_poll(caller.client, 6010), 0);
        check_equal(caller.registration, SIP_REGISTRATION_ACTIVE);
    }

    it("rejects another device's TLS contact even when its SIP account matches") {
        enable_sdes(&caller);
        check_equal(turbo_sip_client_register(caller.client), 0);
        check_equal(turbo_sip_client_poll(caller.client, 1001), 0);
        struct sip_message_t* binding = capture_sip_request(0);
        check_equal(sip_message_set_rport(binding, "203.0.113.44", 5078), 0);
        mock_response(binding, 200, NULL, "Contact", "<sip:alice@203.0.113.44:5090>;expires=300", NULL);
        check_equal(turbo_sip_client_poll(caller.client, 1002), 0);
        check_equal(caller.code, 200);
        check_equal(caller.registration, SIP_REGISTRATION_FAILED);
    }

    it("exchanges MESSAGE independently of a call") {
        unsigned char body[] = {0xE4, 0xBD, 0xA0, 0xE5, 0xA5, 0xBD};
        check_equal(turbo_sip_client_message(caller.client, "sip:bob@127.0.0.1:5072", "text/plain", body, sizeof(body)), 0);
        memset(body, 0, sizeof(body));
        transfer(&caller, &peer);
        transfer(&peer, &caller);
        check_equal(peer.incoming_messages, 1u);
        check_equal(caller.message_results, 1u);
        check_equal(caller.code, 200);
    }

    it("keeps the INVITE response on its original reliable connection") {
        static const char options[] =
            "OPTIONS sips:bob@127.0.0.1:5072 SIP/2.0\r\n"
            "Via: SIP/2.0/TLS 127.0.0.1:5071;branch=z9hG4bKoptions\r\n"
            "From: <sips:alice@127.0.0.1>;tag=alice\r\n"
            "To: <sips:bob@127.0.0.1>\r\nCall-ID: options@localhost\r\n"
            "CSeq: 1 OPTIONS\r\nMax-Forwards: 70\r\nContent-Length: 0\r\n\r\n";
        const uint64_t invite_route = UINT64_C(0x100000001);
        const uint64_t options_route = UINT64_C(0x100000002);
        caller.stream_transport = 1;
        check_equal(turbo_sip_client_set_stream_reply(peer.client, send_stream_reply), 0);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        struct datagram invite = pop_packet(&caller);
        check_equal(turbo_sip_client_input_stream(peer.client, invite.data, invite.size,
                                                 "127.0.0.1", invite_route), 0);
        check_equal(peer.state, TURBO_SIP_CALL_INCOMING);
        check_equal(peer.reply_route, invite_route);
        check_equal(turbo_sip_client_input_stream(peer.client, options, sizeof(options) - 1,
                                                 "127.0.0.1", options_route), 0);
        check_equal(peer.reply_route, options_route);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        check_equal(peer.reply_route, invite_route);
    }

    static const struct {
        const char* title;
        const char* from;
        const char* privacy;
        const char* number;
        const char* name;
        int trust;
        int restricted;
    } caller_ids[] = {
        {"presents From on a trunk without asserted identity trust",
         "\"From Name\" <sip:2001@127.0.0.1>;tag=alice", NULL, "2001", "From Name", 0, 0},
        {"combines asserted display name with the tel identity on a trusted trunk",
         "\"From Name\" <sip:2001@127.0.0.1>;tag=alice", NULL, "+12025550123", "PBX Name", 1, 0},
        {"withholds both identities when Privacy requests id protection",
         "\"From Name\" <sip:2001@127.0.0.1>;tag=alice", "session; ID", "", "", 1, 1},
        {"keeps the anonymous From identity private even with an asserted identity",
         "\"Anonymous\" <sip:anonymous@anonymous.invalid>;tag=alice", NULL, "", "", 1, 1},
    };
    for (size_t i = 0; i < sizeof(caller_ids) / sizeof(caller_ids[0]); ++i) {
        it("%s", caller_ids[i].title) {
            peer.trust_asserted_identity = caller_ids[i].trust;
            peer.caller_id_restricted = caller_ids[i].restricted;
            peer.expected_caller_number = caller_ids[i].number;
            peer.expected_caller_name = caller_ids[i].name;
            turbo_sip_call_t* call = NULL;
            check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
            struct sip_message_t* invite = capture_sip_request(0);
            check_equal(sip_message_add_header(invite, "From", caller_ids[i].from), 0);
            check_equal(sip_message_add_header(invite, "P-Asserted-Identity",
                "\"PBX Name\" <sip:2002@127.0.0.1>, <tel:+12025550123>"), 0);
            if (caller_ids[i].privacy)
                check_equal(sip_message_add_header(invite, "Privacy", caller_ids[i].privacy), 0);
            uint8_t packet[SIP_DATAGRAM_MAX_BYTES];
            int bytes = sip_message_write(invite, packet, sizeof(packet));
            check(bytes > 0 && (size_t)bytes <= sizeof(packet));
            check_equal(turbo_sip_client_input(peer.client, packet, (size_t)bytes, "127.0.0.1", 5071), 0);
            check_equal(peer.state, TURBO_SIP_CALL_INCOMING);
            turbo_sip_caller_id_t caller_id;
            check_equal(turbo_sip_call_caller_id(peer.call, 1, &caller_id), -EINVAL);
        }
    }

    it("installs different SDES keys for both directions before media activation") {
        enable_sdes(&caller);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        transfer_stream(&caller, &peer);
        transfer_stream(&peer, &caller);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        check_equal(peer.sdes_installs, 1u);
        check_equal(peer.media_starts, 0u);
        transfer_stream(&peer, &caller);
        transfer_stream(&caller, &peer);
        check_equal(caller.media_starts, 1u);
        check_equal(peer.media_starts, 1u);
        check_equal(caller.sdes_installs, 1u);
        check(memcmp(caller.local_key, peer.remote_key, sizeof(caller.local_key)) == 0);
        check(memcmp(peer.local_key, caller.remote_key, sizeof(peer.local_key)) == 0);
        check(memcmp(caller.local_key, caller.remote_key, sizeof(caller.local_key)) != 0);
    }

    it("requires secure SDP even on the authenticated SIP transport") {
        caller.stream_transport = 1;
        check_equal(turbo_sip_client_set_stream_reply(caller.client, send_stream_reply), 0);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        const struct datagram invite = pop_packet(&caller);
        check_equal(turbo_sip_client_input(peer.client, invite.data, invite.size,
                                           "127.0.0.1", caller.sip_port), -EPROTO);
        input_stream(&peer, &invite);
        transfer_stream(&peer, &caller);
        check_equal(caller.code, 488);
        check_null(peer.call);
        check_equal(peer.sdes_installs, 0u);
    }

    it("rejects an SDES answer with a different crypto tag") {
        enable_sdes(&caller);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        transfer_stream(&caller, &peer);
        transfer_stream(&peer, &caller);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        struct datagram answer = pop_packet(&peer);
        const vstr wire = vstr_from_buf((const char*)answer.data, answer.size);
        const vstr attribute = vstr_from_cstr("a=crypto:1 ");
        const size_t position = vstr_find(wire, attribute);
        check(position < answer.size);
        answer.data[position + sizeof("a=crypto:") - 1u] = '2';
        input_stream(&caller, &answer);
        check_equal(caller.sdes_installs, 0u);
        check_equal(caller.media_starts, 0u);
        check_equal(caller.state, TURBO_SIP_CALL_ENDING);
    }

    it("rejects an offer without a shared SDES suite") {
        enable_sdes(&caller);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        struct datagram invite = pop_packet(&caller);
        const vstr wire = vstr_from_buf((const char*)invite.data, invite.size);
        const vstr suite = vstr_from_cstr("AES_CM_128_HMAC_SHA1_80");
        const size_t position = vstr_find(wire, suite);
        check(position < invite.size);
        memcpy(invite.data + position + suite.len - 2u, "32", 2);
        input_stream(&peer, &invite);
        transfer_stream(&peer, &caller);
        check_equal(caller.code, 488);
        check_null(peer.call);
        check_equal(peer.sdes_installs, 0u);
    }

    it("receives both negotiated G.711 encodings in the same call") {
        turbo_sip_client_destroy(caller.client);
        turbo_sip_client_destroy(peer.client);
        start_pair("g711");

        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        transfer(&caller, &peer);
        transfer(&peer, &caller);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        transfer(&peer, &caller);
        transfer(&caller, &peer);
        check_equal(caller.state, TURBO_SIP_CALL_ACTIVE);

        const int16_t silence[TEST_AUDIO_SAMPLES] = {0};
        check_equal(turbo_sip_call_send_pcm(peer.call, silence, TEST_AUDIO_SAMPLES), 0);
        check_equal(peer.media[1] & 127, 0);
        check_equal(turbo_sip_call_input_media(call, TURBO_SIP_RTP, peer.media, peer.media_size), 0);
        check_equal(caller.pcm_count, (size_t)TEST_AUDIO_SAMPLES);
        check_equal(caller.pcm, silence, sizeof(silence));

        check_equal(turbo_sip_call_send_pcm(peer.call, silence, TEST_AUDIO_SAMPLES), 0);
        const size_t header_bytes = 12;
        check_equal(peer.media_size, header_bytes + TEST_AUDIO_SAMPLES);
        peer.media[1] = (peer.media[1] & 128) | 8;
        memset(peer.media + header_bytes, 0xd5, TEST_AUDIO_SAMPLES);
        check_equal(turbo_sip_call_input_media(call, TURBO_SIP_RTP, peer.media, peer.media_size), 0);
        check_equal(caller.pcm_count, (size_t)TEST_AUDIO_SAMPLES);
        check_equal(caller.pcm[0], 8);
    }

    it("dials, answers, transfers PCM and RTCP, and hangs up") {
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        check(call == caller.call);
        transfer(&caller, &peer);
        check_equal(peer.state, TURBO_SIP_CALL_INCOMING);
        transfer(&peer, &caller);
        check_equal(caller.state, TURBO_SIP_CALL_RINGING);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        transfer(&peer, &caller);
        transfer(&caller, &peer);
        check_equal(caller.state, TURBO_SIP_CALL_ACTIVE);
        check_equal(peer.state, TURBO_SIP_CALL_ACTIVE);
        check_equal(peer.media_starts, 1u);
        check_equal(caller.media_starts, 1u);
        check_equal(turbo_sip_call_send_dtmf(caller.call, '1'), -ENOTSUP);
        turbo_sip_call_t* second = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &second), -EBUSY);
        check_null(second);

        int16_t outgoing[TEST_AUDIO_SAMPLES], incoming[TEST_AUDIO_SAMPLES];
        for (size_t i = 0; i < TEST_AUDIO_SAMPLES; ++i) {
            outgoing[i] = 7932;
            incoming[i] = -8316;
        }
        check_equal(turbo_sip_call_send_pcm(caller.call, outgoing, TEST_AUDIO_SAMPLES), 0);
        check_equal(turbo_sip_call_input_media(peer.call, TURBO_SIP_RTP, caller.media, caller.media_size), 0);
        check_equal(turbo_sip_call_send_pcm(peer.call, incoming, TEST_AUDIO_SAMPLES), 0);
        check_equal(turbo_sip_call_input_media(caller.call, TURBO_SIP_RTP, peer.media, peer.media_size), 0);
        check_equal(peer.pcm_count, (size_t)TEST_AUDIO_SAMPLES);
        check_equal(caller.pcm_count, (size_t)TEST_AUDIO_SAMPLES);
        check_equal(peer.pcm, outgoing, sizeof(outgoing));
        check_equal(caller.pcm, incoming, sizeof(incoming));

        check_equal(turbo_sip_client_poll(caller.client, 10000), 0);
        check_equal(caller.rtcp_count, 1u);
        check_equal(turbo_sip_call_input_media(peer.call, TURBO_SIP_RTCP, caller.media, caller.media_size), 0);

        check_equal(turbo_sip_call_hangup(caller.call), 0);
        transfer(&caller, &peer);
        transfer(&peer, &caller);
        check_equal(peer.state, TURBO_SIP_CALL_ENDED);
        check_equal(caller.state, TURBO_SIP_CALL_ENDED);
        check_equal(peer.media_closes, 1u);
        check_equal(caller.media_closes, 1u);
        check_equal(turbo_sip_call_release(peer.call), 0);
        check_equal(turbo_sip_call_release(caller.call), 0);
    }

    it("sends CANCEL only after provisional response and completes the original INVITE") {
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        check_equal(turbo_sip_call_hangup(call), 0);
        check_equal(caller.outbound_count, 1u);
        transfer(&caller, &peer);
        transfer(&peer, &caller);
        transfer(&caller, &peer);
        transfer(&peer, &caller);
        transfer(&peer, &caller);
        transfer(&caller, &peer);
        check_equal(peer.state, TURBO_SIP_CALL_ENDED);
        check_equal(caller.state, TURBO_SIP_CALL_ENDED);
        check_equal(caller.code, 487);
        check_equal(caller.media_closes, 1u);
        check_equal(peer.media_starts, 0u);
    }

    it("ACKs a challenged INVITE and retries with the same call identity") {
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        struct sip_message_t* invite = capture_sip_request(0);
        mock_response(invite, 407, "<sip:bob@127.0.0.1:5072>;tag=proxy",
                      "Proxy-Authenticate", "Digest realm=\"local-test\", nonce=\"nonce\", algorithm=SHA-256", NULL);
        struct sip_message_t* ack = capture_sip_request(1);
        check(sip_message_isack(ack));
        check(sip_sv_equal(sip_vias_top_branch(&invite->vias), sip_vias_top_branch(&ack->vias)));
        struct sip_message_t* authenticated = capture_sip_request(2);
        check(sip_message_isinvite(authenticated));
        check(sip_sv_equal(&invite->callid, &authenticated->callid));
        check(sip_sv_equal(&invite->from.tag, &authenticated->from.tag));
        check_equal(authenticated->cseq.id, invite->cseq.id + 1);
        check(!sip_sv_equal(sip_vias_top_branch(&invite->vias), sip_vias_top_branch(&authenticated->vias)));
        const vstr* auth = sip_message_get_header_by_name(authenticated, "Proxy-Authorization");
        check_not_null(auth);
        check(sip_sv_starts_with(auth, "Digest username=\"test-user\", realm=\"local-test\", nonce=\"nonce\", uri=\"sip:bob@127.0.0.1:5072\""));
        char header[SIP_DATAGRAM_MAX_BYTES];
        check(sip_sv_copy(auth, header, sizeof(header)) < sizeof(header));
        check_not_null(strstr(header, "response=\"094e6acc01ec3c744e28964bc3b7d067cb584dc660258d8378f4f487d9133119\""));
        check_equal(caller.active_count, 0u);
        mock_response(authenticated, 407, "<sip:bob@127.0.0.1:5072>;tag=proxy",
                      "Proxy-Authenticate", "Digest realm=\"local-test\", nonce=\"nonce\", algorithm=SHA-256", NULL);
        check_equal(caller.outbound_count, 1u);
        check_equal(caller.state, TURBO_SIP_CALL_ENDED);
        check_equal(caller.code, 407);
    }

    it("ACKs each fork and sends BYE only to the unselected dialog") {
        const char* sdp = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                          "m=audio 12002 RTP/AVP 0\r\nc=IN IP4 127.0.0.1\r\na=rtcp-mux\r\n";
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        struct sip_message_t* invite = capture_sip_request(0);
        mock_response(invite, 200, "<sip:bob@127.0.0.1:5072>;tag=first",
                      "Contact", "<sip:bob@127.0.0.1:5072>", sdp);
        struct sip_message_t* first_ack = capture_sip_request(1);
        check(sip_message_isack(first_ack));
        check_equal(sip_sv_compare_cstr(&first_ack->to.tag, "first"), 0);
        mock_response(invite, 200, "<sip:bob@127.0.0.1:5072>;tag=second",
                      "Contact", "<sip:bob@127.0.0.1:5073>", sdp);
        struct sip_message_t* second_ack = capture_sip_request(2);
        struct sip_message_t* bye = capture_sip_request(3);
        check(sip_message_isack(second_ack));
        check(sip_message_isbye(bye));
        check_equal(sip_sv_compare_cstr(&second_ack->to.tag, "second"), 0);
        check_equal(sip_sv_compare_cstr(&bye->to.tag, "second"), 0);
        mock_response(invite, 200, "<sip:bob@127.0.0.1:5072>;tag=first",
                      "Contact", "<sip:bob@127.0.0.1:5072>", sdp);
        struct datagram duplicate = pop_packet(&caller);
        struct sip_message_t* repeated = sip_message_parse_datagram(duplicate.data, duplicate.size);
        check_not_null(repeated);
        int same = sip_sv_equal(sip_vias_top_branch(&first_ack->vias), sip_vias_top_branch(&repeated->vias));
        sip_message_destroy(repeated);
        check(same);
        check_equal(caller.outbound_count, 0u);
        check_equal(caller.active_count, 1u);
    }

    it("rolls back rejected first sends before closing their contexts") {
        caller.send_error = -EIO;
        int result = turbo_sip_client_message(caller.client, "sip:bob@127.0.0.1:5072", "text/plain", "x", 1);
        check_equal(result, -EIO);
        check_equal(caller.sends, 1u);
        check_equal(turbo_sip_client_poll(caller.client, 50000), 0);
        check_equal(caller.sends, 1u);
        check_equal(caller.message_results, 0u);
    }

    it("rejects short and non-TLS protocol values in via callback when SDES is required") {
        enable_sdes(&caller);
        turbo_sip_call_t* call = NULL;

        caller.via_protocol = "T";
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), -EPROTO);
        check_null(call);

        caller.via_protocol = "UDP";
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), -EPROTO);
        check_null(call);

        caller.via_protocol = "TCP";
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), -EPROTO);
        check_null(call);
    }

    it("parses non-SDES SDP without trailing NUL termination") {
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        struct datagram invite = pop_packet(&caller);
        unsigned char padded[SIP_DATAGRAM_MAX_BYTES];
        check(invite.size + 16 < sizeof(padded));
        memset(padded, 'X', sizeof(padded));
        memcpy(padded, invite.data, invite.size);
        check_equal(turbo_sip_client_input(peer.client, padded, invite.size, "127.0.0.1", caller.sip_port), 0);
        check_equal(peer.state, TURBO_SIP_CALL_INCOMING);

        transfer(&peer, &caller);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        struct datagram answer = pop_packet(&peer);
        check(answer.size + 16 < sizeof(padded));
        memset(padded, 'Z', sizeof(padded));
        memcpy(padded, answer.data, answer.size);
        check_equal(turbo_sip_client_input(caller.client, padded, answer.size, "127.0.0.1", peer.sip_port), 0);
        check_equal(caller.state, TURBO_SIP_CALL_ACTIVE);
    }

    it("rejects echoed SDES key in the answer") {
        enable_sdes(&caller);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        struct datagram invite = pop_packet(&caller);
        const vstr invite_wire = vstr_from_buf((const char*)invite.data, invite.size);
        const size_t offer_inline = vstr_find(invite_wire, vstr_from_cstr("inline:"));
        check(offer_inline < invite.size);
        const size_t key_offset = offer_inline + sizeof("inline:") - 1u;
        check(key_offset + 40u <= invite.size);
        char caller_key[40];
        memcpy(caller_key, invite.data + key_offset, sizeof(caller_key));

        input_stream(&peer, &invite);
        transfer_stream(&peer, &caller);
        check_equal(turbo_sip_call_answer(peer.call), 0);
        struct datagram answer = pop_packet(&peer);
        const vstr answer_wire = vstr_from_buf((const char*)answer.data, answer.size);
        const size_t answer_inline = vstr_find(answer_wire, vstr_from_cstr("inline:"));
        check(answer_inline < answer.size);
        memcpy(answer.data + answer_inline + sizeof("inline:") - 1u, caller_key, sizeof(caller_key));

        input_stream(&caller, &answer);
        check_equal(caller.sdes_installs, 0u);
        check_equal(caller.media_starts, 0u);
        check_equal(caller.state, TURBO_SIP_CALL_ENDING);
    }

    it("rejects SDES offers with duplicate crypto tags or extra inline parameters") {
        enable_sdes(&caller);
        enable_sdes(&peer);
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        struct datagram raw = pop_packet(&caller);
        const vstr wire = vstr_from_buf((const char*)raw.data, raw.size);
        const size_t body_pos = vstr_find(wire, vstr_from_cstr("\r\n\r\n"));
        check(body_pos < raw.size);
        const char* body = (const char*)raw.data + body_pos + 4u;
        const size_t body_len = raw.size - (body_pos + 4u);
        const vstr sdp = vstr_from_buf(body, body_len);

        /* Duplicate tag 1 in SDP offer. */
        const size_t crypto_pos = vstr_find(sdp, vstr_from_cstr("a=crypto:1 "));
        check(crypto_pos < body_len);
        const size_t line_end = vstr_find(vstr_sub(sdp, crypto_pos, SIZE_MAX), vstr_from_cstr("\r\n"));
        check(line_end < body_len - crypto_pos);
        const size_t line_len = line_end + 2u;
        char dup_sdp[SIP_DATAGRAM_MAX_BYTES];
        check(body_len + line_len < sizeof(dup_sdp));
        memcpy(dup_sdp, body, body_len);
        memcpy(dup_sdp + body_len, body + crypto_pos, line_len);

        struct datagram bad_dup = replace_sdp_packet(&raw, dup_sdp, body_len + line_len);
        input_stream(&peer, &bad_dup);
        transfer_stream(&peer, &caller);
        (void)pop_packet(&caller); /* ACK for 488 */
        check_equal(caller.code, 488);
        check_null(peer.call);
        check_equal(peer.sdes_installs, 0u);
        check_equal(turbo_sip_call_release(caller.call), 0);

        /* Extra session parameter after inline key. */
        call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sips:bob@127.0.0.1:5072", &call), 0);
        struct datagram raw2 = pop_packet(&caller);
        const vstr wire2 = vstr_from_buf((const char*)raw2.data, raw2.size);
        const size_t body_pos2 = vstr_find(wire2, vstr_from_cstr("\r\n\r\n"));
        check(body_pos2 < raw2.size);
        const char* body2 = (const char*)raw2.data + body_pos2 + 4u;
        const size_t body_len2 = raw2.size - (body_pos2 + 4u);
        const vstr sdp2 = vstr_from_buf(body2, body_len2);
        const size_t crypto_pos2 = vstr_find(sdp2, vstr_from_cstr("a=crypto:1 "));
        check(crypto_pos2 < body_len2);
        const size_t end_off2 = vstr_find(vstr_sub(sdp2, crypto_pos2, SIZE_MAX), vstr_from_cstr("\r\n"));
        check(end_off2 < body_len2 - crypto_pos2);
        const char extra[] = " UNENCRYPTED_SRTP";
        const size_t prefix = crypto_pos2 + end_off2;
        const size_t suffix = body_len2 - prefix;
        char extra_sdp[SIP_DATAGRAM_MAX_BYTES];
        check(prefix + sizeof(extra) - 1u + suffix < sizeof(extra_sdp));
        memcpy(extra_sdp, body2, prefix);
        memcpy(extra_sdp + prefix, extra, sizeof(extra) - 1u);
        memcpy(extra_sdp + prefix + sizeof(extra) - 1u, body2 + prefix, suffix);

        struct datagram bad_extra = replace_sdp_packet(&raw2, extra_sdp, prefix + sizeof(extra) - 1u + suffix);
        input_stream(&peer, &bad_extra);
        transfer_stream(&peer, &caller);
        check_equal(caller.code, 488);
        check_null(peer.call);
        check_equal(peer.sdes_installs, 0u);
    }

    it("prevents qop downgrade on stale retry for INVITE and REGISTER") {
        turbo_sip_call_t* call = NULL;
        check_equal(turbo_sip_client_dial(caller.client, "sip:bob@127.0.0.1:5072", &call), 0);
        struct sip_message_t* invite = capture_sip_request(0);
        mock_response(invite, 407, "<sip:bob@127.0.0.1:5072>;tag=proxy",
                      "Proxy-Authenticate",
                      "Digest realm=\"local-test\", nonce=\"n1\", algorithm=SHA-256, qop=\"auth\"", NULL);
        struct sip_message_t* ack = capture_sip_request(1);
        check(sip_message_isack(ack));
        struct sip_message_t* retried = capture_sip_request(2);
        check(sip_message_isinvite(retried));
        const vstr* auth = sip_message_get_header_by_name(retried, "Proxy-Authorization");
        check_not_null(auth);
        check(vstr_find(*auth, vstr_from_cstr("qop=auth")) < auth->len);

        /* Stale retry attempting to strip qop="auth" must be rejected. */
        mock_response(retried, 407, "<sip:bob@127.0.0.1:5072>;tag=proxy",
                      "Proxy-Authenticate",
                      "Digest realm=\"local-test\", nonce=\"n2\", algorithm=SHA-256, stale=true", NULL);
        struct sip_message_t* ack2 = capture_sip_request(3);
        check(sip_message_isack(ack2));
        check_equal(caller.outbound_count, 0u);
        check_equal(caller.state, TURBO_SIP_CALL_ENDED);
        check_equal(caller.code, 407);

        /* Same qop downgrade check on REGISTER stale retry. */
        check_equal(turbo_sip_client_register(caller.client), 0);
        check_equal(turbo_sip_client_poll(caller.client, 1001), 0);
        struct sip_message_t* reg1 = sip_message_parse_datagram(caller.outbound[0].data, caller.outbound[0].size);
        (void)pop_packet(&caller);
        check_not_null(reg1);
        mock_response(reg1, 401, NULL, "WWW-Authenticate",
                      "Digest realm=\"local-test\", nonce=\"r1\", algorithm=SHA-256, qop=\"auth\"", NULL);
        sip_message_destroy(reg1);
        check_equal(turbo_sip_client_poll(caller.client, 1002), 0);
        struct sip_message_t* reg2 = sip_message_parse_datagram(caller.outbound[0].data, caller.outbound[0].size);
        (void)pop_packet(&caller);
        check_not_null(reg2);
        mock_response(reg2, 401, NULL, "WWW-Authenticate",
                      "Digest realm=\"local-test\", nonce=\"r2\", algorithm=SHA-256, stale=true", NULL);
        sip_message_destroy(reg2);
        check_equal(turbo_sip_client_poll(caller.client, 1003), 0);
        check_equal(caller.outbound_count, 0u);
        check_equal(caller.registration, SIP_REGISTRATION_FAILED);
    }
}
