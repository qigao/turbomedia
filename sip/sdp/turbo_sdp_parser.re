// re2c $INPUT -o $OUTPUT
/**
 * @file turbo_sdp_parser.re
 * @brief SDP Parser using re2c
 *
 * RFC 4566 (SDP) + WebRTC extensions parser using re2c state machine.
 * Follows the same pattern as mqtt_topic_parser.re for consistency.
 *
 * Build: re2c -o turbo_sdp_parser.c turbo_sdp_parser.re
 */

#include <stddef.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "turbo_sdp_internal.h"

// Suppress MSVC warnings
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4101)
#pragma warning(disable: 4701)
#pragma warning(disable: 4703)
#endif

#define SDP_MAX_LINE_LENGTH 4096

/* =============================================================================
 * Forward Declarations
 * ============================================================================= */

static int parse_origin_line(sdp_session_t *sdp, const char *line);
static int parse_media_line(sdp_session_t *sdp, const char *line, sdp_media_t **out_media);
static int parse_attribute_line(sdp_media_t *media, const char *line, int *direction_set);
static int parse_rtpmap(sdp_media_t *media, const char *value);
static int parse_fmtp(sdp_media_t *media, const char *value);
static int parse_candidate(sdp_media_t *media, const char *line);
static int parse_fingerprint(sdp_media_t *media, const char *value);
static int parse_extmap(sdp_media_t *media, const char *value);

/* =============================================================================
 * re2c-based Utility Parsers
 * ============================================================================= */

/**
 * @brief Parse direction string to enum using re2c
 * @param str Direction string (sendrecv, sendonly, recvonly, inactive)
 * @param len Length of string
 * @return sdp_direction_t enum value
 */
sdp_direction_t sdp_parse_direction_re2c(const char *str, size_t len) {
    if (!str || len == 0 || len > 8) {
        return SDP_DIRECTION_SENDRECV;
    }

    char buf[9];
    memcpy(buf, str, len);
    buf[len] = '\0';

    const char *YYCURSOR = buf;
    const char *YYLIMIT = buf + len;
    const char *YYMARKER = buf;
    (void)YYMARKER;

    /*!re2c
      re2c:define:YYCTYPE = "char";
      re2c:define:YYLIMIT = "YYLIMIT";
      re2c:yyfill:enable = 0;

      "sendrecv" { return (YYCURSOR == YYLIMIT) ? SDP_DIRECTION_SENDRECV : SDP_DIRECTION_SENDRECV; }
      "sendonly" { return (YYCURSOR == YYLIMIT) ? SDP_DIRECTION_SENDONLY : SDP_DIRECTION_SENDRECV; }
      "recvonly" { return (YYCURSOR == YYLIMIT) ? SDP_DIRECTION_RECVONLY : SDP_DIRECTION_SENDRECV; }
      "inactive" { return (YYCURSOR == YYLIMIT) ? SDP_DIRECTION_INACTIVE : SDP_DIRECTION_SENDRECV; }
      *          { return SDP_DIRECTION_SENDRECV; }
    */
}

/**
 * @brief Parse media type string to enum using re2c
 * @param str Media type string (audio, video, application)
 * @param len Length of string
 * @return sdp_media_type_t enum value
 */
sdp_media_type_t sdp_parse_media_type_re2c(const char *str, size_t len) {
    if (!str || len == 0 || len > 11) {
        return SDP_MEDIA_UNKNOWN;
    }

    char buf[12];
    memcpy(buf, str, len);
    buf[len] = '\0';

    const char *YYCURSOR = buf;
    const char *YYLIMIT = buf + len;
    const char *YYMARKER = buf;
    (void)YYMARKER;

    /*!re2c
      re2c:define:YYCTYPE = "char";
      re2c:define:YYLIMIT = "YYLIMIT";
      re2c:yyfill:enable = 0;

      "audio"       { return (YYCURSOR == YYLIMIT) ? SDP_MEDIA_AUDIO : SDP_MEDIA_UNKNOWN; }
      "video"       { return (YYCURSOR == YYLIMIT) ? SDP_MEDIA_VIDEO : SDP_MEDIA_UNKNOWN; }
      "application" { return (YYCURSOR == YYLIMIT) ? SDP_MEDIA_APPLICATION : SDP_MEDIA_UNKNOWN; }
      *             { return SDP_MEDIA_UNKNOWN; }
    */
}

