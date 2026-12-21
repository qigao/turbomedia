#include "browser.h"
#include "gateway.h"

#include <core/clock.h>
#include <core/tlog.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads/threads.h>

enum { SHUTDOWN_MS = 35000 };

static volatile sig_atomic_t stopping;

static void stop_requested(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static int parse_port(const char *text, uint16_t *port)
{
    if (!*text || strlen(text) > 5u || text[strspn(text, "0123456789")] != '\0')
        return 0;
    unsigned long value = strtoul(text, NULL, 10);
    if (value > UINT16_MAX)
        return 0;
    *port = (uint16_t)value;
    return 1;
}

static int parse_tls_profile(const char *value, cnet_tls_security_profile *profile)
{
    if (!value) {
#ifdef CNET_TLS_HAS_AUTO_SERVER_PROFILE
        *profile = CNET_TLS_SECURITY_PROFILE_AUTO;
#else
        *profile = CNET_TLS_SECURITY_PROFILE_STANDARD;
#endif
    } else if (strcmp(value, "standard") == 0) {
        *profile = CNET_TLS_SECURITY_PROFILE_STANDARD;
    } else if (strcmp(value, "shangmi13") == 0) {
        *profile = CNET_TLS_SECURITY_PROFILE_SHANGMI_TLS13;
    } else if (strcmp(value, "tlcp11") == 0) {
        *profile = CNET_TLS_SECURITY_PROFILE_TLCP11;
#ifdef CNET_TLS_HAS_AUTO_SERVER_PROFILE
    } else if (strcmp(value, "auto") == 0) {
        *profile = CNET_TLS_SECURITY_PROFILE_AUTO;
#endif
    } else {
        return 0;
    }
    return 1;
}

static void usage(void)
{
    TLOG_INFO("sip_gateway SIP_IPV4 SIP_PORT TRUNK_IPV4 TRUNK_PORT RTP_PORT DID "
              "DIAL_NUMBER WEB_HOST WEB_PORT ORIGIN [CERT KEY]");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_TOKEN to a random secret of at least 32 characters.");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_CALLS to enable up to four concurrent calls.");
    TLOG_INFO("For managed ingress set TURBOMEDIA_SIP_GATEWAY_DESK_CONTROL, _DESK_SFU, _DESK_ROOM and _DESK_ID_N / _DESK_TOKEN_N for every slot (1-based).");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_TRUNK_CODEC to pcmu or pcma (default pcmu).");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_VIDEO=1 to enable H.264 video calls.");
    TLOG_INFO("Set the TRUNK_TLS certificate, trust and peer identity options together for SIP/TLS.");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_TRUNK_SRTP=sdes to require SRTP over an authenticated TLS trunk.");
    TLOG_INFO("Set TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE to standard, shangmi13 or tlcp11 for WSS.");
#ifdef CNET_TLS_HAS_AUTO_SERVER_PROFILE
    TLOG_INFO("WSS defaults to auto and selects TLS from CERT and KEY.");
#endif
}

