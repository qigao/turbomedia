#include "wire.h"

#include <core/fmt.h>
#include <errno.h>

static vstr take(vstr* rest, char delimiter)
{
    const char* end = memchr(rest->data, delimiter, rest->len);
    size_t length = end ? (size_t)(end - rest->data) : rest->len;
    vstr token = vstr_from_buf(rest->data, length);
    size_t consumed = length + (end != NULL);
    *rest = vstr_from_buf(rest->data + consumed, rest->len - consumed);
    return token;
}

static int equal(vstr text, const char* expected)
{
    return vstr_eq(text, vstr_from_cstr(expected));
}

static int ipv4(vstr text)
{
    uint8_t address[4];
    return gb28181_ipv4(text, address);
}

int gb28181_live_endpoint_parse(vstr text, uint8_t address[4], uint16_t* port)
{
    if (!text.data || !address || !port) return 0;
    const char* colon = memchr(text.data, ':', text.len);
    if (!colon) return 0;
    vstr host = take(&text, ':');
    uint32_t number;
    if (!gb28181_decimal(text, UINT16_MAX, &number) || !number || !gb28181_ipv4(host, address))
        return 0;
    *port = (uint16_t)number;
    return 1;
}

static int connection(vstr text, char address[16])
{
    if (!equal(take(&text, ' '), "IN") || !equal(take(&text, ' '), "IP4") ||
        !ipv4(text)) return 0;
    memcpy(address, text.data, text.len);
    address[text.len] = 0;
    return 1;
}

static int media(vstr value, gb28181_live_sdp_t* sdp, uint32_t* payloads)
{
    uint32_t port;
    if (!equal(take(&value, ' '), "video") ||
        !gb28181_decimal(take(&value, ' '), UINT16_MAX, &port) || !port ||
        !equal(take(&value, ' '), "RTP/AVP") ||
        !value.len || value.data[value.len - 1] == ' ' || value.data[value.len - 1] == '\t')
        return 0;
    sdp->port = (uint16_t)port;
    while (value.len) {
        uint32_t pt;
        if (!gb28181_decimal(take(&value, ' '), 127, &pt)) return 0;
        if (pt >= 96) *payloads |= UINT32_C(1) << (pt - 96);
    }
    return *payloads != 0;
}