/**
 * @brief Parse setup role string to enum using re2c
 * @param str Setup role string (actpass, active, passive)
 * @param len Length of string
 * @return sdp_setup_role_t enum value
 */
sdp_setup_role_t sdp_parse_setup_role_re2c(const char *str, size_t len) {
    if (!str || len == 0 || len > 7) {
        return SDP_ROLE_ACTPASS;
    }

    char buf[8];
    memcpy(buf, str, len);
    buf[len] = '\0';

    const char *YYCURSOR = buf;
    const char *YYLIMIT = buf + len;
    const char *YYMARKER = buf;
    (void)YYMARKER;

    /*!re2c
      re2c:define:YYCTYPE = "char";
      re2c:define:YYLIMIT = "YYLIMIT";
      re2c:yyfill:enable = 0;

      "actpass" { return (YYCURSOR == YYLIMIT) ? SDP_ROLE_ACTPASS : SDP_ROLE_ACTPASS; }
      "active"  { return (YYCURSOR == YYLIMIT) ? SDP_ROLE_ACTIVE : SDP_ROLE_ACTPASS; }
      "passive" { return (YYCURSOR == YYLIMIT) ? SDP_ROLE_PASSIVE : SDP_ROLE_ACTPASS; }
      *         { return SDP_ROLE_ACTPASS; }
    */
}

/**
 * @brief Case-insensitive codec name matching using re2c
 * @param name Codec name to match
 * @param len Length of name
 * @return Codec type identifier (for common codecs) or -1 for unknown
 */
int sdp_match_codec_name_re2c(const char *name, size_t len) {
    if (!name || len == 0 || len > 16) {
        return -1;
    }

    unsigned char buf[17];
    memcpy(buf, name, len);
    buf[len] = '\0';

    const unsigned char *YYCURSOR = buf;
    const unsigned char *YYLIMIT = buf + len;
    const unsigned char *YYMARKER = buf;
    (void)YYMARKER;

    /*!re2c
      re2c:define:YYCTYPE = "unsigned char";
      re2c:define:YYLIMIT = "YYLIMIT";
      re2c:yyfill:enable = 0;
      re2c:flags:case-insensitive = 1;

      // Audio codecs
      "opus"    { return (YYCURSOR == YYLIMIT) ? 1 : -1; }
      "pcmu"    { return (YYCURSOR == YYLIMIT) ? 2 : -1; }
      "pcma"    { return (YYCURSOR == YYLIMIT) ? 3 : -1; }
      "g722"    { return (YYCURSOR == YYLIMIT) ? 4 : -1; }
      "isac"    { return (YYCURSOR == YYLIMIT) ? 5 : -1; }
      "ilbc"    { return (YYCURSOR == YYLIMIT) ? 6 : -1; }
      
      // Video codecs
      "vp8"     { return (YYCURSOR == YYLIMIT) ? 10 : -1; }
      "vp9"     { return (YYCURSOR == YYLIMIT) ? 11 : -1; }
      "h264"    { return (YYCURSOR == YYLIMIT) ? 12 : -1; }
      "h265"    { return (YYCURSOR == YYLIMIT) ? 13 : -1; }
      "av1"     { return (YYCURSOR == YYLIMIT) ? 14 : -1; }
      
      // RTX (retransmission)
      "rtx"     { return (YYCURSOR == YYLIMIT) ? 20 : -1; }
      "red"     { return (YYCURSOR == YYLIMIT) ? 21 : -1; }
      "ulpfec"  { return (YYCURSOR == YYLIMIT) ? 22 : -1; }
      "flexfec" { return (YYCURSOR == YYLIMIT) ? 23 : -1; }
      
      *         { return -1; }
    */
}