static int run(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage();
        return EXIT_SUCCESS;
    }
    if (argc != 11 && argc != 13) {
        usage();
        return EXIT_FAILURE;
    }
    gateway_config gateway_options = {
        .sip_host = argv[1], .trunk_host = argv[3], .did = argv[6], .dial_number = argv[7],
        .trunk_tls = {
            .cert = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_CERT"),
            .key = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_KEY"),
            .ca = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_CA"),
            .peer_name = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_PEER_NAME"),
            .peer_sha256 = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_PEER_SHA256"),
            .version = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_TLS_VERSION")
        },
        .stun_server = getenv("TURBOMEDIA_SIP_GATEWAY_STUN"),
        .turn_server = getenv("TURBOMEDIA_SIP_GATEWAY_TURN"),
        .event = gateway_browser_event
    };
    gateway_browser_config browser_options = {
        .host = argv[8], .origin = argv[10], .token = getenv("TURBOMEDIA_SIP_GATEWAY_TOKEN"),
        .cert = argc == 13 ? argv[11] : NULL, .key = argc == 13 ? argv[12] : NULL
    };
    const char *tls_profile = getenv("TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE");
    if (tls_profile && !browser_options.cert) {
        TLOG_ERROR("TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE requires CERT and KEY.");
        return EXIT_FAILURE;
    }
    if (!parse_tls_profile(tls_profile, &browser_options.tls_profile)) {
        TLOG_ERROR("TURBOMEDIA_SIP_GATEWAY_TLS_PROFILE is invalid or unsupported by this SDK.");
        return EXIT_FAILURE;
    }
    const char *call_capacity = getenv("TURBOMEDIA_SIP_GATEWAY_CALLS");
    uint16_t configured_calls = 1;
    if (call_capacity && (!parse_port(call_capacity, &configured_calls) ||
        !configured_calls || configured_calls > GATEWAY_MAX_CALLS)) {
        TLOG_ERROR("Invalid concurrent call capacity");
        return EXIT_FAILURE;
    }
    gateway_options.call_capacity = configured_calls;
    gateway_options.desk.control_url = getenv("TURBOMEDIA_SIP_GATEWAY_DESK_CONTROL");
    gateway_options.desk.sfu_url = getenv("TURBOMEDIA_SIP_GATEWAY_DESK_SFU");
    gateway_options.desk.room = getenv("TURBOMEDIA_SIP_GATEWAY_DESK_ROOM");
    const char *lookup = getenv("TURBOMEDIA_SIP_GATEWAY_DESK_CALLER_LOOKUP");
    if (lookup && strcmp(lookup, "0") && strcmp(lookup, "1")) {
        TLOG_ERROR("Invalid TURBOMEDIA_SIP_GATEWAY_DESK_CALLER_LOOKUP. Expected 0 or 1.");
        return EXIT_FAILURE;
    }
    gateway_options.desk.caller_lookup = lookup && !strcmp(lookup, "1");
    for (unsigned i = 0; i < GATEWAY_MAX_CALLS; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "TURBOMEDIA_SIP_GATEWAY_DESK_ID_%u", i + 1u);
        gateway_options.desk.participant[i] = getenv(name);
        snprintf(name, sizeof(name), "TURBOMEDIA_SIP_GATEWAY_DESK_TOKEN_%u", i + 1u);
        gateway_options.desk.token[i] = getenv(name);
    }
    const char *video = getenv("TURBOMEDIA_SIP_GATEWAY_VIDEO");
    if (video && strcmp(video, "0") != 0 && strcmp(video, "1") != 0) {
        TLOG_ERROR("Invalid TURBOMEDIA_SIP_GATEWAY_VIDEO. Expected 0 or 1.");
        return EXIT_FAILURE;
    }
    gateway_options.enable_video = video && video[0] == '1';
    const char *trunk_srtp = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_SRTP");
    if (trunk_srtp && strcmp(trunk_srtp, "sdes") != 0) {
        TLOG_ERROR("Invalid TURBOMEDIA_SIP_GATEWAY_TRUNK_SRTP. Expected sdes.");
        return EXIT_FAILURE;
    }
    gateway_options.require_sdes = trunk_srtp != NULL;
    const char *trunk_codec = getenv("TURBOMEDIA_SIP_GATEWAY_TRUNK_CODEC");
    if (trunk_codec && strcmp(trunk_codec, "pcmu") != 0) {
        if (strcmp(trunk_codec, "pcma") != 0) {
            TLOG_ERROR("Invalid TURBOMEDIA_SIP_GATEWAY_TRUNK_CODEC. Expected pcmu or pcma.");
            return EXIT_FAILURE;
        }
        gateway_options.trunk_codec = GATEWAY_TRUNK_PCMA;
    }
    if (!parse_port(argv[2], &gateway_options.sip_port) || !parse_port(argv[4], &gateway_options.trunk_port) ||
        !parse_port(argv[5], &gateway_options.rtp_port) || !parse_port(argv[9], &browser_options.port)) {
        TLOG_ERROR("Invalid SIP, RTP or WebSocket port");
        return EXIT_FAILURE;
    }
    signal(SIGINT, stop_requested);
    signal(SIGTERM, stop_requested);
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#elif defined(SIGBREAK)
    signal(SIGBREAK, stop_requested);
#endif

    gateway_browser *browser = gateway_browser_start(&browser_options);
    if (!browser) {
        TLOG_ERROR("Cannot open gateway WebSocket endpoint");
        return EXIT_FAILURE;
    }
    gateway_options.user = browser;
    sip_gateway *gateway = gateway_create(&gateway_options);
    if (!gateway) {
        TLOG_ERROR("Cannot open SIP trunk and media sockets");
        (void)gateway_browser_close(browser);
        return EXIT_FAILURE;
    }
    TLOG_INFOF("SIP gateway listening on {} {}:{} and WebSocket {}:{} /call ({} calls)",
               gateway_options.trunk_tls.cert ? "TLS" : "UDP", argv[1], (unsigned)gateway_sip_port(gateway),
               browser_options.host, (unsigned)gateway_browser_port(browser), (unsigned)configured_calls);

    int status = 0;
    while (!stopping) {
        if (gateway_browser_poll(browser, gateway) || gateway_poll(gateway)) {
            status = -1;
            break;
        }
        sleep_ms(2);
    }
    gateway_shutdown(gateway);
    uint64_t deadline = monotonic_ms() + SHUTDOWN_MS;
    while (!gateway_idle(gateway) && monotonic_ms() < deadline) {
        if (gateway_poll(gateway) != 0)
            break;
        sleep_ms(2);
    }
    if (!gateway_idle(gateway)) {
        TLOG_ERROR("SIP gateway shutdown deadline expired before calls ended");
        status = -1;
    }
    int gateway_status = gateway_destroy(gateway);
    int browser_status = gateway_browser_close(browser);
    if (gateway_status != 0 || browser_status != 0) {
        TLOG_ERROR("Gateway shutdown did not settle all transports");
        status = -1;
    }
    return status ? EXIT_FAILURE : EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    tlog_t *logger = tlog_get_default();
    if (tlog_set_level_ex(logger, SALTS_LOG_LEVEL_INFO) != 0)
        return EXIT_FAILURE;
    int status = run(argc, argv);
    tlog_flush(logger);
    return status;
}
