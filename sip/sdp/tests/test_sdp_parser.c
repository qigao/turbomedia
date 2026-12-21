/**
 * @file test_sdp_parser.c
 * @brief Unit tests for SDP parser
 *
 * Tests parsing and generation of SDP for SIP and WebRTC.
 */

#include "tinytest.h"
#include "turbo_sdp.h"
#include "core/tlog.h"
#include <string.h>

/* Test SDP samples */
static const char *SIMPLE_AUDIO_SDP =
    "v=0\r\n"
    "o=- 123456 2 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=group:BUNDLE 0\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:1234567890abcdef\r\n"
    "a=fingerprint:sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
    "a=setup:actpass\r\n"
    "a=mid:0\r\n"
    "a=sendrecv\r\n"
    "a=rtcp-mux\r\n"
    "a=rtpmap:111 opus/48000/2\r\n"
    "a=fmtp:111 minptime=10;useinbandfec=1\r\n";

static const char *DATACHANNEL_SDP =
    "v=0\r\n"
    "o=- 654321 1 IN IP4 192.168.1.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=ice-options:trickle\r\n"
    "a=group:BUNDLE 0\r\n"
    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:efgh\r\n"
    "a=ice-pwd:fedcba0987654321\r\n"
    "a=fingerprint:sha-256 11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
    "a=setup:active\r\n"
    "a=mid:0\r\n"
    "a=sctp-port:5000\r\n"
    "a=max-message-size:262144\r\n";

static const char *SESSION_LEVEL_DTLS_SDP =
    "v=0\r\n"
    "o=- 112233 1 IN IP4 0.0.0.0\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=ice-ufrag:sessionUfrag\r\n"
    "a=ice-pwd:sessionPassword0123456789\r\n"
    "a=fingerprint:sha-256 11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
    "a=setup:active\r\n"
    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=mid:0\r\n"
    "a=sctp-port:5000\r\n";

static const char *CANDIDATE_SDP =
    "v=0\r\n"
    "o=- 999 1 IN IP4 10.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=mid:0\r\n"
    "a=candidate:1 1 udp 2130706431 192.168.1.100 54321 typ host\r\n"
    "a=candidate:2 1 udp 1694498815 203.0.113.1 12345 typ srflx raddr 192.168.1.100 rport 54321 ufrag abcd network-id 1\r\n"
    "a=end-of-candidates\r\n";

static const char *TRANSPORT_CC_URI =
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";

void setUp(void) {
}

void tearDown(void) {
}

/* Test: Parse simple audio SDP */
void test_parse_audio_sdp(void) {
    TLOG_INFOF("Running {}", "test_parse_audio_sdp");
    sdp_session_t sdp;
    int result = sdp_parse(SIMPLE_AUDIO_SDP, strlen(SIMPLE_AUDIO_SDP), &sdp);

    check_equal((int)(result), (int)(0));
    check_equal((int)(sdp.media_count), (int)(1));
    check_equal((int)(sdp.media[0].type), (int)(SDP_MEDIA_AUDIO));
    check_equal(sdp.media[0].mid, "0");
    check_equal(sdp.media[0].ice_ufrag, "abcd");
    check_equal(sdp.media[0].ice_pwd, "1234567890abcdef");
    check_equal((int)(sdp.media[0].setup), (int)(SDP_ROLE_ACTPASS));
    check_equal((int)(sdp.media[0].direction), (int)(SDP_DIRECTION_SENDRECV));
    check_equal((int)(sdp.media[0].rtcp_mux), (int)(1));
}

/* Test: Parse DataChannel SDP */
void test_parse_datachannel_sdp(void) {
    sdp_session_t sdp;
    int result = sdp_parse(DATACHANNEL_SDP, strlen(DATACHANNEL_SDP), &sdp);

    check_equal((int)(result), (int)(0));
    check_equal((int)(sdp.media_count), (int)(1));
    check_equal((int)(sdp.media[0].type), (int)(SDP_MEDIA_APPLICATION));
    check_equal(sdp.media[0].mid, "0");
    check_equal(sdp.media[0].fingerprint_hash, "sha-256");
    check_equal(sdp.media[0].fingerprint,
                "11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00");
    check_equal((int)(sdp.media[0].sctp_port), (int)(5000));
    check_equal((int)(sdp.media[0].max_message_size), (int)(262144));
    check_equal((int)(sdp.media[0].setup), (int)(SDP_ROLE_ACTIVE));
    check_equal((int)(sdp.ice_trickle), (int)(1));
}