/* =============================================================================
 * Main SDP Parser
 * ============================================================================= */

/**
 * @brief Parse SDP string into session structure
 */
int sdp_parse_attributes(const char *sdp_str, size_t len, sdp_session_t *sdp,
                         sdp_read_attribute read, void *context) {
    if (!sdp_str || len == 0 || !sdp)
        return -1;

    sdp_session_init(sdp);

    const char *cursor = sdp_str;
    const char *const input_end = sdp_str + len;
    sdp_media_t *current_media = NULL;
    sdp_media_t session_attributes;
    int session_direction_set = 0;
    int parsed_any_line = 0;
    char line_buf[SDP_MAX_LINE_LENGTH];

    memset(&session_attributes, 0, sizeof(session_attributes));

    while (cursor < input_end) {
        const char *line_start = cursor;
        const char *nl = (const char *)memchr(cursor, '\n', (size_t)(input_end - cursor));
        const char *line_end = nl ? nl : input_end;
        cursor = nl ? (nl + 1) : input_end;

        /* Strip optional single trailing CR before LF/EOF */
        if (line_end > line_start && line_end[-1] == '\r') {
            line_end--;
        }

        size_t line_len = (size_t)(line_end - line_start);
        /* Reject embedded NUL or bare CR inside a line (prevents CRLF smuggling) */
        if (memchr(line_start, '\0', line_len) != NULL ||
            memchr(line_start, '\r', line_len) != NULL) {
            return -1;
        }
        /* Skip empty lines */
        if (line_len == 0) {
            continue;
        }
        if (line_len >= sizeof(line_buf)) {
            return -1;
        }

        memcpy(line_buf, line_start, line_len);
        line_buf[line_len] = '\0';
        parsed_any_line = 1;

        const char *YYCURSOR = line_buf;
        const char *YYMARKER = line_buf;
        (void)YYMARKER;

        /*!re2c
            re2c:define:YYCTYPE = "char";
            re2c:yyfill:enable = 0;

            END = "\x00";
            CHAR = [^\r\n\x00];
            LINE = CHAR+;

            // Version line: only v=0 is valid per RFC 4566
            "v=0" END {
                continue;
            }

            "v=" CHAR* END {
                return -1;
            }

            // Origin line: o=- 123456 2 IN IP4 127.0.0.1
            "o=" LINE END {
                if (parse_origin_line(sdp, line_buf + 2) < 0)
                    return -1;
                continue;
            }

            "o=" END {
                return -1;
            }

            // Session name: s=-
            "s=" CHAR* END {
                continue;
            }

            // Timing: t=0 0
            "t=" LINE END {
                continue;
            }

            // Connection: c=IN IP4 0.0.0.0
            "c=" LINE END {
                const char *start = line_buf + 2;
                if (strncmp(start, "IN IP4 ", 7) == 0 || strncmp(start, "IN IP6 ", 7) == 0) {
                    start += 7;
                    const char *addr_end = start;
                    while (*addr_end && *addr_end != ' ' && *addr_end != '\t') addr_end++;
                    sdp_media_t *media = current_media ? current_media : &session_attributes;
                    size_t addr_size = (size_t)(addr_end - start);
                    if (addr_size > 0 && addr_size < sizeof(media->connection_addr)) {
                        memcpy(media->connection_addr, start, addr_size);
                        media->connection_addr[addr_size] = '\0';
                    }
                }
                continue;
            }

            // Media line: m=audio 9 UDP/TLS/RTP/SAVPF 111
            "m=" LINE END {
                if (parse_media_line(sdp, line_buf + 2, &current_media) < 0)
                    return -1;
                /* DTLS fingerprint/setup, ICE credentials, connection address, and
                 * session-level direction may be signaled before m=. Inherit them
                 * into each media section; explicit media attributes parsed below
                 * override these defaults. */
                if (session_attributes.connection_addr[0])
                    memcpy(current_media->connection_addr, session_attributes.connection_addr,
                           sizeof(current_media->connection_addr));
                if (session_attributes.ice_ufrag[0] && !current_media->ice_ufrag[0])
                    memcpy(current_media->ice_ufrag, session_attributes.ice_ufrag,
                           sizeof(current_media->ice_ufrag));
                if (session_attributes.ice_pwd[0] && !current_media->ice_pwd[0])
                    memcpy(current_media->ice_pwd, session_attributes.ice_pwd,
                           sizeof(current_media->ice_pwd));
                if (session_attributes.fingerprint_hash[0] &&
                    !current_media->fingerprint_hash[0])
                    memcpy(current_media->fingerprint_hash,
                           session_attributes.fingerprint_hash,
                           sizeof(current_media->fingerprint_hash));
                if (session_attributes.fingerprint[0] && !current_media->fingerprint[0])
                    memcpy(current_media->fingerprint, session_attributes.fingerprint,
                           sizeof(current_media->fingerprint));
                if (session_attributes.setup != SDP_ROLE_ACTPASS &&
                    current_media->setup == SDP_ROLE_ACTPASS)
                    current_media->setup = session_attributes.setup;
                if (session_direction_set)
                    current_media->direction = session_attributes.direction;
                continue;
            }

            "m=" END {
                return -1;
            }

            // Attribute line: a=...
            "a=" LINE END {
                const char *attr = line_buf + 2;
                if (read) {
                    if (read(context, current_media ? sdp->media_count - 1 : -1,
                             attr, line_len - 2) != 0)
                        return -1;
                }
                if (strncmp(attr, "ice-options:", 12) == 0) {
                    const char *p = attr + 12;
                    while (*p) {
                        while (*p == ' ' || *p == '\t') p++;
                        const char *token = p;
                        while (*p && *p != ' ' && *p != '\t') p++;
                        size_t token_len = (size_t)(p - token);
                        if (token_len == sizeof("trickle") - 1 &&
                            memcmp(token, "trickle", sizeof("trickle") - 1) == 0) {
                            sdp->ice_trickle = 1;
                        }
                    }
                    continue;
                }
                if (strncmp(attr, "group:BUNDLE", 12) == 0 &&
                    (attr[12] == '\0' || attr[12] == ' ' || attr[12] == '\t')) {
                    const char *p = attr + 12;
                    int idx = 0;
                    while (*p && idx < SDP_MAX_MEDIA_SECTIONS) {
                        while (*p == ' ' || *p == '\t') p++;
                        if (*p) {
                            const char *mid_start = p;
                            while (*p && *p != ' ' && *p != '\t') p++;
                            size_t mid_len = (size_t)(p - mid_start);
                            if (mid_len > 0 && mid_len < sizeof(sdp->bundle_mids[idx])) {
                                memcpy(sdp->bundle_mids[idx], mid_start, mid_len);
                                sdp->bundle_mids[idx][mid_len] = '\0';
                                idx++;
                            }
                        }
                    }
                    sdp->bundle_count = idx;
                    continue;
                }
                if (parse_attribute_line(current_media ? current_media : &session_attributes,
                                         attr, current_media ? NULL : &session_direction_set) < 0)
                    return -1;
                continue;
            }

            // Other RFC 4566 single-letter line types (i=, u=, e=, p=, b=, k=, z=, r=) - skip
            [a-z] "=" CHAR* END {
                continue;
            }

            * {
                return -1;
            }
        */
    }

    return parsed_any_line ? 0 : -1;
}

