#include "rtsp_test_fixture.h"

#ifdef TURBO_MEDIA_HAS_RTSP

suite("TurboMedia RTSP over Salts") {
    it("runs the complete play control flow over CNet TCP") {
        rtsp_test_play_flow();
    }

    it("bounds each TCP peer and cancels a full FIFO without affecting its replacement") {
        rtsp_test_peer_send_quotas(TURBO_RTSP_CONTROL_TRANSPORT_TCP,
                                  RTSP_TEST_PEER_QUEUE_PORT, NULL);
    }

    it("runs RECORD and interleaved media over CNet TCP") {
        rtsp_test_record_flow(
            TURBO_RTSP_CONTROL_TRANSPORT_TCP, RTSP_TEST_TCP_PORT, NULL);
    }

    it("runs a direct CHTTP WebSocket smoke contract") {
        rtsp_test_chttp_websocket_smoke();
    }

    it("runs RECORD and interleaved media over CHTTP WebSocket") {
        rtsp_test_record_flow(
            TURBO_RTSP_CONTROL_TRANSPORT_WS, RTSP_TEST_WS_PORT, NULL);
    }

    it("retires an aborted WebSocket peer through CHttp without affecting its replacement") {
        rtsp_test_peer_send_quotas(TURBO_RTSP_CONTROL_TRANSPORT_WS, RTSP_TEST_WS_PORT, NULL);
    }

    it("retires an authenticated WSS peer after media delivery and reuses its generation safely") {
        rtsp_test_peer_send_quotas(TURBO_RTSP_CONTROL_TRANSPORT_WSS, RTSP_TEST_WSS_PORT, NULL);
    }

    it("cancels a saturated authenticated KCP peer FIFO and isolates the reused generation") {
        turbo_rtsp_kcp_config_t kcp = rtsp_test_kcp_config();
        rtsp_test_peer_send_quotas(TURBO_RTSP_CONTROL_TRANSPORT_KCP, RTSP_TEST_KCP_PORT, &kcp);
        turbo_rtsp_kcp_config_wipe(&kcp);
    }

    it("runs RECORD and interleaved media over authenticated CNet KCP") {
        turbo_rtsp_kcp_config_t kcp = rtsp_test_kcp_config();
        rtsp_test_record_flow(
            TURBO_RTSP_CONTROL_TRANSPORT_KCP, RTSP_TEST_KCP_PORT, &kcp);
        turbo_rtsp_kcp_config_wipe(&kcp);
    }

    it("rejects absent or zero-key KCP security") {
        turbo_rtsp_server_config_t server_config;
        turbo_rtsp_client_config_t client_config;
        turbo_rtsp_kcp_config_t kcp;
        memset(&server_config, 0, sizeof(server_config));
        memset(&client_config, 0, sizeof(client_config));
        server_config.control_transport = TURBO_RTSP_CONTROL_TRANSPORT_KCP;
        client_config.control_transport = TURBO_RTSP_CONTROL_TRANSPORT_KCP;
        check_null(turbo_rtsp_server_create(&server_config, NULL, NULL));
        check_null(turbo_rtsp_client_create(&client_config));
        turbo_rtsp_kcp_config_init(&kcp);
        server_config.kcp_config = &kcp;
        client_config.kcp_config = &kcp;
        check_null(turbo_rtsp_server_create(&server_config, NULL, NULL));
        check_null(turbo_rtsp_client_create(&client_config));
        turbo_rtsp_kcp_config_wipe(&kcp);
    }

    it("retries Basic authentication after a 401 challenge") {
        rtsp_test_auth(0);
    }

    it("retries Digest authentication after a 401 challenge") {
        rtsp_test_auth(1);
    }

    it("negotiates an RTP/AVP UDP track") {
        rtsp_test_udp_setup();
    }

    it("moves RTP and RTCP datagrams through bounded CNet owners") {
        rtsp_test_udp_pair();
    }

    it("stops active sessions and restarts cleanly") {
        rtsp_test_restart_and_drain();
    }
    it("abandons pending interleaved RTP on CNet close and fences reconnection") {
        rtsp_test_cancel_with_pending_interleaved_and_reopen();
    }
    it("cancels real outstanding TCP writes and pending FIFO while a sibling progresses") {
        rtsp_test_cancel_stalled_tcp_write();
    }
    it("cancels CNet receive before delayed real RTSP server response and fences reused generation") {
        rtsp_test_same_cnet_owner_pending_receive_cancel();
    }
    it("closes from real CNet receive callback before generation reuse") {
        rtsp_test_cnet_receive_callback_requests_close();
    }

    it("parses RTSP URLs") {
        turbo_rtsp_url_t parsed;
        memset(&parsed, 0, sizeof(parsed));
        check_equal(turbo_rtsp_url_parse(
                        "rtsp://example.com:8554/live/camera", &parsed), 0);
        check_equal(strcmp(parsed.host, "example.com"), 0);
        check_equal(parsed.port, 8554);
        check_equal(strcmp(parsed.path, "/live/camera"), 0);
    }
}

#else

suite("TurboMedia RTSP over Salts") {
    it("is disabled when RTSP support is not built") {
        check_true(1);
    }
}

#endif