void test_parse_origin_preserves_uint64_version(void) {
    static const char *sdp_text =
        "v=0\r\n"
        "o=- 123456 18446744073709551615 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n";
    sdp_session_t sdp;

    check_equal((int)(sdp_parse(sdp_text, strlen(sdp_text), &sdp)), (int)(0));
    check_equal((uint64_t)(sdp.session_version), (uint64_t)(UINT64_MAX));
    check_equal(sdp.session_id, "123456");
    check_equal(sdp.origin_addr, "127.0.0.1");
}

/* Session-level DTLS and ICE attributes must be inherited by media sections. */
void test_parse_session_level_dtls_attributes(void) {
    sdp_session_t sdp;
    int result = sdp_parse(SESSION_LEVEL_DTLS_SDP,
                           strlen(SESSION_LEVEL_DTLS_SDP), &sdp);

    check_equal((int)(result), (int)(0));
    check_equal((int)(sdp.media_count), (int)(1));
    check_equal(sdp.media[0].ice_ufrag, "sessionUfrag");
    check_equal(sdp.media[0].ice_pwd, "sessionPassword0123456789");
    check_equal(sdp.media[0].fingerprint_hash, "sha-256");
    check_equal(sdp.media[0].fingerprint,
                "11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00");
    check_equal((int)(sdp.media[0].setup), (int)(SDP_ROLE_ACTIVE));
}

/* Test: Parse ICE candidates */
void test_parse_candidates(void) {
    sdp_session_t sdp;
    int result = sdp_parse(CANDIDATE_SDP, strlen(CANDIDATE_SDP), &sdp);

    check_equal((int)(result), (int)(0));
    check_equal((int)(sdp.media_count), (int)(1));
    check_equal((int)(sdp.media[0].candidate_count), (int)(2));

    check_equal(sdp.media[0].candidates[0],
                "candidate:1 1 udp 2130706431 192.168.1.100 54321 typ host");
    check_equal(sdp.media[0].candidates[1],
                "candidate:2 1 udp 1694498815 203.0.113.1 12345 typ srflx raddr 192.168.1.100 rport 54321 ufrag abcd network-id 1");
    check_equal(sdp.media[0].end_of_candidates, 1);
    char generated[4096];
    check_greater(sdp_generate(&sdp, generated, sizeof(generated)), 0);
    check_not_null(strstr(generated,
        "a=candidate:2 1 udp 1694498815 203.0.113.1 12345 typ srflx raddr 192.168.1.100 rport 54321 ufrag abcd network-id 1\r\n"
        "a=end-of-candidates\r\n"));
    check_equal(sdp_media_add_candidate(&sdp.media[0],
        "candidate:3 1 udp 1 127.0.0.1 5000 typ host"), -1);
}

/* Test: Parse codecs */
void test_parse_codecs(void) {
    sdp_session_t sdp;
    int result = sdp_parse(SIMPLE_AUDIO_SDP, strlen(SIMPLE_AUDIO_SDP), &sdp);

    check_equal((int)(result), (int)(0));
    check_greater(sdp.media[0].codec_count, 0);

    /* Find Opus codec */
    sdp_codec_t *opus = sdp_find_codec_by_pt(&sdp.media[0], 111);
    check_not_null(opus);
    check_equal(opus->name, "opus");
    check_equal((int)(opus->clock_rate), (int)(48000));
    check_equal((int)(opus->channels), (int)(2));
    check_equal(opus->fmtp, "minptime=10;useinbandfec=1");
}

void test_parse_extmap(void) {
    const char *sdp_text =
        "v=0\r\n"
        "o=- 123456 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:0\r\n"
        "a=extmap:3/sendrecv http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
        "a=rtpmap:96 VP8/90000\r\n";
    sdp_session_t sdp;

    check_equal((int)(sdp_parse(sdp_text, strlen(sdp_text), &sdp)), (int)(0));
    check_equal((int)(sdp.media[0].extension_count), (int)(1));
    check_equal((int)(sdp.media[0].extensions[0].id), (int)(3));
    check_equal(sdp.media[0].extensions[0].uri, TRANSPORT_CC_URI);
}