int sdp_parse(const char *sdp_str, size_t len, sdp_session_t *sdp) {
    return sdp_parse_attributes(sdp_str, len, sdp, NULL, NULL);
}

/* =============================================================================
 * Session-Level Parsers
 * ============================================================================= */

static int parse_origin_line(sdp_session_t *sdp, const char *line) {
    char username[64];
    char session_id[32];
    uint64_t version;
    char addr[64];

    if (sscanf(line, "%63s %31s %" SCNu64 " IN IP%*d %63s",
               username, session_id, &version, addr) == 4) {
        strncpy(sdp->username, username, sizeof(sdp->username) - 1);
        sdp->username[sizeof(sdp->username) - 1] = '\0';
        strncpy(sdp->session_id, session_id, sizeof(sdp->session_id) - 1);
        sdp->session_id[sizeof(sdp->session_id) - 1] = '\0';
        sdp->session_version = version;
        strncpy(sdp->origin_addr, addr, sizeof(sdp->origin_addr) - 1);
        sdp->origin_addr[sizeof(sdp->origin_addr) - 1] = '\0';
        return 0;
    }
    return -1;
}

/* =============================================================================
 * Media-Level Parsers
 * ============================================================================= */

static int parse_media_line(sdp_session_t *sdp, const char *line, sdp_media_t **out_media) {
    if (sdp->media_count < 0 || sdp->media_count >= SDP_MAX_MEDIA_SECTIONS)
        return -1;

    sdp_media_t *media = &sdp->media[sdp->media_count];
    memset(media, 0, sizeof(*media));

    const char *YYCURSOR = line;
    const char *YYMARKER = line;
    (void)YYMARKER;

    /*!re2c
        re2c:define:YYCTYPE = "char";
        re2c:yyfill:enable = 0;

        // Match "audio 9 UDP/TLS/RTP/SAVPF 111 112"
        "audio" {
            media->type = SDP_MEDIA_AUDIO;
            goto parse_port;
        }

        "video" {
            media->type = SDP_MEDIA_VIDEO;
            goto parse_port;
        }

        "application" {
            media->type = SDP_MEDIA_APPLICATION;
            goto parse_port;
        }

        * {
            return -1;
        }
    */

parse_port:
    {
        const char *p = YYCURSOR;
        if (*p != ' ' && *p != '\t')
            return -1;
        while (*p == ' ' || *p == '\t') p++;

        if (*p < '0' || *p > '9')
            return -1;
        unsigned long port_val = 0;
        while (*p >= '0' && *p <= '9') {
            port_val = port_val * 10ul + (unsigned long)(*p - '0');
            if (port_val > UINT16_MAX)
                return -1;
            p++;
        }

        if (*p != ' ' && *p != '\t')
            return -1;
        while (*p == ' ' || *p == '\t') p++;

        const char *proto_start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t proto_len = (size_t)(p - proto_start);
        if (proto_len == 0 || proto_len >= sizeof(media->protocol))
            return -1;

        media->port = (uint16_t)port_val;
        memcpy(media->protocol, proto_start, proto_len);
        media->protocol[proto_len] = '\0';

        /* Parse space/tab-separated format list (payload types) */
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0') break;
            const char *tok_start = p;
            while (*p && *p != ' ' && *p != '\t') p++;

            int all_digits = (p > tok_start);
            long pt = 0;
            for (const char *d = tok_start; d < p; d++) {
                if (*d < '0' || *d > '9') {
                    all_digits = 0;
                    break;
                }
                if (pt <= 127) {
                    pt = pt * 10 + (*d - '0');
                }
            }
            if (all_digits && pt >= 0 && pt <= 127 && media->codec_count < SDP_MAX_CODECS) {
                sdp_codec_t *codec = &media->codecs[media->codec_count];
                codec->payload_type = (int)pt;
                if (media->type == SDP_MEDIA_AUDIO && strstr(media->protocol, "RTP/") &&
                    (pt == 0 || pt == 8)) {
                    strcpy(codec->name, pt == 0 ? "PCMU" : "PCMA");
                    codec->clock_rate = 8000;
                    codec->channels = 1;
                }
                media->codec_count++;
            }
        }

        sdp->media_count++;
        *out_media = media;
        return 0;
    }
}

