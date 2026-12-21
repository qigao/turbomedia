#include "rtp.h"
#include "rtp-ext.h"
#include "rtp-payload.h"
#include "tinytest.h"

#include <string.h>

enum { XR_HEADER_BYTES = 8 };

static void *sender;
static void *receiver;
static struct {
    int count;
    int types[4];
    uint64_t ntp;
    rtcp_dlrr_t delay;
    int dlrr_count;
    rtcp_dlrr_t dlrr_first;
    rtcp_dlrr_t dlrr_last;
    int rle_count;
    uint16_t rle_begin;
    uint16_t rle_end;
    uint8_t rle_bytes[4];
    int prt_count;
    uint32_t prt_ts[4];
    rtcp_ecn_t ecn;
    int bye_bytes;
    const void *bye_reason;
    int sdes_seen;
    int sdes_type;
    int sdes_len;
    uint8_t sdes_data[8];
} received;

static void receive_report(void *user, const struct rtcp_msg_t *report)
{
    (void)user;
    if (received.count < 4)
        received.types[received.count] = report->type;
    ++received.count;

    if (report->type == (RTCP_XR | (RTCP_XR_RRT << 8)))
        received.ntp = report->u.xr.u.rrt;
    if (report->type == (RTCP_XR | (RTCP_XR_DLRR << 8))) {
        received.dlrr_count = report->u.xr.u.dlrr.count;
        if (report->u.xr.u.dlrr.count >= 1) {
            received.delay = report->u.xr.u.dlrr.dlrr[0];
            received.dlrr_first = report->u.xr.u.dlrr.dlrr[0];
            received.dlrr_last = report->u.xr.u.dlrr.dlrr[report->u.xr.u.dlrr.count - 1];
        }
    }
    if (report->type == (RTCP_XR | (RTCP_XR_LRLE << 8)) ||
        report->type == (RTCP_XR | (RTCP_XR_DRLE << 8))) {
        received.rle_count = report->u.xr.u.rle.count;
        received.rle_begin = (uint16_t)report->u.xr.u.rle.begin;
        received.rle_end = (uint16_t)report->u.xr.u.rle.end;
        if (report->u.xr.u.rle.chunk && report->u.xr.u.rle.count >= 24)
            memcpy(received.rle_bytes, report->u.xr.u.rle.chunk, 3);
    }
    if (report->type == (RTCP_XR | (RTCP_XR_PRT << 8))) {
        received.prt_count = report->u.xr.u.prt.count;
        for (int i = 0; i < report->u.xr.u.prt.count && i < 4; ++i)
            received.prt_ts[i] = report->u.xr.u.prt.timestamp[i];
    }
    if (report->type == (RTCP_XR | (RTCP_XR_ECN << 8)))
        received.ecn = report->u.xr.u.ecn;
    if (report->type == RTCP_BYE) {
        received.bye_bytes = report->u.bye.bytes;
        received.bye_reason = report->u.bye.reason;
    }
    if (report->type == RTCP_SDES) {
        received.sdes_seen = 1;
        received.sdes_type = report->type;
        received.sdes_len = report->u.sdes.len;
        if (report->u.sdes.data && report->u.sdes.len <= sizeof(received.sdes_data))
            memcpy(received.sdes_data, report->u.sdes.data, report->u.sdes.len);
    }
}