void test_parse_extmap_ignores_overflow(void) {
    const char *sdp_text =
        "v=0\r\n"
        "o=- 123456 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:0\r\n"
        "a=extmap:1 urn:one\r\n"
        "a=extmap:2 urn:two\r\n"
        "a=extmap:3 urn:three\r\n"
        "a=extmap:4 urn:four\r\n"
        "a=extmap:5 urn:five\r\n"
        "a=extmap:6 urn:six\r\n"
        "a=extmap:7 urn:seven\r\n"
        "a=extmap:8 urn:eight\r\n"
        "a=extmap:9 urn:nine\r\n"
        "a=rtpmap:96 VP8/90000\r\n";
    sdp_session_t sdp;

    check_equal((int)(sdp_parse(sdp_text, strlen(sdp_text), &sdp)), (int)(0));
    check_equal((int)(sdp.media[0].extension_count), (int)(SDP_MAX_EXTENSIONS));
}

/* Test: Generate SDP */
void test_generate_sdp(void) {
    sdp_session_t sdp;
    sdp_session_init(&sdp);
    sdp.ice_trickle = 1;

    /* Add audio media */
    sdp_media_t *media = sdp_add_audio(&sdp, "0", SDP_DIRECTION_SENDRECV);
    check_not_null(media);

    sdp_media_set_ice(media, "test_ufrag", "test_password");
    sdp_media_set_fingerprint(media, "sha-256", "AA:BB:CC:DD");
    media->setup = SDP_ROLE_ACTPASS;

    /* Add Opus codec */
    sdp_codec_t codec = {
        .payload_type = 111,
        .clock_rate = 48000,
        .channels = 2
    };
    strncpy(codec.name, "opus", sizeof(codec.name) - 1);
    strncpy(codec.fmtp, "minptime=10", sizeof(codec.fmtp) - 1);
    sdp_media_add_codec(media, &codec);
    check_equal((int)(sdp_media_add_extension(media, 1, TRANSPORT_CC_URI)), (int)(0));

    /* Generate SDP string */
    char buffer[4096];
    int len = sdp_generate(&sdp, buffer, sizeof(buffer));

    check_greater(len, 0);
    check_not_null(strstr(buffer, "v=0"));
    check_not_null(strstr(buffer, "a=ice-options:trickle"));
    check_not_null(strstr(buffer, "m=audio"));
    check_not_null(strstr(buffer, "a=rtpmap:111 opus/48000/2"));
    check_not_null(strstr(buffer, "a=ice-ufrag:test_ufrag"));
    check_not_null(strstr(buffer, "a=extmap:1 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"));
}

void test_generate_sdp_rejects_truncated_output(void) {
    sdp_session_t sdp;
    char buffer[8] = "stale";

    sdp_session_init(&sdp);
    check_equal((int)(sdp_generate(&sdp, buffer, sizeof(buffer))), (int)(-1));
    check_equal(buffer, "");
}

void test_generate_session_id_rejects_truncation(void) {
    char session_id[2] = "x";

    sdp_generate_session_id(session_id, sizeof(session_id));
    check_equal(session_id, "");
}

/* Test: Round-trip (generate -> parse) */
void test_roundtrip(void) {
    sdp_session_t original, parsed;
    sdp_session_init(&original);

    /* Create SDP */
    sdp_media_t *media = sdp_add_audio(&original, "0", SDP_DIRECTION_SENDRECV);
    sdp_media_set_ice(media, "ufrag123", "pwd456");

    sdp_codec_t codec = {.payload_type = 111, .clock_rate = 48000, .channels = 2};
    strncpy(codec.name, "opus", sizeof(codec.name) - 1);
    sdp_media_add_codec(media, &codec);

    /* Generate */
    char buffer[4096];
    int len = sdp_generate(&original, buffer, sizeof(buffer));
    check_greater(len, 0);

    /* Parse back */
    int result = sdp_parse(buffer, len, &parsed);
    check_equal((int)(result), (int)(0));
    check_equal((int)(parsed.media_count), (int)(original.media_count));
    check_equal(parsed.media[0].mid, original.media[0].mid);
    check_equal(parsed.media[0].ice_ufrag, original.media[0].ice_ufrag);
}