/* =============================================================================
 * Attribute Parsers
 * ============================================================================= */

static void parse_rtcp_port(sdp_media_t *media, const char *value) {
    unsigned port = 0;
    if (*value < '0' || *value > '9') return;
    while (*value >= '0' && *value <= '9') {
        port = port * 10 + (unsigned)(*value++ - '0');
        if (port > UINT16_MAX) return;
    }
    if (!port) return;
    while (*value == ' ' || *value == '\t') ++value;
    if (!strncmp(value, "IN IP4 ", 7) || !strncmp(value, "IN IP6 ", 7)) {
        value += 7;
        const size_t length = strlen(media->connection_addr);
        if (!length || strncmp(value, media->connection_addr, length)) return;
        value += length;
        while (*value == ' ' || *value == '\t') ++value;
    }
    if (!*value)
        media->rtcp_port = (uint16_t)port;
}

static int parse_attribute_line(sdp_media_t *media, const char *line, int *direction_set) {
    const char *YYCURSOR = line;
    const char *YYMARKER = line;
    (void)YYMARKER;

    /*!re2c
        re2c:define:YYCTYPE = "char";
        re2c:yyfill:enable = 0;

        // rtpmap:111 opus/48000/2
        "rtpmap:" {
            return parse_rtpmap(media, YYCURSOR);
        }

        // fmtp:111 minptime=10;useinbandfec=1
        "fmtp:" {
            return parse_fmtp(media, YYCURSOR);
        }

        // candidate:1 1 udp 2130706431 192.168.1.1 54321 typ host
        "candidate:" {
            return parse_candidate(media, line);
        }

        "end-of-candidates" {
            if (*YYCURSOR != '\0' || media->end_of_candidates)
                return -1;
            media->end_of_candidates = 1;
            return 0;
        }

        // ice-ufrag:abcd
        "ice-ufrag:" {
            size_t len = strlen(YYCURSOR);
            if (len < sizeof(media->ice_ufrag)) {
                memcpy(media->ice_ufrag, YYCURSOR, len + 1);
            }
            return 0;
        }

        // ice-pwd:1234567890abcdef
        "ice-pwd:" {
            size_t len = strlen(YYCURSOR);
            if (len < sizeof(media->ice_pwd)) {
                memcpy(media->ice_pwd, YYCURSOR, len + 1);
            }
            return 0;
        }

        // fingerprint:sha-256 AA:BB:CC:...
        "fingerprint:" {
            return parse_fingerprint(media, YYCURSOR);
        }

        // setup:actpass|active|passive (must match complete attribute)
        "setup:actpass\x00" {
            media->setup = SDP_ROLE_ACTPASS;
            return 0;
        }

        "setup:active\x00" {
            media->setup = SDP_ROLE_ACTIVE;
            return 0;
        }

        "setup:passive\x00" {
            media->setup = SDP_ROLE_PASSIVE;
            return 0;
        }

        // mid:0
        "mid:" {
            size_t len = strlen(YYCURSOR);
            if (len < sizeof(media->mid)) {
                memcpy(media->mid, YYCURSOR, len + 1);
            }
            return 0;
        }

        "rtcp:" { parse_rtcp_port(media, YYCURSOR); return 0; }

        // rtcp-mux (must match complete attribute)
        "rtcp-mux\x00" {
            media->rtcp_mux = 1;
            return 0;
        }

        // extmap:1 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
        "extmap:" {
            return parse_extmap(media, YYCURSOR);
        }

        // sendrecv|sendonly|recvonly|inactive (must match complete attribute)
        "sendrecv\x00" {
            media->direction = SDP_DIRECTION_SENDRECV;
            if (direction_set) *direction_set = 1;
            return 0;
        }

        "sendonly\x00" {
            media->direction = SDP_DIRECTION_SENDONLY;
            if (direction_set) *direction_set = 1;
            return 0;
        }

        "recvonly\x00" {
            media->direction = SDP_DIRECTION_RECVONLY;
            if (direction_set) *direction_set = 1;
            return 0;
        }

        "inactive\x00" {
            media->direction = SDP_DIRECTION_INACTIVE;
            if (direction_set) *direction_set = 1;
            return 0;
        }

        // sctp-port:5000
        "sctp-port:" {
            media->sctp_port = atoi(YYCURSOR);
            return 0;
        }

        // max-message-size:262144
        "max-message-size:" {
            media->max_message_size = atoi(YYCURSOR);
            return 0;
        }

        // rtcp-fb (feedback) - bounded to current single line
        "rtcp-fb:" {
            if (*YYCURSOR < '0' || *YYCURSOR > '9')
                return 0;
            char *end = NULL;
            long pt = strtol(YYCURSOR, &end, 10);
            if (end == YYCURSOR || (*end != ' ' && *end != '\t') || pt < 0 || pt > 127)
                return 0;
            const char *p = end;
            while (*p == ' ' || *p == '\t') p++;

            for (int i = 0; i < media->codec_count; i++) {
                if (media->codecs[i].payload_type == (int)pt) {
                    if (strstr(p, "nack")) media->codecs[i].supports_nack = 1;
                    if (strstr(p, "pli")) media->codecs[i].supports_pli = 1;
                    if (strstr(p, "fir")) media->codecs[i].supports_fir = 1;
                    if (strstr(p, "goog-remb")) media->codecs[i].supports_remb = 1;
                    if (strstr(p, "transport-cc")) media->codecs[i].supports_transport_cc = 1;
                    break;
                }
            }
            return 0;
        }

        // ssrc:12345 cname:... / msid:<stream> [<track>] (merge by SSRC)
        "ssrc:" {
            if (*YYCURSOR < '0' || *YYCURSOR > '9')
                return 0;
            char *end = NULL;
            unsigned long long ssrc_val = strtoull(YYCURSOR, &end, 10);
            if (end == YYCURSOR || (*end != ' ' && *end != '\t') || ssrc_val > UINT32_MAX)
                return 0;

            uint32_t ssrc = (uint32_t)ssrc_val;
            sdp_ssrc_t *entry = NULL;
            for (int i = 0; i < media->ssrc_count; i++) {
                if (media->ssrcs[i].ssrc == ssrc) {
                    entry = &media->ssrcs[i];
                    break;
                }
            }
            if (!entry) {
                if (media->ssrc_count >= SDP_MAX_SSRCS)
                    return 0;
                entry = &media->ssrcs[media->ssrc_count++];
                memset(entry, 0, sizeof(*entry));
                entry->ssrc = ssrc;
            }

            const char *p = end;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "cname:", 6) == 0) {
                p += 6;
                size_t len = strlen(p);
                if (len < sizeof(entry->cname)) {
                    memcpy(entry->cname, p, len + 1);
                }
            } else if (strncmp(p, "msid:", 5) == 0) {
                p += 5;
                const char *stream_start = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                size_t stream_len = (size_t)(p - stream_start);
                if (stream_len > 0 && stream_len < sizeof(entry->msid)) {
                    memcpy(entry->msid, stream_start, stream_len);
                    entry->msid[stream_len] = '\0';
                }
                while (*p == ' ' || *p == '\t') p++;
                if (*p) {
                    const char *track_start = p;
                    while (*p && *p != ' ' && *p != '\t') p++;
                    size_t track_len = (size_t)(p - track_start);
                    if (track_len > 0 && track_len < sizeof(entry->track_id)) {
                        memcpy(entry->track_id, track_start, track_len);
                        entry->track_id[track_len] = '\0';
                    }
                }
            }
            return 0;
        }

        // Unknown attribute - skip
        * {
            return 0;
        }
    */
}