int gb28181_live_sdp_parse(vstr body, gb28181_live_sdp_t* out)
{
    gb28181_live_sdp_t sdp = {0};
    unsigned seen = 0;
    uint32_t payloads = 0;
    uint32_t mapped_payloads = 0;
    char session_address[16] = {0};
    enum { VERSION = 1, ORIGIN = 2, PLAY = 4, TIME = 8, MEDIA = 16,
           DIRECTION = 32, PS = 64, SSRC = 128, CONNECTION = 256 };
    if (!out || !body.data || !body.len) return -EINVAL;
    if (body.len > GB28181_BODY_BYTES) return -E2BIG;
    if (memchr(body.data, 0, body.len)) return -EINVAL;
    while (body.len) {
        vstr line = take(&body, '\n');
        if (line.len && line.data[line.len - 1] == '\r') --line.len;
        if (line.len < 2 || line.data[1] != '=' || memchr(line.data, '\r', line.len))
            return -EINVAL;
        vstr value = vstr_from_buf(line.data + 2, line.len - 2);
        switch (line.data[0]) {
        case 'v':
            if (seen || !equal(value, "0")) return -EINVAL;
            seen |= VERSION;
            break;
        case 'o': {
            vstr id = take(&value, ' ');
            vstr session = take(&value, ' ');
            vstr version = take(&value, ' ');
            char origin_address[16];
            /* Some devices use a generic SDP origin user. Only a GB ID is
             * usable when originating a new offer or constructing Subject. */
            if ((seen & ORIGIN) || !id.len || !session.len || !version.len ||
                !connection(value, origin_address)) return -EINVAL;
            if (gb28181_id(id)) memcpy(sdp.device_id, id.data, id.len);
            seen |= ORIGIN;
            break;
        }
        case 's':
            if ((seen & PLAY) || !equal(value, "Play")) return -EINVAL;
            seen |= PLAY;
            break;
        case 'c': {
            char* address = (seen & MEDIA) ? sdp.address : session_address;
            if (*address || !connection(value, address)) return -EINVAL;
            seen |= CONNECTION;
            break;
        }
        case 't':
            if ((seen & TIME) || !equal(value, "0 0")) return -EINVAL;
            seen |= TIME;
            break;
        case 'm':
            if ((seen & MEDIA) || !media(value, &sdp, &payloads)) return -EINVAL;
            seen |= MEDIA;
            break;
        case 'a':
            if (equal(value, "sendonly") || equal(value, "recvonly")) {
                if (seen & DIRECTION) return -EINVAL;
                seen |= DIRECTION;
                sdp.send_only = equal(value, "sendonly");
            } else if (equal(value, "sendrecv") || equal(value, "inactive") ||
                       equal(value, "rtcp-mux") ||
                       (value.len >= 5 && !memcmp(value.data, "rtcp:", 5))) {
                return -ENOTSUP;
            } else if (value.len >= 7 && !memcmp(value.data, "rtpmap:", 7)) {
                vstr mapping = vstr_from_buf(value.data + 7, value.len - 7);
                uint32_t pt;
                if (!(seen & MEDIA) || !gb28181_decimal(take(&mapping, ' '), 127, &pt)) return -EINVAL;
                if (pt < 96) {
                    if (vstr_ieq(mapping, vstr_from_cstr("PS/90000"))) return -EINVAL;
                    break;
                }
                uint32_t bit = UINT32_C(1) << (pt - 96);
                if (!(payloads & bit) || (mapped_payloads & bit)) return -EINVAL;
                mapped_payloads |= bit;
                if (vstr_ieq(mapping, vstr_from_cstr("PS/90000"))) {
                    if (seen & PS) return -EINVAL;
                    sdp.payload_type = (uint8_t)pt;
                    seen |= PS;
                }
            }
            break;
        case 'y':
            if ((seen & SSRC) || value.len != 10 || value.data[0] != '0' ||
                !gb28181_decimal(value, UINT32_MAX, &sdp.ssrc) || !sdp.ssrc) return -EINVAL;
            seen |= SSRC;
            break;
        }
    }
    if (seen != (VERSION | ORIGIN | PLAY | TIME | MEDIA | DIRECTION | PS | SSRC | CONNECTION))
        return -EINVAL;
    if (!sdp.address[0]) memcpy(sdp.address, session_address, sizeof(sdp.address));
    if (!sdp.address[0]) return -EINVAL;
    *out = sdp;
    return 0;
}

int gb28181_live_sdp_write(const gb28181_live_sdp_t* sdp, tstr* out)
{
    char wire[256];
    if (!out || !sdp || !gb28181_fixed_id(sdp->device_id) ||
        !memchr(sdp->address, 0, sizeof(sdp->address)) ||
        !ipv4(vstr_from_cstr(sdp->address)) || !sdp->port || sdp->payload_type < 96 ||
        sdp->payload_type > 127 || !sdp->ssrc || sdp->ssrc > 999999999 ||
        (sdp->send_only != 0 && sdp->send_only != 1)) return -EINVAL;
    int size = fmt(wire, sizeof(wire),
        "v=0\r\no={} 0 0 IN IP4 {}\r\ns=Play\r\nc=IN IP4 {}\r\nt=0 0\r\n"
        "m=video {} RTP/AVP {}\r\na={}\r\na=rtpmap:{} PS/90000\r\ny={:010d}\r\n",
        sdp->device_id, sdp->address, sdp->address, (unsigned)sdp->port,
        (unsigned)sdp->payload_type, sdp->send_only ? "sendonly" : "recvonly",
        (unsigned)sdp->payload_type, (unsigned)sdp->ssrc);
    if (size <= 0 || (size_t)size >= sizeof(wire)) return -EIO;
    tstr body = tstr_from_v(vstr_from_buf(wire, (size_t)size));
    if (!body) return -ENOMEM;
    *out = body;
    return 0;
}