/* Test: Find functions */
void test_find_functions(void) {
    sdp_session_t sdp;
    sdp_session_init(&sdp);

    sdp_add_audio(&sdp, "0", SDP_DIRECTION_SENDRECV);
    sdp_add_video(&sdp, "1", SDP_DIRECTION_RECVONLY);

    /* Find by mid */
    sdp_media_t *m0 = sdp_find_media_by_mid(&sdp, "0");
    check_not_null(m0);
    check_equal((int)(m0->type), (int)(SDP_MEDIA_AUDIO));

    /* Find by type */
    sdp_media_t *video = sdp_find_media_by_type(&sdp, SDP_MEDIA_VIDEO);
    check_not_null(video);
    check_equal(video->mid, "1");
}

void test_generate_ice_credentials(void) {
    static const char alphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    char first_ufrag[17];
    char first_pwd[33];
    char second_ufrag[17];
    char second_pwd[33];

    sdp_generate_ice_credentials(
        first_ufrag, sizeof(first_ufrag), first_pwd, sizeof(first_pwd));
    sdp_generate_ice_credentials(
        second_ufrag, sizeof(second_ufrag), second_pwd, sizeof(second_pwd));

    check_equal((size_t)(strlen(first_ufrag)), (size_t)(sizeof(first_ufrag) - 1));
    check_equal((size_t)(strlen(first_pwd)), (size_t)(sizeof(first_pwd) - 1));
    check_equal((size_t)(strspn(first_ufrag, alphabet)), (size_t)(strlen(first_ufrag)));
    check_equal((size_t)(strspn(first_pwd, alphabet)), (size_t)(strlen(first_pwd)));
    check_not_equal(strcmp(first_ufrag, second_ufrag), 0);
    check_not_equal(strcmp(first_pwd, second_pwd), 0);

    strcpy(first_pwd, "not-empty");
    sdp_generate_ice_credentials(NULL, 0, first_pwd, sizeof(first_pwd));
    check_equal(first_pwd, "");
}

void test_parse_non_nul_terminated_and_re2c_helpers(void) {
    /* Exact-length buffer filled with non-NUL sentinel bytes right after len */
    char raw[512];
    const size_t sdp_len = strlen(SIMPLE_AUDIO_SDP);
    memset(raw, 'X', sizeof(raw));
    memcpy(raw, SIMPLE_AUDIO_SDP, sdp_len);

    sdp_session_t sdp;
    check_equal((int)sdp_parse(raw, sdp_len, &sdp), 0);
    check_equal(sdp.media_count, 1);
    check_equal(sdp.media[0].mid, "0");

    /* Exact-length non-NUL buffers for the 4 *_re2c helpers */
    char dir_buf[4] = {'s', 'e', 'n', 'd'};
    check_equal((int)sdp_parse_direction_re2c(dir_buf, sizeof(dir_buf)), (int)SDP_DIRECTION_SENDRECV);
    char dir_ok[8] = {'r', 'e', 'c', 'v', 'o', 'n', 'l', 'y'};
    check_equal((int)sdp_parse_direction_re2c(dir_ok, sizeof(dir_ok)), (int)SDP_DIRECTION_RECVONLY);

    char mt_buf[5] = {'v', 'i', 'd', 'e', 'o'};
    check_equal((int)sdp_parse_media_type_re2c(mt_buf, sizeof(mt_buf)), (int)SDP_MEDIA_VIDEO);
    char mt_part[3] = {'a', 'u', 'd'};
    check_equal((int)sdp_parse_media_type_re2c(mt_part, sizeof(mt_part)), (int)SDP_MEDIA_UNKNOWN);

    char role_buf[6] = {'a', 'c', 't', 'i', 'v', 'e'};
    check_equal((int)sdp_parse_setup_role_re2c(role_buf, sizeof(role_buf)), (int)SDP_ROLE_ACTIVE);

    char codec_buf[4] = {'O', 'p', 'u', 's'};
    check_equal(sdp_match_codec_name_re2c(codec_buf, sizeof(codec_buf)), 1);
}