/* =============================================================================
 * Complex Value Parsers
 * ============================================================================= */

static int parse_rtpmap(sdp_media_t *media, const char *value) {
    int pt = -1;
    char name[32];
    int clock_rate = 0;
    int channels = 1;
    int matched;

    matched = sscanf(value, "%d %31[^/ \t]/%d/%d", &pt, name, &clock_rate, &channels);
    if (matched < 3) {
        channels = 1;
        matched = sscanf(value, "%d %31[^/ \t]/%d", &pt, name, &clock_rate);
    }
    if (matched < 3 || pt < 0 || pt > 127 || name[0] == '\0' ||
        clock_rate <= 0 || channels < 1) {
        return -1;
    }

    for (int i = 0; i < media->codec_count; i++) {
        if (media->codecs[i].payload_type == pt) {
            strncpy(media->codecs[i].name, name, sizeof(media->codecs[i].name) - 1);
            media->codecs[i].name[sizeof(media->codecs[i].name) - 1] = '\0';
            media->codecs[i].clock_rate = clock_rate;
            media->codecs[i].channels = channels;
            return 0;
        }
    }

    /* Valid rtpmap for a payload type dropped beyond SDP_MAX_CODECS: ignore cleanly. */
    return 0;
}

static int parse_fmtp(sdp_media_t *media, const char *value) {
    int pt;
    char fmtp[256];

    if (sscanf(value, "%d %255[^\r\n]", &pt, fmtp) == 2) {
        for (int i = 0; i < media->codec_count; i++) {
            if (media->codecs[i].payload_type == pt) {
                strncpy(media->codecs[i].fmtp, fmtp, sizeof(media->codecs[i].fmtp) - 1);
                media->codecs[i].fmtp[sizeof(media->codecs[i].fmtp) - 1] = '\0';
                return 0;
            }
        }
    }
    return 0;
}