suite("RTCP extended reports") {
    before_each() {
        struct rtp_event_t events = {receive_report};
        memset(&received, 0, sizeof(received));
        sender = rtp_create(NULL, NULL, 1, 0, 90000, 64000, 1);
        receiver = rtp_create(&events, NULL, 2, 0, 90000, 64000, 0);
    };

    after_each() {
        if (sender)
            rtp_destroy(sender);
        if (receiver)
            rtp_destroy(receiver);
    };

    it("delivers the receiver timestamp and delay blocks in a single XR report") {
        uint8_t report[64], delay_report[64];
        const uint64_t ntp = UINT64_C(0x1234567823456789);
        rtcp_dlrr_t delay = {2, 0x12345678, 0x1000};
        rtcp_xr_t timestamp_block = {.u.rrt = ntp};
        rtcp_xr_t delay_block = {.u.dlrr = {&delay, 1}};
        check(sender != NULL);
        check(receiver != NULL);
        const int rrt_bytes = rtp_rtcp_xr(sender, report, sizeof(report), RTCP_XR_RRT, &timestamp_block);
        const int dlrr_bytes = rtp_rtcp_xr(sender, delay_report, sizeof(delay_report), RTCP_XR_DLRR, &delay_block);
        check_equal(rrt_bytes, XR_HEADER_BYTES + 12);
        check_equal(dlrr_bytes, XR_HEADER_BYTES + 16);
        /* RFC 3611 Section 2: XR header reserved/rc bits must be 0. */
        check_equal((int)report[0], 0x80);
        check_equal((int)delay_report[0], 0x80);

        // Combine the two encoded report blocks under one XR packet header.
        const int size = rrt_bytes + dlrr_bytes - XR_HEADER_BYTES;
        memcpy(report + rrt_bytes, delay_report + XR_HEADER_BYTES, dlrr_bytes - XR_HEADER_BYTES);
        report[3] = (uint8_t)(size / 4 - 1);

        check_equal(rtp_onreceived_rtcp(receiver, report, size), 0);
        check_equal(received.count, 2);
        check_equal(received.types[0], RTCP_XR | (RTCP_XR_RRT << 8));
        check_equal(received.types[1], RTCP_XR | (RTCP_XR_DLRR << 8));
        check_equal(received.ntp, ntp);
        check_equal(received.delay.ssrc, delay.ssrc);
        check_equal(received.delay.lrr, delay.lrr);
        check_equal(received.delay.dlrr, delay.dlrr);
    };

    it("packs and unpacks DLRR with more than 32 blocks and rejects overflow count") {
        rtcp_dlrr_t delays[40];
        uint8_t packet[600];
        for (int i = 0; i < 40; ++i) {
            delays[i].ssrc = (uint32_t)(100 + i);
            delays[i].lrr = (uint32_t)(0x10000 + i);
            delays[i].dlrr = (uint32_t)(0x20000 + i);
        }
        rtcp_xr_t block = {.u.dlrr = {delays, 40}};
        const int bytes = rtp_rtcp_xr(sender, packet, sizeof(packet), RTCP_XR_DLRR, &block);
        check_equal(bytes, XR_HEADER_BYTES + 4 + 40 * 12);
        check_equal((int)packet[0], 0x80);

        check_equal(rtp_onreceived_rtcp(receiver, packet, bytes), 0);
        check_equal(received.dlrr_count, 40);
        check_equal(received.dlrr_first.ssrc, 100u);
        check_equal(received.dlrr_last.ssrc, 139u);
        check_equal(received.dlrr_last.dlrr, (uint32_t)(0x20000 + 39));

        /* Guard against 16-bit block length truncation / signed overflow */
        rtcp_xr_t bad = {.u.dlrr = {delays, 21846}};
        check_equal(rtp_rtcp_xr(sender, packet, sizeof(packet), RTCP_XR_DLRR, &bad), -1);
    };

    it("unpacks LRLE and DRLE with 16-bit sequence wraparound and exact chunk offset") {
        uint8_t packet[24] = {
            0x80, RTCP_XR, 0x00, 0x05,       /* V=2, rc=0, PT=XR, length=5 (24B) */
            0x00, 0x00, 0x00, 0x01,          /* sender SSRC = 1 */
            RTCP_XR_LRLE, 0x00, 0x00, 0x03,  /* BT=1, block length=3 (16B) */
            0x11, 0x22, 0x33, 0x44,          /* source SSRC */
            0x00, 0x01, 0x00, 0x00,          /* begin_seq=1, end_seq=0 => num=65535 */
            0xA0, 0x01,                      /* Bit vector: bits at i=1 and i=14 */
            0x40, 0x02                       /* Run length: 1-run of 2 at i=15,16 */
        };
        check_equal(rtp_onreceived_rtcp(receiver, packet, sizeof(packet)), 0);
        check_equal(received.count, 1);
        check_equal(received.types[0], RTCP_XR | (RTCP_XR_LRLE << 8));
        check_equal(received.rle_count, 65535);
        check_equal((int)received.rle_begin, 1);
        check_equal((int)received.rle_end, 0);
        check_equal((int)received.rle_bytes[0], 0x40);
        check_equal((int)received.rle_bytes[1], 0x03);
        check_equal((int)received.rle_bytes[2], 0x80);

        memset(&received, 0, sizeof(received));
        packet[8] = RTCP_XR_DRLE;
        check_equal(rtp_onreceived_rtcp(receiver, packet, sizeof(packet)), 0);
        check_equal(received.count, 1);
        check_equal(received.types[0], RTCP_XR | (RTCP_XR_DRLE << 8));
        check_equal(received.rle_count, 65535);
        check_equal((int)received.rle_bytes[0], 0x40);
        check_equal((int)received.rle_bytes[1], 0x03);
        check_equal((int)received.rle_bytes[2], 0x80);
    };

    it("unpacks PRT with wraparound and reports actual decoded timestamp count") {
        const uint8_t packet[28] = {
            0x80, RTCP_XR, 0x00, 0x06,      /* V=2, rc=0, PT=XR, length=6 (28B) */
            0x00, 0x00, 0x00, 0x01,         /* sender SSRC = 1 */
            RTCP_XR_PRT, 0x00, 0x00, 0x04,  /* BT=3, block length=4 (20B) */
            0x11, 0x22, 0x33, 0x44,         /* source SSRC */
            0xFF, 0xFF, 0x00, 0x02,         /* begin=65535, end=2 => num=3 */
            0x11, 0x22, 0x33, 0x44,         /* timestamp 0 */
            0x55, 0x66, 0x77, 0x88          /* timestamp 1 (only 2 present) */
        };
        check_equal(rtp_onreceived_rtcp(receiver, packet, sizeof(packet)), 0);
        check_equal(received.count, 1);
        check_equal(received.types[0], RTCP_XR | (RTCP_XR_PRT << 8));
        check_equal(received.prt_count, 2);
        check_equal(received.prt_ts[0], 0x11223344u);
        check_equal(received.prt_ts[1], 0x55667788u);
    };

    it("round-trips XR ECN summary block with proper 4-byte block header offset") {
        uint8_t packet[64];
        rtcp_xr_t ecn_block;
        memset(&ecn_block, 0, sizeof(ecn_block));
        ecn_block.u.ecn.ext_highest_seq = 0xAABBCCDDu;
        ecn_block.u.ecn.ect[0] = 100;
        ecn_block.u.ecn.ect[1] = 200;
        ecn_block.u.ecn.ect_ce_counter = 3;
        ecn_block.u.ecn.not_ect_counter = 4;
        ecn_block.u.ecn.lost_packets_counter = 5;
        ecn_block.u.ecn.duplication_counter = 6;

        const int bytes = rtp_rtcp_xr(sender, packet, sizeof(packet), RTCP_XR_ECN, &ecn_block);
        check_equal(bytes, XR_HEADER_BYTES + 24);
        check_equal((int)packet[0], 0x80);

        check_equal(rtp_onreceived_rtcp(receiver, packet, bytes), 0);
        check_equal(received.count, 1);
        check_equal(received.types[0], RTCP_XR | (RTCP_XR_ECN << 8));
        check_equal(received.ecn.ext_highest_seq, 0xAABBCCDDu);
        check_equal(received.ecn.ect[0], 100u);
        check_equal(received.ecn.ect[1], 200u);
        check_equal((int)received.ecn.ect_ce_counter, 3);
        check_equal((int)received.ecn.not_ect_counter, 4);
        check_equal((int)received.ecn.lost_packets_counter, 5);
        check_equal((int)received.ecn.duplication_counter, 6);
    };

    it("filters self-SSRC XR reports and rejects malformed or truncated RTCP") {
        uint8_t self_xr[64];
        rtcp_xr_t rrt = {.u.rrt = UINT64_C(0x1122334455667788)};
        const int n = rtp_rtcp_xr(receiver, self_xr, sizeof(self_xr), RTCP_XR_RRT, &rrt);
        check_equal(n, XR_HEADER_BYTES + 12);
        check_equal(rtp_onreceived_rtcp(receiver, self_xr, n), 0);
        check_equal(received.count, 0);

        /* Truncated XR block header length > packet size */
        const uint8_t bad_xr[12] = {
            0x80, RTCP_XR, 0x00, 0x02,
            0x00, 0x00, 0x00, 0x01,
            RTCP_XR_RRT, 0x00, 0x00, 0x20
        };
        check_equal(rtp_onreceived_rtcp(receiver, bad_xr, sizeof(bad_xr)), 0);
        check_equal(received.count, 0);

        /* Invalid RTCP padding count == 0 when P=1 */
        const uint8_t bad_pad[8] = {0xA0, RTCP_BYE, 0x00, 0x01, 0, 0, 0, 0};
        check_equal(rtp_onreceived_rtcp(receiver, bad_pad, sizeof(bad_pad)), -1);

        /* Too-short packet */
        const uint8_t tiny[3] = {0x80, RTCP_BYE, 0x00};
        check_equal(rtp_onreceived_rtcp(receiver, tiny, sizeof(tiny)), -1);

        /* Valid 4-byte empty BYE (rc=0, length=0) */
        const uint8_t empty_bye[4] = {0x80, RTCP_BYE, 0x00, 0x00};
        check_equal(rtp_onreceived_rtcp(receiver, empty_bye, sizeof(empty_bye)), 0);
    };

    it("handles BYE without reason and VBCM padding underflow safely") {
        uint8_t bye[8];
        const int bye_len = rtp_rtcp_bye(sender, bye, sizeof(bye));
        check_equal(bye_len, 8);
        check_equal(rtp_onreceived_rtcp(receiver, bye, bye_len), 0);
        check_equal(received.count, 1);
        check_equal(received.types[0], RTCP_BYE);
        check_equal(received.bye_bytes, 0);
        check(received.bye_reason == NULL);

        /* VBCM with len=1 (padded=12) inside 10-byte FCI after 2-byte RTCP padding */
        memset(&received, 0, sizeof(received));
        const uint8_t vbcm_underflow[24] = {
            0xA7, RTCP_PSFB, 0x00, 0x05,  /* V=2, P=1, FMT=7 (VBCM), PT=206, len=5 */
            0x00, 0x00, 0x00, 0x01,       /* sender SSRC = 1 */
            0x00, 0x00, 0x00, 0x02,       /* media SSRC = 2 */
            0x00, 0x00, 0x00, 0x03,       /* target SSRC = 3 */
            0x01, 0x60, 0x00, 0x01,       /* sn=1, pt=96, len=1 -> padded=12 > 10 */
            0xAA, 0x00, 0x00, 0x02        /* payload + RTCP padding count=2 */
        };
        check_equal(rtp_onreceived_rtcp(receiver, vbcm_underflow, sizeof(vbcm_underflow)), 0);
        check_equal(received.count, 0);
    };

    it("packs SDES safely with short buffers and round-trips RTCP_SDES") {
        check_equal(rtp_set_info(sender, "ab", "nm"), 0);

        /* SR is 28B; pass 30B buffer (only 2B left for SDES) with canary tail */
        uint8_t small_buf[64];
        memset(small_buf, 0x5A, sizeof(small_buf));
        const int needed = rtp_rtcp_report(sender, small_buf, 30);
        check_equal(needed, 28 + 16);
        for (size_t i = 30; i < sizeof(small_buf); ++i)
            check_equal((int)small_buf[i], 0x5A);

        uint8_t full_buf[128];
        const int written = rtp_rtcp_report(sender, full_buf, sizeof(full_buf));
        check_equal(written, 28 + 16);
        /* Verify RTCP_SDES_END terminator and zero padding in last 4 bytes */
        check_equal((int)full_buf[40], 0x00);
        check_equal((int)full_buf[41], 0x00);
        check_equal((int)full_buf[42], 0x00);
        check_equal((int)full_buf[43], 0x00);

        check_equal(rtp_onreceived_rtcp(receiver, full_buf, written), 0);
        check_equal(received.sdes_seen, 1);
        check_equal(received.sdes_type, RTCP_SDES);
        check_equal(received.sdes_len, 2);
        check_equal(memcmp(received.sdes_data, "ab", 2), 0);
        const char *cname = rtp_get_cname(receiver, 1);
        check(cname != NULL);
        check_equal(memcmp(cname, "ab", 2), 0);
    };

    it("handles unknown RTP ext URIs, one-byte ext bounds/write, CSRC audio levels, and NULL payload encoding") {
        check(rtp_ext_find_uri("urn:unknown:rtp-hdrext") == NULL);
        check(rtp_ext_find_uri(NULL) == NULL);
        check(rtp_ext_find_uri("urn:ietf:params:rtp-hdrext:sdes:mid") != NULL);

        /* Truncated one-byte extension: id=1, len=3, only 2 bytes follow */
        const uint8_t trunc_ext[3] = {0x12, 0xAA, 0xBB};
        struct rtp_ext_data_t exts[256];
        memset(exts, 0, sizeof(exts));
        check_equal(rtp_ext_read(RTP_HDREXT_PROFILE_ONE_BYTE, trunc_ext, sizeof(trunc_ext), exts), -1);

        /* Multi-extension one-byte write + read round-trip */
        const uint8_t ext_payload[5] = {0x11, 0x22, 0x33, 0x44, 0x55};
        struct rtp_ext_data_t write_exts[2] = {
            {.id = 1, .len = 2, .off = 0},
            {.id = 2, .len = 3, .off = 2}
        };
        uint8_t wire[16];
        const int wire_len = rtp_ext_write(RTP_HDREXT_PROFILE_ONE_BYTE, ext_payload, write_exts, 2, wire, sizeof(wire));
        check_equal(wire_len, 8);
        memset(exts, 0, sizeof(exts));
        check_equal(rtp_ext_read(RTP_HDREXT_PROFILE_ONE_BYTE, wire, wire_len, exts), 0);
        check_equal((int)exts[1].len, 2);
        check_equal((int)exts[2].len, 3);
        check_equal(memcmp(wire + exts[1].off, ext_payload, 2), 0);
        check_equal(memcmp(wire + exts[2].off, ext_payload + 2, 3), 0);

        /* CSRC audio levels read data[i], not data[0] */
        const uint8_t level_wire[3] = {0x11, 0x22, 0x33};
        uint8_t levels[3] = {0, 0, 0};
        check_equal(rtp_ext_csrc_audio_level_parse(level_wire, 3, levels, 3), 3);
        check_equal((int)levels[0], 0x11);
        check_equal((int)levels[1], 0x22);
        check_equal((int)levels[2], 0x33);

        /* Dynamic payload with NULL encoding fails cleanly instead of dereferencing NULL */
        struct rtp_payload_t handler;
        memset(&handler, 0, sizeof(handler));
        check(rtp_payload_decode_create(96, NULL, &handler, NULL) == NULL);
    };
}