void test_parse_rejects_cross_line_smuggling_and_invalid_version(void) {
    sdp_session_t sdp;

    /* Empty SDP and invalid version */
    check_equal(sdp_parse("", 0, &sdp), -1);
    check_equal(sdp_parse("\r\n\r\n", 4, &sdp), -1);
    static const char bad_ver[] = "v=999\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n";
    check_equal(sdp_parse(bad_ver, sizeof(bad_ver) - 1, &sdp), -1);

    /* Cross-line rtpmap / fingerprint smuggling */
    static const char smuggled_rtpmap[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=rtpmap:111\r\nopus/48000/2\r\n";
    check_equal(sdp_parse(smuggled_rtpmap, sizeof(smuggled_rtpmap) - 1, &sdp), -1);

    static const char smuggled_fp[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=fingerprint:sha-256\r\nAA:BB:CC\r\n";
    check_equal(sdp_parse(smuggled_fp, sizeof(smuggled_fp) - 1, &sdp), -1);

    /* Bare CR smuggling inside a line */
    static const char bare_cr[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=mid:0\ra=sendonly\n";
    check_equal(sdp_parse(bare_cr, sizeof(bare_cr) - 1, &sdp), -1);

    /* rtcp-fb must stay strictly within its own line and not bleed from later lines */
    static const char rtcp_fb_isolated[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=rtpmap:96 VP8/90000\r\n"
        "a=rtcp-fb:96 nack\r\n"
        "a=fmtp:96 comment=pli_fir_goog-remb_transport-cc\r\n";
    check_equal(sdp_parse(rtcp_fb_isolated, sizeof(rtcp_fb_isolated) - 1, &sdp), 0);
    check_equal(sdp.media[0].codecs[0].supports_nack, 1);
    check_equal(sdp.media[0].codecs[0].supports_pli, 0);
    check_equal(sdp.media[0].codecs[0].supports_fir, 0);
    check_equal(sdp.media[0].codecs[0].supports_remb, 0);
    check_equal(sdp.media[0].codecs[0].supports_transport_cc, 0);
}

void test_serialize_rejects_crlf_injection_and_bad_counts(void) {
    sdp_session_t sdp;
    char out[4096];

    sdp_session_init(&sdp);
    check_null(sdp_add_audio(&sdp, "0\r\na=evil", SDP_DIRECTION_SENDRECV));
    check_equal(sdp.media_count, 0);

    sdp_media_t *m = sdp_add_audio(&sdp, "0", SDP_DIRECTION_SENDRECV);
    check_not_null(m);
    check_equal(sdp_media_add_extension(m, 1, "urn:bad\r\nline"), -1);
    check_equal(sdp_media_add_ssrc(m, 42, "bad\ncname", NULL), -1);
    sdp_media_set_ice(m, "bad\r\nufrag", "bad\npwd");
    check_equal(m->ice_ufrag, "");
    check_equal(m->ice_pwd, "");

    /* Direct struct tampering with CRLF must be rejected by sdp_generate */
    sdp_media_set_ice(m, "goodufrag", "goodpwd");
    strcpy(m->ice_ufrag, "ok\r\na=injected");
    check_equal(sdp_generate(&sdp, out, sizeof(out)), -1);
    check_equal(out, "");

    /* Out-of-bounds media_count must be rejected */
    sdp_session_init(&sdp);
    sdp.media_count = SDP_MAX_MEDIA_SECTIONS + 1;
    check_equal(sdp_generate(&sdp, out, sizeof(out)), -1);
}

void test_parse_more_than_max_codecs_and_validation(void) {
    static const char many_pts[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96 97 98 99 100 101 102 103 104 105 106 107 108 109 110 111 112 113\r\n"
        "a=rtpmap:96 VP8/90000\r\n"
        "a=rtpmap:112 H264/90000\r\n"
        "a=rtpmap:113 rtx/90000\r\n";
    sdp_session_t sdp;
    check_equal(sdp_parse(many_pts, sizeof(many_pts) - 1, &sdp), 0);
    check_equal(sdp.media[0].codec_count, SDP_MAX_CODECS);
    check_equal(sdp.media[0].codecs[0].name, "VP8");

    /* Invalid clock rate / channels */
    static const char bad_rate[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=rtpmap:111 opus/0/2\r\n";
    check_equal(sdp_parse(bad_rate, sizeof(bad_rate) - 1, &sdp), -1);

    /* Invalid media port */
    static const char bad_port[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=audio 70000 UDP/TLS/RTP/SAVPF 111\r\n";
    check_equal(sdp_parse(bad_port, sizeof(bad_port) - 1, &sdp), -1);
}

void test_parse_keywords_ssrc_merge_and_session_direction(void) {
    static const char sdp_text[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "a=recvonly\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=mid:0\r\n"
        "a=rtcp-mux-only\r\n"
        "a=sendonly-ext\r\n"
        "a=setup:active-extra\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=ssrc:12345 cname:alice@host\r\n"
        "a=ssrc:12345 msid:streamA trackA\r\n"
        "a=ssrc:67890 cname:bob@host\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=mid:1\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 VP8/90000\r\n";
    sdp_session_t sdp;
    check_equal(sdp_parse(sdp_text, sizeof(sdp_text) - 1, &sdp), 0);
    check_equal(sdp.media_count, 2);

    /* Media 0 inherits session recvonly, rejects prefix-matched keywords */
    check_equal((int)sdp.media[0].direction, (int)SDP_DIRECTION_RECVONLY);
    check_equal(sdp.media[0].rtcp_mux, 0);
    check_equal((int)sdp.media[0].setup, (int)SDP_ROLE_ACTPASS);

    /* SSRC 12345 merged cname + msid into single slot */
    check_equal(sdp.media[0].ssrc_count, 2);
    check_equal(sdp.media[0].ssrcs[0].ssrc, 12345u);
    check_equal(sdp.media[0].ssrcs[0].cname, "alice@host");
    check_equal(sdp.media[0].ssrcs[0].msid, "streamA");
    check_equal(sdp.media[0].ssrcs[0].track_id, "trackA");
    check_equal(sdp.media[0].ssrcs[1].ssrc, 67890u);
    check_equal(sdp.media[0].ssrcs[1].cname, "bob@host");

    /* Media 1 explicitly overrides inherited direction */
    check_equal((int)sdp.media[1].direction, (int)SDP_DIRECTION_SENDONLY);
}

void test_build_answer_negotiates_dtls_setup_role(void) {
    sdp_session_t local, remote, answer;
    const sdp_codec_t opus = {.payload_type = 111, .name = "opus", .clock_rate = 48000, .channels = 2};

    /* Offer actpass + local actpass -> answer active */
    sdp_session_init(&local);
    sdp_session_init(&remote);
    sdp_media_t *lm = sdp_add_audio(&local, "0", SDP_DIRECTION_SENDRECV);
    sdp_media_t *rm = sdp_add_audio(&remote, "0", SDP_DIRECTION_SENDRECV);
    sdp_media_add_codec(lm, &opus);
    sdp_media_add_codec(rm, &opus);
    sdp_media_set_fingerprint(lm, "sha-256", "AA:BB");
    sdp_media_set_fingerprint(rm, "sha-256", "CC:DD");
    lm->setup = SDP_ROLE_ACTPASS;
    rm->setup = SDP_ROLE_ACTPASS;
    check_equal(sdp_build_answer(&local, &remote, &answer), 0);
    check_equal((int)answer.media[0].setup, (int)SDP_ROLE_ACTIVE);

    /* Offer actpass + local passive -> answer passive */
    lm->setup = SDP_ROLE_PASSIVE;
    rm->setup = SDP_ROLE_ACTPASS;
    check_equal(sdp_build_answer(&local, &remote, &answer), 0);
    check_equal((int)answer.media[0].setup, (int)SDP_ROLE_PASSIVE);

    /* Offer active -> answer passive */
    lm->setup = SDP_ROLE_ACTPASS;
    rm->setup = SDP_ROLE_ACTIVE;
    check_equal(sdp_build_answer(&local, &remote, &answer), 0);
    check_equal((int)answer.media[0].setup, (int)SDP_ROLE_PASSIVE);

    /* Offer passive -> answer active */
    rm->setup = SDP_ROLE_PASSIVE;
    check_equal(sdp_build_answer(&local, &remote, &answer), 0);
    check_equal((int)answer.media[0].setup, (int)SDP_ROLE_ACTIVE);
}

spec("test_sdp_parser") {
  it("round-trips an explicit RTCP port alongside RTP") {
    static const char offer[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\n"
        "c=IN IP4 127.0.0.1\r\nt=0 0\r\n"
        "m=audio 5000 RTP/AVP 8\r\na=rtcp:6020 IN IP4 127.0.0.1\r\n"
        "m=video 7000 RTP/AVP 96\r\na=rtcp:65536\r\n";
    static sdp_session_t parsed;
    check_equal(sdp_parse(offer, sizeof(offer) - 1, &parsed), 0);
    check_equal((int)parsed.media[0].port, 5000);
    check_equal((int)parsed.media[0].rtcp_port, 6020);
    check_equal((int)parsed.media[1].rtcp_port, 0);

    char wire[1024];
    int bytes = sdp_generate(&parsed, wire, sizeof(wire));
    check(bytes > 0);
    check_not_null(strstr(wire, "a=rtcp:6020\r\n"));
    check_null(strstr(wire, "a=rtcp:65536"));
    check_equal(sdp_parse(wire, (size_t)bytes, &parsed), 0);
    check_equal((int)parsed.media[0].rtcp_port, 6020);
  }
  it("answers in offer order with static payloads, directions, and rejected formats") {
    static const char offer[] =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=video 5000 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
        "m=audio 5002 RTP/AVP 0 8 109\r\na=rtpmap:109 opus/48000/2\r\na=sendonly\r\n";
    static sdp_session_t local, remote, answer;
    check_equal(sdp_parse(offer, sizeof(offer) - 1, &remote), 0);
    check_equal(remote.media[1].codecs[0].name, "PCMU");
    check_equal(remote.media[1].codecs[1].name, "PCMA");
    check_equal(remote.media[1].codecs[1].clock_rate, 8000);
    sdp_session_init(&local);
    sdp_media_t* audio = sdp_add_audio(&local, NULL, SDP_DIRECTION_SENDRECV);
    check_not_null(audio);
    strcpy(audio->protocol, "RTP/AVP");
    audio->port = 6000;
    const sdp_codec_t opus = {.payload_type = 111, .name = "opus", .clock_rate = 48000, .channels = 2};
    check_equal(sdp_media_add_codec(audio, &opus), 0);
    check_equal(sdp_build_answer(&local, &remote, &answer), 0);
    check_equal(answer.media_count, 2);
    check_equal(answer.media[0].type, SDP_MEDIA_VIDEO);
    check_equal((int)answer.media[0].port, 0);
    check_equal(answer.media[0].codecs[0].payload_type, 96);
    check_equal((int)answer.media[1].port, 6000);
    check_equal(answer.media[1].direction, SDP_DIRECTION_RECVONLY);
    check_equal(answer.media[1].codecs[0].payload_type, 109);
    audio->codecs[0].channels = 1;
    char wire[1024];
    int bytes = sdp_generate_answer(&local, &remote, wire, sizeof(wire));
    check(bytes > 0);
    check_not_null(strstr(wire, "m=audio 0 RTP/AVP 0\r\n"));
    check_null(strstr(wire, "a=rtpmap:111"));
  }
  before_each() { setUp(); }
  after_each() { tearDown(); }
  it("test_parse_audio_sdp") { test_parse_audio_sdp(); };
  it("test_parse_datachannel_sdp") { test_parse_datachannel_sdp(); };
  it("test_parse_session_level_dtls_attributes") { test_parse_session_level_dtls_attributes(); };
  it("test_parse_origin_preserves_uint64_version") { test_parse_origin_preserves_uint64_version(); };
  it("test_parse_candidates") { test_parse_candidates(); };
  it("test_parse_codecs") { test_parse_codecs(); };
  it("test_parse_extmap") { test_parse_extmap(); };
  it("test_parse_extmap_ignores_overflow") { test_parse_extmap_ignores_overflow(); };
  it("test_generate_sdp") { test_generate_sdp(); };
  it("test_generate_sdp_rejects_truncated_output") { test_generate_sdp_rejects_truncated_output(); };
  it("test_generate_session_id_rejects_truncation") { test_generate_session_id_rejects_truncation(); };
  it("test_roundtrip") { test_roundtrip(); };
  it("test_find_functions") { test_find_functions(); };
  it("test_generate_ice_credentials") { test_generate_ice_credentials(); };
  it("test_parse_non_nul_terminated_and_re2c_helpers") { test_parse_non_nul_terminated_and_re2c_helpers(); };
  it("test_parse_rejects_cross_line_smuggling_and_invalid_version") { test_parse_rejects_cross_line_smuggling_and_invalid_version(); };
  it("test_serialize_rejects_crlf_injection_and_bad_counts") { test_serialize_rejects_crlf_injection_and_bad_counts(); };
  it("test_parse_more_than_max_codecs_and_validation") { test_parse_more_than_max_codecs_and_validation(); };
  it("test_parse_keywords_ssrc_merge_and_session_direction") { test_parse_keywords_ssrc_merge_and_session_direction(); };
  it("test_build_answer_negotiates_dtls_setup_role") { test_build_answer_negotiates_dtls_setup_role(); };
}