static int parse_candidate(sdp_media_t *media, const char *line) {
    size_t length = strlen(line);
    if (length >= SDP_CANDIDATE_CAPACITY) return -1;
    return sdp_media_add_candidate(media, line);
}

static int parse_fingerprint(sdp_media_t *media, const char *value) {
    char hash[16];
    char fingerprint[128];

    if (sscanf(value, "%15s %127s", hash, fingerprint) == 2) {
        strncpy(media->fingerprint_hash, hash, sizeof(media->fingerprint_hash) - 1);
        media->fingerprint_hash[sizeof(media->fingerprint_hash) - 1] = '\0';
        strncpy(media->fingerprint, fingerprint, sizeof(media->fingerprint) - 1);
        media->fingerprint[sizeof(media->fingerprint) - 1] = '\0';
        return 0;
    }
    return -1;
}

static int parse_extmap(sdp_media_t *media, const char *value) {
    char *end = NULL;
    long id;
    const char *uri_start;
    const char *uri_end;
    size_t uri_len;
    sdp_extension_t *ext;

    if (!media || !value) {
        return -1;
    }
    if (media->extension_count >= SDP_MAX_EXTENSIONS) {
        return 0;
    }

    id = strtol(value, &end, 10);
    if (id <= 0 || id > 14 || !end || end == value) {
        return -1;
    }

    if (*end == '/') {
        while (*end && *end != ' ' && *end != '\t') {
            end++;
        }
    }
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    if (*end == '\0') {
        return -1;
    }

    uri_start = end;
    uri_end = uri_start;
    while (*uri_end && *uri_end != ' ' && *uri_end != '\t') {
        uri_end++;
    }

    uri_len = (size_t)(uri_end - uri_start);
    if (uri_len == 0 || uri_len >= sizeof(media->extensions[0].uri)) {
        return -1;
    }

    ext = &media->extensions[media->extension_count++];
    memset(ext, 0, sizeof(*ext));
    ext->id = (int)id;
    memcpy(ext->uri, uri_start, uri_len);
    ext->uri[uri_len] = '\0';
    return 0;
}

// Restore MSVC warning settings
#ifdef _MSC_VER
#pragma warning(pop)
#endif
