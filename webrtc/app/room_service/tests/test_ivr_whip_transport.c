/* test_ivr_whip_transport.c - Real WHIP/WHEP transports against a live SFU.
 *
 * Spawns the real sfu_node, attaches a room, then ivr_whip_transport opens a
 * WebRTC HTTP Ingestion publish connection: offer -> answer -> ICE trickle ->
 * DTLS/SRTP connected. Once connected, PCM frames are pushed through
 * turbo_media_track_send_frame. The WHEP half uses the publisher's
 * real SSRC and an authoritative desired subscription, then verifies that
 * routed PCM is decoded and delivered through the receive callback. */
#include "ivr_thread.h"
#include "ivr_dtmf_rtp.h"
#include "ivr_whep_transport.h"
#include "ivr_whip_transport.h"
#include "ivr_room_revocation.h"
#include "ivr_prompt_player.h"
#ifdef IVR_WITH_LINNET
#include "ivr_linnet.h"
#include "ivr_prompt_text.h"
#endif
#include "tinytest.h"
#include "turbo_media_auth.h"
#include "turbo_rtp.h"
#include <core/clock.h>
#include <core/fmt.h>
#include <file/fs.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef TEST_AUTOMATIC_IVR_PROMPT
#include <json_parser.h>
#endif

#ifndef TEST_BIN_DIR
#define TEST_BIN_DIR "."
#endif
#ifndef SFU_NODE_BIN
#define SFU_NODE_BIN "sfu_node"
#endif

#define TEST_SFU_PORT 17932
#define TEST_CTRL_TOKEN "sfu-control-token"
#define TEST_MEDIA_TOKEN "sfu-media-token"
#define TEST_PROMPT_AUTH_KEY "test-prompt-key"
#define TEST_PROMPT_AUTH_SECRET "test-only-sfu-prompt-secret-over-32-bytes"
#define TEST_MEDIA_DISCONNECT_TIMEOUT_MS 40000u
#define TEST_MEDIA_STATE_POLL_MS 25u

#ifdef _WIN32
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
typedef HANDLE proc_handle_t;
static void proc_sleep(unsigned int ms) { Sleep(ms); }
#else
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/wait.h>
typedef pid_t proc_handle_t;
static void proc_sleep(unsigned int ms) { usleep(ms * 1000); }
#endif

#ifdef TEST_AUTOMATIC_IVR_PROMPT
#include "ivr_sip_caller.h"
#include "rtc_leg.h"
#include "turbo_media_call_grant.h"
#endif

typedef struct {
    proc_handle_t handle;
    char *stdout_path;
} child_t;

static int spawn_with_stdout(const char *exe, const char *const *args,
                             const char *stdout_path, child_t *out) {
#ifdef _WIN32
    char cmdline[4096];
    size_t off = 0;
    off += (size_t)snprintf(cmdline + off, sizeof(cmdline) - off, "\"%s\"",
                            exe);
    for (int i = 0; args[i] && off < sizeof(cmdline); i++) {
        off += (size_t)snprintf(cmdline + off, sizeof(cmdline) - off, " \"%s\"",
                                args[i]);
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out_file = CreateFileA(stdout_path, GENERIC_WRITE, FILE_SHARE_READ,
                                  &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                  NULL);
    if (out_file == INVALID_HANDLE_VALUE) {
        return -1;
    }
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_file;
    si.hStdError = out_file;
    BOOL ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL,
                             &si, &pi);
    CloseHandle(out_file);
    if (!ok) {
        return -1;
    }
    CloseHandle(pi.hThread);
    out->handle = pi.hProcess;
    out->stdout_path = _strdup(stdout_path);
    return 0;
#else
    pid_t pid;
    if (!exe || !args || !stdout_path || !out) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        int fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        const char *argv[16];
        size_t argc = 0u;
        if (fd < 0) {
            _exit(127);
        }
        if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
            close(fd);
            _exit(127);
        }
        close(fd);
        argv[argc++] = exe;
        while (args[argc - 1u] && argc + 1u < sizeof(argv) / sizeof(argv[0])) {
            argv[argc] = args[argc - 1u];
            ++argc;
        }
        argv[argc] = NULL;
        execv(exe, (char *const *)argv);
        _exit(127);
    }
    out->handle = pid;
    out->stdout_path = strdup(stdout_path);
    if (!out->stdout_path) {
        kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
        out->handle = 0;
        return -1;
    }
    return 0;
#endif
}

static void kill_child(child_t *child) {
    if (!child || !child->handle) {
        return;
    }
#ifdef _WIN32
    TerminateProcess(child->handle, 0);
    WaitForSingleObject(child->handle, 5000);
    CloseHandle(child->handle);
#else
    kill(child->handle, SIGKILL);
    (void)waitpid(child->handle, NULL, 0);
#endif
#ifdef _WIN32
    child->handle = NULL;
#else
    child->handle = 0;
#endif
    free(child->stdout_path);
    child->stdout_path = NULL;
}

static void print_child_output(const char *path) {
    FILE *stream;
    char line[512];
    if (!path) {
        return;
    }
    stream = fopen(path, "rb");
    if (!stream) {
        return;
    }
    while (fgets(line, sizeof(line), stream)) {
        fputs(line, stderr);
    }
    fclose(stream);
}

static int http_post_port(int port, const char *path, const char *token, const char *body,
                          char *resp, size_t resp_cap) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        WSACleanup();
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        closesocket(sock);
        WSACleanup();
        return -1;
    }
#else
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return -1;
    }
#endif
    char req[2048];
    int n = snprintf(req, sizeof(req),
                     "POST %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     path, port, token, strlen(body), body);
#ifdef _WIN32
    send(sock, req, (int)n, 0);
    size_t total = 0;
    while (total + 1 < resp_cap) {
        int r = recv(sock, resp + total, (int)(resp_cap - 1 - total), 0);
        if (r <= 0) {
            break;
        }
        total += (size_t)r;
    }
    resp[total] = '\0';
    closesocket(sock);
    WSACleanup();
#else
    write(sock, req, (size_t)n);
    size_t total = 0;
    while (total + 1 < resp_cap) {
        ssize_t r = read(sock, resp + total, resp_cap - 1 - total);
        if (r <= 0) {
            break;
        }
        total += (size_t)r;
    }
    resp[total] = '\0';
    close(sock);
#endif
    return 0;
}

static int http_post(const char *path, const char *token, const char *body,
                     char *resp, size_t resp_cap) {
    return http_post_port(TEST_SFU_PORT, path, token, body, resp, resp_cap);
}

static int disconnect_media_participant(const char *participant_id) {
    char command[512];
    char response[4096];
    int command_length;

    if (!participant_id) {
        return -1;
    }
    command_length = snprintf(
        command, sizeof(command),
        "{\"type\":\"disconnect_media_participant\","
        "\"room_id\":\"room-42\",\"participant_id\":\"%s\"}",
        participant_id);
    if (command_length <= 0 || (size_t)command_length >= sizeof(command)) {
        return -1;
    }
    memset(response, 0, sizeof(response));
    if (http_post("/api/v1/commands", TEST_CTRL_TOKEN, command, response,
                  sizeof(response)) != 0) {
        return -1;
    }
    return strstr(response, " 200 ") ? 0 : -1;
}

static child_t g_sfu;
static char g_cfg_path[1024];
static char g_out_path[1024];
static int g_seq = 0;
static ivr_whip_transport_t *g_transport = NULL;
static ivr_prompt_player_t *g_prompt_player;
enum { MENU_EXPECTED_FRAMES = 2640 / IVR_WHIP_AUDIO_FRAME_MS };
#ifdef IVR_WITH_LINNET
static ivr_linnet_t *g_linnet;
typedef struct {
    char weights[1024], tokenizer[1024], voice[1024];
} test_linnet_paths_t;

static void linnet_paths(test_linnet_paths_t *paths) {
    const char *directory = getenv("IVR_TEST_LINNET_DIR");
    check(directory && *directory, "IVR_TEST_LINNET_DIR must contain Linnet weights-v2 and the F1 voice");
    int n = fmt(paths->weights, sizeof(paths->weights), "{}/linnet-en-35m.fp16.safetensors", directory);
    check_true(n > 0 && (size_t)n < sizeof(paths->weights));
    n = fmt(paths->tokenizer, sizeof(paths->tokenizer), "{}/tokenizer.model", directory);
    check_true(n > 0 && (size_t)n < sizeof(paths->tokenizer));
    n = fmt(paths->voice, sizeof(paths->voice), "{}/voices/linnet-en-f1.npy", directory);
    check_true(n > 0 && (size_t)n < sizeof(paths->voice));
}
#endif
static char *g_prompt_file;
#ifdef TEST_AUTOMATIC_IVR_PROMPT
static child_t g_room_service;
static child_t g_ivr_worker;
static char *g_ivr_paths[8];
static char *g_ivr_call_token;
static char g_interaction[TURBO_MEDIA_CALL_GRANT_ID_SIZE];
static char *g_agent_token;
static char g_shift[33];
#endif
static char g_prompt_directory[1024];
static struct {
    atomic_int done;
    uint64_t operation_generation;
    ivr_prompt_outcome_t outcome;
    size_t frames_sent;
} g_prompt_result;
static ivr_whep_transport_t *g_whep_transport = NULL;
static ivr_whip_transport_t *g_dialog_whip = NULL;
static ivr_whep_transport_t *g_dialog_whep = NULL;
typedef struct {
    const ivr_call_ref_t *call;
    atomic_uint_fast64_t frames;
    atomic_uint audible;
    atomic_uint_least32_t first_timestamp;
    atomic_uint_least32_t last_timestamp;
} audio_probe_t;
static audio_probe_t g_caller_audio;
static audio_probe_t g_consult_audio;
static ivr_whip_transport_t *g_consult_tx;
static ivr_whep_transport_t *g_consult_rx;
static audio_probe_t g_dialog_audio;
static ivr_dtmf_ingress_t *g_dtmf_ingress = NULL;
static ivr_mutex_t g_dtmf_lock;
static ivr_mutex_t g_media_state_lock;
static ivr_dtmf_input_t g_dtmf_input;
static unsigned g_dtmf_finals = 0;

typedef struct {
    unsigned connecting;
    unsigned connected;
    unsigned disconnected;
    unsigned failed;
    unsigned closed;
    unsigned input_stalled;
    unsigned invalid_identity;
    uint64_t last_generation;
} media_state_counts_t;
static media_state_counts_t g_whip_states;
static media_state_counts_t g_whep_states;

static const ivr_call_ref_t g_call = {
    .tenant_id = {"tenant-42", 9},
    .provider_session_id = {"session-42", 10},
    .dialog_id = {"dialog-42", 9},
    .room_id = {"room-42", 7},
    .call_id = {"call-42", 7},
    .call_generation = 1,
    .expected_room_version = 1};

static int view_equal(const ivr_bytes_view_t *left,
                      const ivr_bytes_view_t *right) {
    return left && right && left->size == right->size &&
           (left->size == 0u ||
            (left->data && right->data &&
             memcmp(left->data, right->data, left->size) == 0));
}

/* Distinct transport identities in the same SFU room. The dialog leg
   deliberately has its own participant key, not the caller's key. */
static const ivr_call_ref_t g_dialog_call = {
    .tenant_id = {"tenant-42", 9},
    .provider_session_id = {"dialog-session", 14},
    .dialog_id = {"dialog-leg", 10},
    .room_id = {"room-42", 7},
    .call_id = {"dialog-tx", 9},
    .call_generation = 2,
    .expected_room_version = 1};

static int call_identity_matches(const ivr_call_ref_t *call,
                                 const ivr_call_ref_t *expected) {
    return call && call->call_generation == expected->call_generation &&
           call->expected_room_version == expected->expected_room_version &&
           view_equal(&call->tenant_id, &expected->tenant_id) &&
           view_equal(&call->provider_session_id, &expected->provider_session_id) &&
           view_equal(&call->dialog_id, &expected->dialog_id) &&
           view_equal(&call->room_id, &expected->room_id) &&
           view_equal(&call->call_id, &expected->call_id);
}

static int spawn_sfu(void) {
    char bin[1024];
    const char *args[] = {"--config", g_cfg_path, NULL};

    if (g_sfu.handle) {
        return 0;
    }
    snprintf(bin, sizeof(bin), "%s/%s", TEST_BIN_DIR, SFU_NODE_BIN);
    return spawn_with_stdout(bin, args, g_out_path, &g_sfu) == 0;
}

static int provision_room(void) {
    char response[4096];

    for (int attempt = 0; attempt < 10; ++attempt) {
        memset(response, 0, sizeof(response));
        if (http_post("/api/v1/commands", TEST_CTRL_TOKEN,
                      "{\"type\":\"attach_room\",\"room_id\":\"room-42\","
                      "\"max_participants\":8}",
                      response, sizeof(response)) == 0 &&
            strstr(response, " 200 ")) {
            return 1;
        }
        proc_sleep(500);
    }
    fprintf(stderr, "last attach_room response:\n%s\n", response);
    return 0;
}

static int wait_whip_connected(ivr_whip_transport_t *transport) {
    for (int attempt = 0; attempt < 800; ++attempt) {
        if (ivr_whip_transport_connected(transport)) {
            return 1;
        }
        proc_sleep(TEST_MEDIA_STATE_POLL_MS);
    }
    return 0;
}

static int wait_whep_connected(ivr_whep_transport_t *transport) {
    for (int attempt = 0; attempt < 800; ++attempt) {
        if (ivr_whep_transport_connected(transport)) {
            return 1;
        }
        proc_sleep(TEST_MEDIA_STATE_POLL_MS);
    }
    return 0;
}

static int configure_audio_route(uint32_t publisher_ssrc) {
    char command[1024];
    char response[4096];
    int command_length = snprintf(
        command, sizeof(command),
        "{\"type\":\"register_published_track\","
        "\"room_id\":\"room-42\",\"participant_id\":\"call-42\","
        "\"track_id\":\"caller-audio-42\",\"main_ssrc\":%u,"
        "\"layer_ssrcs\":[%u],\"kind\":\"audio\","
        "\"codec_name\":\"opus\"}",
        publisher_ssrc, publisher_ssrc);

    if (command_length <= 0 ||
        (size_t)command_length >= sizeof(command)) {
        return 0;
    }
    memset(response, 0, sizeof(response));
    if (http_post("/api/v1/commands", TEST_CTRL_TOKEN, command, response,
                  sizeof(response)) != 0 ||
        !strstr(response, " 200 ")) {
        return 0;
    }
    memset(response, 0, sizeof(response));
    return http_post(
               "/api/v1/commands", TEST_CTRL_TOKEN,
               "{\"type\":\"set_track_subscription\","
               "\"room_id\":\"room-42\","
               "\"receiver_participant_id\":\"call-42-rx\","
               "\"track_id\":\"caller-audio-42\",\"enabled\":true,"
               "\"muted\":false,\"policy_source\":\"ivr\"}",
               response, sizeof(response)) == 0 &&
           strstr(response, " 200 ") != NULL;
}

static int send_audio_frames(ivr_whip_transport_t *transport,
                             const ivr_call_ref_t *call, unsigned frame_count) {
    ivr_media_transport_t publisher;
    static int16_t samples[320];

    ivr_whip_transport_get_transport(transport, &publisher);
    for (int index = 0; index < 320; ++index) {
        samples[index] = (int16_t)(800 + (index % 11) * 100);
    }
    for (unsigned frame = 0; frame < frame_count; ++frame) {
        if (publisher.play_audio(
                publisher.context, call, (const uint8_t *)samples,
                sizeof(samples), 16000) != 0) {
            return 0;
        }
        proc_sleep(20);
    }
    return 1;
}

static int wait_whep_frames_greater_than(const audio_probe_t *probe, uint64_t baseline) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (atomic_load(&probe->frames) > baseline) {
            return 1;
        }
        proc_sleep(TEST_MEDIA_STATE_POLL_MS);
    }
    return 0;
}

typedef struct {
    int sessions;
    int participants;
    int tracks;
} room_counts_t;

static int read_sfu_room_counts(room_counts_t *counts) {
    char response[4096];
    if (http_post("/api/v1/commands", TEST_CTRL_TOKEN,
                  "{\"type\":\"get_room_stats\",\"room_id\":\"room-42\"}",
                  response, sizeof(response)) != 0 || !strstr(response, " 200 "))
        return 0;
    const char *sessions = strstr(response, "\"session_count\":");
    const char *participants = strstr(response, "\"participant_count\":");
    const char *tracks = strstr(response, "\"published_track_count\":");
    return sessions && participants && tracks &&
           sscanf(sessions, "\"session_count\":%d", &counts->sessions) == 1 &&
           sscanf(participants, "\"participant_count\":%d", &counts->participants) == 1 &&
           sscanf(tracks, "\"published_track_count\":%d", &counts->tracks) == 1;
}

static int wait_sfu_room_counts(int sessions, int participants, int tracks) {
    room_counts_t actual;
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (read_sfu_room_counts(&actual) &&
            actual.sessions == sessions && actual.participants == participants &&
            actual.tracks == tracks) return 1;
        proc_sleep(100);
    }
    return 0;
}

static int participant_status(const char *participant, int status) {
    char command[512], response[4096], expected[16];
    snprintf(command, sizeof(command),
             "{\"type\":\"get_participant_stats\",\"room_id\":\"room-42\","
             "\"participant_id\":\"%s\"}", participant);
    snprintf(expected, sizeof(expected), " %d ", status);
    return http_post("/api/v1/commands", TEST_CTRL_TOKEN, command,
                     response, sizeof(response)) == 0 &&
           strstr(response, expected) != NULL;
}

static unsigned media_terminal_count(const media_state_counts_t *counts) {
    unsigned total = 0;

    ivr_mutex_lock(&g_media_state_lock);
    if (counts) {
        total = counts->disconnected + counts->failed + counts->closed;
    }
    ivr_mutex_unlock(&g_media_state_lock);
    return total;
}

static media_state_counts_t media_state_snapshot(
    const media_state_counts_t *counts) {
    media_state_counts_t snapshot;

    memset(&snapshot, 0, sizeof(snapshot));
    ivr_mutex_lock(&g_media_state_lock);
    if (counts) {
        snapshot = *counts;
    }
    ivr_mutex_unlock(&g_media_state_lock);
    return snapshot;
}

static int wait_for_media_terminal(const media_state_counts_t *counts,
                                   unsigned baseline) {
    unsigned waited = 0;

    while (waited < TEST_MEDIA_DISCONNECT_TIMEOUT_MS) {
        if (media_terminal_count(counts) > baseline) {
            return 1;
        }
        proc_sleep(TEST_MEDIA_STATE_POLL_MS);
        waited += TEST_MEDIA_STATE_POLL_MS;
    }
    return 0;
}

static int on_whep_audio(void *context, const ivr_call_ref_t *call,
                         const uint8_t *pcm, size_t length,
                         uint32_t sample_rate, uint64_t rtp_timestamp) {
    audio_probe_t *probe = (audio_probe_t *)context;
    if (!probe || !call_identity_matches(call, probe->call) || !pcm ||
        length == 0 || sample_rate == 0) return -1;
    if (atomic_load(&probe->frames) == 0)
        atomic_store(&probe->first_timestamp, (uint32_t)rtp_timestamp);
    atomic_store(&probe->last_timestamp, (uint32_t)rtp_timestamp);
    atomic_fetch_add(&probe->frames, 1u);
    return 0;
}

static int on_whep_rtp(void *context, const ivr_call_ref_t *call,
                       uint8_t payload_type, uint32_t rtp_timestamp,
                       const uint8_t *payload, size_t payload_length,
                       uint64_t source_generation) {
    ivr_dtmf_input_t input;
    ivr_dtmf_ingress_t *ingress = (ivr_dtmf_ingress_t *)context;
    if (!ingress || !call_identity_matches(call, &g_call) ||
        payload_type != 126u ||
        ivr_dtmf_ingress_submit_rtp(
            ingress, call, source_generation, rtp_timestamp, payload,
            payload_length, &input) != IVR_OK) {
        return -1;
    }
    ivr_mutex_lock(&g_dtmf_lock);
    g_dtmf_input = input;
    g_dtmf_finals++;
    ivr_mutex_unlock(&g_dtmf_lock);
    return 0;
}

static void on_media_state(void *context, const ivr_call_ref_t *call,
                           uint64_t attempt_generation,
                           ivr_media_link_state_t state, int error_code) {
    media_state_counts_t *counts = (media_state_counts_t *)context;
    (void)call;
    (void)error_code;
    if (!counts) {
        return;
    }
    ivr_mutex_lock(&g_media_state_lock);
    if (!call_identity_matches(call, &g_call)) {
        counts->invalid_identity++;
        ivr_mutex_unlock(&g_media_state_lock);
        return;
    }
    counts->last_generation = attempt_generation;
    if (error_code == IVR_MEDIA_ERROR_INPUT_STALLED) {
        counts->input_stalled++;
    } else {
        switch (state) {
            case IVR_MEDIA_LINK_CONNECTING: counts->connecting++; break;
            case IVR_MEDIA_LINK_CONNECTED: counts->connected++; break;
            case IVR_MEDIA_LINK_DISCONNECTED: counts->disconnected++; break;
            case IVR_MEDIA_LINK_FAILED: counts->failed++; break;
            case IVR_MEDIA_LINK_CLOSED: counts->closed++; break;
            default: break;
        }
    }
    ivr_mutex_unlock(&g_media_state_lock);
}

static void write_sfu_config(int call_bound) {
    FILE *cfg = fopen(g_cfg_path, "wb");
    check_not_null(cfg);
    fprintf(cfg,
            "[server]\nhost = \"127.0.0.1\"\nport = %d\nuse_tls = false\n"
            "node_id = \"sfu-whip-1\"\n"
            "[capacity]\nmax_rooms = 16\ndefault_room_capacity = 8\n"
            "[control]\ntoken = \"%s\"\n"
            "[media]\naccess_token = \"%s\"\n",
            TEST_SFU_PORT, TEST_CTRL_TOKEN, TEST_MEDIA_TOKEN);
    if (call_bound) {
        fputs("call_bound_room_id = \"room-42\"\n[auth]\n"
              "active_key_id = \"" TEST_PROMPT_AUTH_KEY "\"\n"
              "active_secret = \"" TEST_PROMPT_AUTH_SECRET "\"\n", cfg);
    }
    fputs("[ice]\nallow_loopback = true\n[logging]\nlevel = \"trace\"\n", cfg);
    check_equal(fclose(cfg), 0);
}

void setUp(void) {
    memset(&g_sfu, 0, sizeof(g_sfu));
    memset(&g_whip_states, 0, sizeof(g_whip_states));
    memset(&g_whep_states, 0, sizeof(g_whep_states));
    memset(&g_dtmf_input, 0, sizeof(g_dtmf_input));
    g_dtmf_finals = 0;
    check_equal((int)(ivr_mutex_init(&g_dtmf_lock)), (int)(0));
    check_equal((int)(ivr_mutex_init(&g_media_state_lock)), (int)(0));
    ivr_dtmf_ingress_config_t dtmf_config;
    memset(&dtmf_config, 0, sizeof(dtmf_config));
    dtmf_config.window_capacity = 1;
    check_equal(ivr_dtmf_ingress_create(&dtmf_config,
                                              &g_dtmf_ingress), IVR_OK);
    check_equal(ivr_dtmf_ingress_begin_input(g_dtmf_ingress, &g_call,
                                                   "w1", 1), IVR_OK);
    snprintf(g_cfg_path, sizeof(g_cfg_path), "%s/whip_%d.toml", TEST_BIN_DIR,
             ++g_seq);
    snprintf(g_out_path, sizeof(g_out_path), "%s/whip_%d.out", TEST_BIN_DIR,
             g_seq);
    write_sfu_config(0);

    check_true(spawn_sfu());
    proc_sleep(2000);

    int room_ready = provision_room();
    if (!room_ready) {
        kill_child(&g_sfu);
        print_child_output(g_out_path);
    }
    check_true(room_ready);

    char sfu_base_url[64];
    snprintf(sfu_base_url, sizeof(sfu_base_url), "http://127.0.0.1:%d",
             TEST_SFU_PORT);
    ivr_whip_transport_config_t tcfg;
    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.sfu_base_url = sfu_base_url;
    tcfg.media_token = TEST_MEDIA_TOKEN;
    tcfg.allow_plaintext_loopback = 1;
    tcfg.allow_loopback = 1;
    tcfg.sample_rate = 16000;
    tcfg.connect_timeout_ms = 15000;
    tcfg.on_state = on_media_state;
    tcfg.state_context = &g_whip_states;
    check_equal(ivr_whip_transport_create(&tcfg, &g_transport), IVR_OK);
    check_not_null(g_transport);

    ivr_whep_transport_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.sfu_base_url = sfu_base_url;
    wcfg.media_token = TEST_MEDIA_TOKEN;
    wcfg.allow_plaintext_loopback = 1;
    wcfg.allow_loopback = 1;
    wcfg.sample_rate = 16000;
    wcfg.connect_timeout_ms = 15000;
    wcfg.input_inactivity_timeout_ms = 250;
    wcfg.on_state = on_media_state;
    wcfg.state_context = &g_whep_states;
    wcfg.on_audio = on_whep_audio;
    wcfg.audio_context = &g_caller_audio;
    wcfg.telephone_event_payload_type = 126u;
    wcfg.on_rtp = on_whep_rtp;
    wcfg.rtp_context = g_dtmf_ingress;
    g_caller_audio.call = &g_call;
    atomic_store(&g_caller_audio.frames, 0u);
    g_dialog_audio.call = &g_dialog_call;
    atomic_store(&g_dialog_audio.frames, 0u);
    check_equal(ivr_whep_transport_create(&wcfg, &g_whep_transport), IVR_OK);
    check_not_null(g_whep_transport);
}

void tearDown(void) {
#ifdef TEST_AUTOMATIC_IVR_PROMPT
    trunk_close();
#endif
    if (g_dialog_whep) {
        ivr_whep_transport_destroy(g_dialog_whep);
        g_dialog_whep = NULL;
    }
    if (g_dialog_whip) {
        ivr_whip_transport_destroy(g_dialog_whip);
        g_dialog_whip = NULL;
    }
    if (g_whep_transport) {
        ivr_whep_transport_destroy(g_whep_transport);
        g_whep_transport = NULL;
    }
    ivr_prompt_player_destroy(g_prompt_player);
    g_prompt_player = NULL;
#ifdef IVR_WITH_LINNET
    ivr_linnet_destroy(g_linnet);
    g_linnet = NULL;
#endif
    if (g_prompt_file) {
        (void)tt_remove_file(g_prompt_file);
        free(g_prompt_file);
        g_prompt_file = NULL;
    }
    if (g_transport) {
        ivr_whip_transport_destroy(g_transport);
        g_transport = NULL;
    }
    ivr_dtmf_ingress_destroy(g_dtmf_ingress);
    g_dtmf_ingress = NULL;
    ivr_mutex_destroy(&g_dtmf_lock);
    ivr_mutex_destroy(&g_media_state_lock);
#ifdef TEST_AUTOMATIC_IVR_PROMPT
    kill_child(&g_ivr_worker);
    kill_child(&g_room_service);
    free(g_ivr_call_token);
    g_ivr_call_token = NULL;
    g_interaction[0] = '\0';
    if (g_consult_rx) ivr_whep_transport_destroy(g_consult_rx);
    if (g_consult_tx) ivr_whip_transport_destroy(g_consult_tx);
    g_consult_rx = NULL;
    g_consult_tx = NULL;
    free(g_agent_token);
    g_agent_token = NULL;
    g_shift[0] = 0;
    for (size_t i = 0; i < sizeof(g_ivr_paths) / sizeof(g_ivr_paths[0]); ++i) {
        if (!g_ivr_paths[i]) continue;
        (void)tt_remove_file(g_ivr_paths[i]);
        free(g_ivr_paths[i]);
        g_ivr_paths[i] = NULL;
    }
#endif
    kill_child(&g_sfu);
    remove(g_cfg_path);
    remove(g_out_path);
}

static void record_prompt_result(void *context, const ivr_call_ref_t *call,
                                 uint64_t operation_generation, ivr_prompt_outcome_t outcome,
                                 size_t frames_sent) {
    (void)context;
    (void)call;
    g_prompt_result.operation_generation = operation_generation;
    g_prompt_result.outcome = outcome;
    g_prompt_result.frames_sent = frames_sent;
    atomic_store(&g_prompt_result.done, 1);
}

static void write_prompt_wave(const char *file, size_t samples) {
    unsigned char wave[44u + 16000u * 2u] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0,1,0, 0x80,0x3e,0,0,
        0x00,0x7d,0,0, 2,0,16,0, 'd','a','t','a', 0,0,0,0
    };
    const size_t data_bytes = samples * 2u;
    check_true(sizeof(wave) >= 44u + data_bytes);
    for (size_t i = 0; i < 4u; ++i) {
        wave[4u + i] = (unsigned char)((36u + data_bytes) >> (8u * i));
        wave[40u + i] = (unsigned char)(data_bytes >> (8u * i));
    }
    for (size_t i = 0; i < samples; ++i) {
        wave[44u + 2u * i] = (unsigned char)i;
        wave[45u + 2u * i] = 4u;
    }
    check_equal(tt_write_file(file, wave, 44u + data_bytes), 0);
}

static ivr_bytes_view_t open_prompt_player(const ivr_media_transport_t *transport,
                                           char *resource, size_t capacity) {
    check_equal(fs_path_dirname(g_prompt_file, g_prompt_directory, sizeof(g_prompt_directory)), 0);
    char filename[96];
    check_equal(fs_path_basename(g_prompt_file, filename, sizeof(filename)), 0);
    check_greater(strlen(filename), sizeof(".wav") - 1u);
    const size_t id_length = strlen(filename) - (sizeof(".wav") - 1u);
    const int size = fmt(resource, capacity, "prompt:{}", vstr_from_buf(filename, id_length));
    check_true(size > 0 && (size_t)size < capacity);
    const ivr_prompt_player_config_t config = {
        .asset_directory = g_prompt_directory, .sample_rate = 16000u, .call = g_call,
        .transport = *transport, .on_complete = record_prompt_result
    };
    check_equal(ivr_prompt_player_create(&config, &g_prompt_player), IVR_OK);
    ivr_prompt_player_resume(g_prompt_player);
    atomic_store(&g_prompt_result.done, 0);
    return (ivr_bytes_view_t){resource, (size_t)size};
}

static ivr_bytes_view_t prepare_prompt(const ivr_media_transport_t *transport, char *resource,
                                       size_t capacity, size_t samples) {
    g_prompt_file = tt_make_temp_file("ivr-prompt", ".wav");
    check_not_null(g_prompt_file);
    write_prompt_wave(g_prompt_file, samples);
    return open_prompt_player(transport, resource, capacity);
}

static void await_prompt_result(uint64_t operation_generation, uint64_t began) {
    while (!atomic_load(&g_prompt_result.done) && monotonic_ms() - began < 5000u) proc_sleep(10u);
    check_true(atomic_load(&g_prompt_result.done));
    check_equal(g_prompt_result.operation_generation, operation_generation);
    check_equal(g_prompt_result.outcome, IVR_PROMPT_FINISHED);
}

#ifdef IVR_WITH_LINNET
static void check_linnet_reuse(const ivr_media_transport_t *transport) {
    char message[] = "text:Welcome. Press one to continue.";
    const ivr_bytes_view_t resource = {message, sizeof(message) - 1u};
    ivr_prompt_player_resume(g_prompt_player);
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &resource), IVR_ESTATE);
    ivr_prompt_player_destroy(g_prompt_player);
    g_prompt_player = NULL;
    test_linnet_paths_t paths;
    linnet_paths(&paths);
    g_linnet = ivr_linnet_create(paths.weights, paths.tokenizer, paths.voice);
    check_not_null(g_linnet);
    const ivr_prompt_player_config_t config = {
        .asset_directory = g_prompt_directory, .sample_rate = 16000u, .call = g_call,
        .transport = *transport, .on_complete = record_prompt_result, .tts = g_linnet
    };
    check_equal(ivr_prompt_player_create(&config, &g_prompt_player), IVR_OK);
    ivr_prompt_player_resume(g_prompt_player);
    const ivr_bytes_view_t raw = {"text:Press 1", sizeof("text:Press 1") - 1u};
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &raw), IVR_EINVAL);
    const ivr_bytes_view_t markup = {"text:<speak/>", sizeof("text:<speak/>") - 1u};
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &markup), IVR_EINVAL);
    char oversized[sizeof(IVR_TEXT_PREFIX) + IVR_TEXT_MAX_BYTES];
    memcpy(oversized, IVR_TEXT_PREFIX, sizeof(IVR_TEXT_PREFIX) - 1u);
    memset(oversized + sizeof(IVR_TEXT_PREFIX) - 1u, 'a', IVR_TEXT_MAX_BYTES + 1u);
    const ivr_bytes_view_t long_text = {oversized, sizeof(oversized)};
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &long_text), IVR_EINVAL);
    const uint64_t before = ivr_whip_transport_frames_sent(g_transport);
    atomic_store(&g_prompt_result.done, 0);
    const uint64_t started = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &resource), IVR_OK);
    while (ivr_whip_transport_frames_sent(g_transport) == before &&
           !atomic_load(&g_prompt_result.done) && monotonic_ms() - started < 5000u) proc_sleep(1u);
    check_greater(ivr_whip_transport_frames_sent(g_transport), before);
    fprintf(stderr, "Linnet first WHIP send after %llu ms\n", (unsigned long long)(monotonic_ms() - started));
    ivr_prompt_player_suspend(g_prompt_player);
    check_true(atomic_load(&g_prompt_result.done));
    check_equal(g_prompt_result.outcome, IVR_PROMPT_CANCELLED);
    check_equal(g_prompt_result.operation_generation, 4u);
    const uint64_t resumed = ivr_whip_transport_frames_sent(g_transport);
    check_equal(resumed, before + g_prompt_result.frames_sent);
    atomic_store(&g_prompt_result.done, 0);
    ivr_prompt_player_resume(g_prompt_player);
    const uint64_t began = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 5u, 0, &resource), IVR_OK);
    memset(message, 0, sizeof(message));
    await_prompt_result(5u, began);
    check_equal(g_prompt_result.frames_sent, MENU_EXPECTED_FRAMES);
    check_equal(ivr_whip_transport_frames_sent(g_transport), resumed + g_prompt_result.frames_sent);
    ivr_prompt_player_suspend(g_prompt_player);
    ivr_prompt_player_resume(g_prompt_player);
    atomic_store(&g_prompt_result.done, 0);
    const ivr_bytes_view_t timed = {"text:Welcome.", sizeof("text:Welcome.") - 1u};
    const uint64_t now = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 6u, now + 150u, &timed), IVR_OK);
    while (!atomic_load(&g_prompt_result.done) && monotonic_ms() - now < 5000u) proc_sleep(10u);
    check_true(atomic_load(&g_prompt_result.done));
    check_equal(g_prompt_result.operation_generation, 6u);
    check_equal(g_prompt_result.outcome, IVR_PROMPT_SYNTHESIS_FAILED);
    check_less_equal(g_prompt_result.frames_sent, 8u);
}
#endif

void test_whip_publish_connect_and_send_audio(void) {
    check_equal(ivr_whip_transport_start(g_transport, &g_call), IVR_OK);
    /* ICE/DTLS state and its callback are separate observations: the
       transport publishes connected before calling the external observer.
       Await both within the original bound, not a snapshot race. */
    int connected = 0;
    media_state_counts_t whip_states = {0};
    for (int i = 0; i < 800; i++) {
        connected = ivr_whip_transport_connected(g_transport);
        whip_states = media_state_snapshot(&g_whip_states);
        if (connected && whip_states.connected >= 1) break;
        proc_sleep(25);
    }
    if (!connected || whip_states.connected == 0) {
        print_child_output(g_out_path);
        check(0, "%s", ("WHIP ICE/DTLS state or connected event missing"));
    }
    check_true(whip_states.connecting >= 1);
    check_true(whip_states.connected >= 1);
    check_equal((uint64_t)(whip_states.invalid_identity), (uint64_t)(0u));

    /* push PCM frames through the audio send track (via the WHIP
       transport interface) */
    ivr_media_transport_t transport;
    ivr_whip_transport_get_transport(g_transport, &transport);
    static uint16_t samples[320];
    ivr_call_ref_t wrong_dialog = g_call;
    wrong_dialog.dialog_id.data = "dialog-other";
    wrong_dialog.dialog_id.size = strlen("dialog-other");
    for (int i = 0; i < 320; i++) {
        samples[i] = (uint16_t)(1000 + (i % 7) * 100);
    }
    check_equal((int)(transport.play_audio(transport.context, &wrong_dialog,
                                 (const uint8_t *)samples,
                                 sizeof(samples), 16000)), (int)(-1));
    check_equal((int)(transport.stop(transport.context, &wrong_dialog)), (int)(-1));
    check_true(ivr_whip_transport_connected(g_transport));
    char resource[112];
    const ivr_bytes_view_t asset = prepare_prompt(&transport, resource, sizeof(resource), 8u * 320u - 10u);
    const ivr_bytes_view_t traversal = {"prompt:../prompt", sizeof("prompt:../prompt") - 1u};
    check_equal(ivr_prompt_player_start(g_prompt_player, 1u, 0, &traversal), IVR_EINVAL);
    check_equal(ivr_prompt_player_start(g_prompt_player, 1u, 1u, &asset), IVR_ESTALE);
    const uint64_t began = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 2u, 0, &asset), IVR_OK);
    await_prompt_result(2u, began);
    check_equal(g_prompt_result.frames_sent, 8u);
    check_equal(ivr_whip_transport_frames_sent(g_transport), 8u);
    check_greater_equal(monotonic_ms() - began, 8u * IVR_WHIP_AUDIO_FRAME_MS);

    write_prompt_wave(g_prompt_file, 16000u);
    atomic_store(&g_prompt_result.done, 0);
    check_equal(ivr_prompt_player_start(g_prompt_player, 3u, 0, &asset), IVR_OK);
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &asset), IVR_EBUSY);
    ivr_prompt_player_suspend(g_prompt_player);
    check_true(atomic_load(&g_prompt_result.done));
    check_equal(g_prompt_result.operation_generation, 3u);
    check_equal(g_prompt_result.outcome, IVR_PROMPT_CANCELLED);
    check_true(g_prompt_result.frames_sent < 16000u / 320u);
    check_equal(ivr_prompt_player_start(g_prompt_player, 4u, 0, &asset), IVR_ESTATE);
#ifdef IVR_WITH_LINNET
    check_linnet_reuse(&transport);
#endif

    /* the transport owns the WHIP session; tearDown stops + DELETEs it */
}

void test_create_copies_config_and_null_token(void) {
    /* config strings are deep-copied and a NULL media_token is allowed:
       short-lived caller buffers and the NULL bearer must not crash
       create/start/destroy (the HTTP builder treats a NULL token as an empty
       bearer value instead of hitting %s(NULL) undefined behavior). */
    ivr_whip_transport_t *t = NULL;
    char base_url[] = "http://127.0.0.1:17932";
    char token[] = "ignored";
    ivr_whip_transport_config_t tcfg;
    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.sfu_base_url = base_url;
    tcfg.media_token = NULL; /* allowed: no media token configured */
    tcfg.allow_plaintext_loopback = 1;
    tcfg.allow_loopback = 1;
    tcfg.sample_rate = 16000;
    tcfg.connect_timeout_ms = 5000;
    check_equal(ivr_whip_transport_create(&tcfg, &t), IVR_OK);
    check_not_null(t);
    /* release the caller buffers to prove the transport owns its copies */
    base_url[0] = '\0';
    token[0] = '\0';
    /* start reaches the HTTP layer with a NULL media_token: it must not crash
       (the SFU rejects the empty bearer, so start fails without connecting) */
    (void)ivr_whip_transport_start(t, &g_call);
    ivr_whip_transport_destroy(t);
}

void test_whep_subscribe_connect_and_stop(void) {
    char response[4096];
    char command[1024];
    uint32_t publisher_ssrc;

    check_equal(ivr_whip_transport_start(g_transport, &g_call), IVR_OK);
    int publisher_connected = 0;
    for (int i = 0; i < 800 && !publisher_connected; i++) {
        publisher_connected = ivr_whip_transport_connected(g_transport);
        if (!publisher_connected) {
            proc_sleep(25);
        }
    }
    check_true(publisher_connected);
    publisher_ssrc = ivr_whip_transport_ssrc(g_transport);
    check_true(publisher_ssrc != 0);

    memset(response, 0, sizeof(response));
    int command_length = snprintf(
        command, sizeof(command),
        "{\"type\":\"register_published_track\","
        "\"room_id\":\"room-42\",\"participant_id\":\"call-42\","
        "\"track_id\":\"caller-audio-42\",\"main_ssrc\":%u,"
        "\"layer_ssrcs\":[%u],\"kind\":\"audio\","
        "\"codec_name\":\"opus\"}",
        publisher_ssrc, publisher_ssrc);
    check_true(command_length > 0 &&
                     (size_t)command_length < sizeof(command));
    check_equal((int)(http_post("/api/v1/commands", TEST_CTRL_TOKEN, command, response,
                     sizeof(response))), (int)(0));
    check_not_null(strstr(response, " 200 "));

    /* Desired subscription is accepted before the WHEP participant exists;
       sfu_node applies it atomically when the receiver session is created. */
    memset(response, 0, sizeof(response));
    check_equal((int)(http_post(
               "/api/v1/commands", TEST_CTRL_TOKEN,
               "{\"type\":\"set_track_subscription\","
               "\"room_id\":\"room-42\","
               "\"receiver_participant_id\":\"call-42-rx\","
               "\"track_id\":\"caller-audio-42\",\"enabled\":true,"
               "\"muted\":false,\"policy_source\":\"ivr\"}",
               response, sizeof(response))), (int)(0));
    check_not_null(strstr(response, " 200 "));

    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call,
                                               "call-42-rx"), IVR_OK);
    int connected = 0;
    media_state_counts_t whep_states = {0};
    for (int i = 0; i < 800; i++) {
        connected = ivr_whep_transport_connected(g_whep_transport);
        whep_states = media_state_snapshot(&g_whep_states);
        if (connected && whep_states.connected >= 1) break;
        proc_sleep(25);
    }
    check_true(connected);
    check_true(whep_states.connecting >= 1);
    check_true(whep_states.connected >= 1);
    check_equal((uint64_t)(whep_states.invalid_identity), (uint64_t)(0u));

    /* The peer stays connected while caller media is silent. The WHEP poll
       loop must report that distinct failure without waiting for shutdown. */
    for (int i = 0; i < 80; ++i) {
        whep_states = media_state_snapshot(&g_whep_states);
        if (whep_states.input_stalled != 0) {
            break;
        }
        proc_sleep(25);
    }
    whep_states = media_state_snapshot(&g_whep_states);
    check_true(whep_states.input_stalled >= 1);
    check_true(ivr_whep_transport_connected(g_whep_transport));

    ivr_media_transport_t publisher;
    ivr_whip_transport_get_transport(g_transport, &publisher);
    char resource[112];
    const ivr_bytes_view_t asset = prepare_prompt(&publisher, resource, sizeof(resource), 30u * 320u);
    const uint64_t began = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 1u, 0, &asset), IVR_OK);
    await_prompt_result(1u, began);
    check_equal(g_prompt_result.frames_sent, 30u);
    for (int i = 0; i < 200 && atomic_load(&g_caller_audio.frames) == 0; ++i) {
        proc_sleep(25);
    }
    check_true(atomic_load(&g_caller_audio.frames) > 0);
    check_true(ivr_whep_transport_frames_received(g_whep_transport) > 0);
    whep_states = media_state_snapshot(&g_whep_states);
    check_equal((uint64_t)(whep_states.input_stalled), (uint64_t)(1u));
    check_equal((uint64_t)(ivr_whep_transport_frames_rejected(g_whep_transport)), (uint64_t)(0u));

    /* RFC 4733 final packets traverse the real WHIP -> SFU -> WHEP RTP
       path. Repeated end packets are normal on the wire but produce one
       canonical input for the active window. */
    static const uint8_t telephone_event[] = {
        0x80, 0x7e, 0x00, 0x01, 0x00, 0x01, 0x86, 0xa0,
        0x12, 0x34, 0x56, 0x78, 0x01, 0x80, 0x00, 0xa0};
    for (int i = 0; i < 3; ++i) {
        check_equal((int)(ivr_whip_transport_send_rtp_packet(
                   g_transport, telephone_event, sizeof(telephone_event))), (int)(0));
        proc_sleep(20);
    }
    for (int i = 0; i < 200; ++i) {
        ivr_mutex_lock(&g_dtmf_lock);
        unsigned finals = g_dtmf_finals;
        ivr_mutex_unlock(&g_dtmf_lock);
        if (finals > 0) {
            break;
        }
        proc_sleep(25);
    }
    ivr_mutex_lock(&g_dtmf_lock);
    check_equal((uint64_t)(g_dtmf_finals), (uint64_t)(1u));
    check_equal((int)(g_dtmf_input.digit), (int)('1'));
    check_equal(g_dtmf_input.input_id, "w1");
    check_equal((uint64_t)(g_dtmf_input.input_generation), (uint64_t)(1u));
    ivr_mutex_unlock(&g_dtmf_lock);

    /* Delete only the WHEP participant's owned session. Consent freshness
       must turn the remote loss into a terminal state without dropping WHIP. */
    unsigned whep_terminal_before = media_terminal_count(&g_whep_states);
    check_equal((int)(disconnect_media_participant("call-42-rx")), (int)(0));
    check_true(wait_for_media_terminal(&g_whep_states, whep_terminal_before));
    check_false(ivr_whep_transport_connected(g_whep_transport));
    check_true(ivr_whip_transport_connected(g_transport));

    check_equal((int)(ivr_whep_transport_stop(g_whep_transport, &g_call)), (int)(0));
    whep_states = media_state_snapshot(&g_whep_states);
    uint64_t whep_generation_before = whep_states.last_generation;
    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call,
                                         "call-42-rx"), IVR_OK);
    connected = 0;
    for (int i = 0; i < 800 && !connected; ++i) {
        connected = ivr_whep_transport_connected(g_whep_transport);
        if (!connected) {
            proc_sleep(TEST_MEDIA_STATE_POLL_MS);
        }
    }
    check_true(connected);
    whep_states = media_state_snapshot(&g_whep_states);
    check_true(whep_states.last_generation > whep_generation_before);

    /* Repeat in the opposite direction. The WHEP peer is independently
       owned and must remain connected when the WHIP participant is removed. */
    unsigned whip_terminal_before = media_terminal_count(&g_whip_states);
    check_equal((int)(disconnect_media_participant("call-42")), (int)(0));
    check_true(wait_for_media_terminal(&g_whip_states, whip_terminal_before));
    check_false(ivr_whip_transport_connected(g_transport));
    check_true(ivr_whep_transport_connected(g_whep_transport));

    ivr_call_ref_t wrong_call = g_call;
    wrong_call.call_generation++;
    check_equal((int)(ivr_whep_transport_stop(g_whep_transport, &wrong_call)), (int)(-1));
    check_true(ivr_whep_transport_connected(g_whep_transport));
    check_equal((int)(ivr_whep_transport_stop(g_whep_transport, &g_call)), (int)(0));
    check_false(ivr_whep_transport_connected(g_whep_transport));
}

void test_sfu_restart_reconnects_same_call_and_resumes_rtp(void) {
    ivr_media_transport_t publisher;
    media_state_counts_t whip_before;
    media_state_counts_t whep_before;
    media_state_counts_t whip_after;
    media_state_counts_t whep_after;
    unsigned whip_terminal_before;
    unsigned whep_terminal_before;
    uint64_t frames_before_restart;
    uint64_t frames_after_reconnect;
    uint32_t publisher_ssrc;

    check_equal(ivr_whip_transport_start(g_transport, &g_call), IVR_OK);
    check_true(wait_whip_connected(g_transport));
    publisher_ssrc = ivr_whip_transport_ssrc(g_transport);
    check_true(publisher_ssrc != 0u);
    check_true(configure_audio_route(publisher_ssrc));
    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call,
                                         "call-42-rx"), IVR_OK);
    check_true(wait_whep_connected(g_whep_transport));
    check_true(send_audio_frames(g_transport, &g_call, 30u));
    check_true(wait_whep_frames_greater_than(&g_caller_audio, 0u));

    whip_before = media_state_snapshot(&g_whip_states);
    whep_before = media_state_snapshot(&g_whep_states);
    whip_terminal_before = media_terminal_count(&g_whip_states);
    whep_terminal_before = media_terminal_count(&g_whep_states);
    frames_before_restart = atomic_load(&g_caller_audio.frames);

    kill_child(&g_sfu);
    check_true(wait_for_media_terminal(&g_whip_states, whip_terminal_before));
    check_true(wait_for_media_terminal(&g_whep_states, whep_terminal_before));
    check_false(ivr_whip_transport_connected(g_transport));
    check_false(ivr_whep_transport_connected(g_whep_transport));

    /* Local teardown completes, but the dead SFU cannot acknowledge DELETE.
       Preserve that remote-side uncertainty as an explicit failure; the same
       transport must still be restartable below. */
    check_equal((int)(ivr_whep_transport_stop(g_whep_transport, &g_call)),
                (int)(-1));
    ivr_whip_transport_get_transport(g_transport, &publisher);
    check_not_null(publisher.stop);
    check_equal((int)(publisher.stop(publisher.context, &g_call)), (int)(-1));

    check_true(spawn_sfu());
    check_true(provision_room());
    check_equal(ivr_whip_transport_start(g_transport, &g_call), IVR_OK);
    check_true(wait_whip_connected(g_transport));
    publisher_ssrc = ivr_whip_transport_ssrc(g_transport);
    check_true(publisher_ssrc != 0u);
    check_true(configure_audio_route(publisher_ssrc));
    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call,
                                         "call-42-rx"), IVR_OK);
    check_true(wait_whep_connected(g_whep_transport));

    whip_after = media_state_snapshot(&g_whip_states);
    whep_after = media_state_snapshot(&g_whep_states);
    check_true(whip_after.last_generation >
                     whip_before.last_generation);
    check_true(whep_after.last_generation >
                     whep_before.last_generation);
    check_equal((uint64_t)(whip_after.invalid_identity), (uint64_t)(0u));
    check_equal((uint64_t)(whep_after.invalid_identity), (uint64_t)(0u));

    frames_after_reconnect = atomic_load(&g_caller_audio.frames);
    check_true(frames_after_reconnect >= frames_before_restart);
    check_true(send_audio_frames(g_transport, &g_call, 30u));
    check_true(wait_whep_frames_greater_than(&g_caller_audio, frames_after_reconnect));
    check_true(ivr_whip_transport_connected(g_transport));
    check_true(ivr_whep_transport_connected(g_whep_transport));

    check_equal((int)(ivr_whep_transport_stop(g_whep_transport, &g_call)), (int)(0));
    ivr_whip_transport_get_transport(g_transport, &publisher);
    check_equal((int)(publisher.stop(publisher.context, &g_call)), (int)(0));
    check_true(wait_sfu_room_counts(0, 0, 0));
}

/* Real local DELETE of both dialog-owned legs while a distinct caller
   publisher/receiver remains active. The retained pair must deliver fresh
   audio, not merely retain a connected flag or stale room row. */
void test_owned_dialog_detach_preserves_other_media(void) {
    check_equal(ivr_whip_transport_start(g_transport, &g_call), IVR_OK);
    check_true(wait_whip_connected(g_transport));
    const uint32_t caller_ssrc = ivr_whip_transport_ssrc(g_transport);
    check_true(caller_ssrc != 0u);
    check_true(configure_audio_route(caller_ssrc));
    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call,
                                         "call-42-rx"), IVR_OK);
    check_true(wait_whep_connected(g_whep_transport));
    check_true(send_audio_frames(g_transport, &g_call, 30u));
    check_true(wait_whep_frames_greater_than(&g_caller_audio, 0u));

    room_counts_t baseline = {0};
    check_true(read_sfu_room_counts(&baseline));
    check_equal(baseline.sessions, 2);
    check_equal(baseline.participants, 2);
    check_true(baseline.tracks >= 1);

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", TEST_SFU_PORT);
    ivr_whip_transport_config_t wc = {
        .sfu_base_url = url, .media_token = TEST_MEDIA_TOKEN,
        .allow_plaintext_loopback = 1, .allow_loopback = 1,
        .sample_rate = 16000, .connect_timeout_ms = 15000};
    ivr_whep_transport_config_t rc = {
        .sfu_base_url = url, .media_token = TEST_MEDIA_TOKEN,
        .allow_plaintext_loopback = 1, .allow_loopback = 1,
        .sample_rate = 16000, .connect_timeout_ms = 15000,
        .on_audio = on_whep_audio, .audio_context = &g_dialog_audio};
    check_equal(ivr_whip_transport_create(&wc, &g_dialog_whip), IVR_OK);
    check_equal(ivr_whep_transport_create(&rc, &g_dialog_whep), IVR_OK);
    check_equal(ivr_whip_transport_start(g_dialog_whip, &g_dialog_call), IVR_OK);
    check_true(wait_whip_connected(g_dialog_whip));
    const uint32_t dialog_ssrc = ivr_whip_transport_ssrc(g_dialog_whip);
    check_true(dialog_ssrc != 0u);
    char response[4096], command[1024];
    snprintf(command, sizeof(command),
             "{\"type\":\"register_published_track\",\"room_id\":\"room-42\","
             "\"participant_id\":\"dialog-tx\",\"track_id\":\"dialog-published\","
             "\"main_ssrc\":%u,\"layer_ssrcs\":[%u],"
             "\"kind\":\"audio\",\"codec_name\":\"opus\"}",
             dialog_ssrc, dialog_ssrc);
    check_equal(http_post("/api/v1/commands", TEST_CTRL_TOKEN, command,
                          response, sizeof(response)), 0);
    check_not_null(strstr(response, " 200 "));
    check_equal(http_post("/api/v1/commands", TEST_CTRL_TOKEN,
                "{\"type\":\"set_track_subscription\",\"room_id\":\"room-42\","
                "\"receiver_participant_id\":\"dialog-rx\","
                "\"track_id\":\"caller-audio-42\",\"enabled\":true,"
                "\"muted\":false,\"policy_source\":\"ivr\"}",
                response, sizeof(response)), 0);
    check_not_null(strstr(response, " 200 "));
    check_equal(ivr_whep_transport_start(g_dialog_whep, &g_dialog_call,
                                         "dialog-rx"), IVR_OK);
    check_true(wait_whep_connected(g_dialog_whep));
    check_true(send_audio_frames(g_transport, &g_call, 30u));
    check_true(wait_whep_frames_greater_than(&g_dialog_audio, 0u));

    room_counts_t before = {0};
    check_true(read_sfu_room_counts(&before));
    check_equal(before.sessions, 4);
    check_equal(before.participants, 4);
    check_true(before.tracks > baseline.tracks);
    ivr_media_transport_t dialog_sender;
    ivr_whip_transport_get_transport(g_dialog_whip, &dialog_sender);
    ivr_call_ref_t wrong = g_dialog_call;
    wrong.call_generation++;
    check_equal(dialog_sender.stop(dialog_sender.context, &wrong), -1);
    check_equal(ivr_whep_transport_stop(g_dialog_whep, &wrong), -1);
    check_true(wait_sfu_room_counts(4, 4, before.tracks));

    check_equal(ivr_whep_transport_stop(g_dialog_whep, &g_dialog_call), 0);
    check_false(ivr_whep_transport_connected(g_dialog_whep));
    check_true(wait_sfu_room_counts(3, 3, before.tracks));
    check_true(participant_status("dialog-rx", 404));
    check_true(participant_status("dialog-tx", 200));

    check_equal(dialog_sender.stop(dialog_sender.context, &g_dialog_call), 0);
    check_false(ivr_whip_transport_connected(g_dialog_whip));
    check_true(wait_sfu_room_counts(2, 2, baseline.tracks));
    check_true(participant_status("dialog-tx", 404));
    check_true(participant_status("call-42", 200));
    check_true(participant_status("call-42-rx", 200));
    check_true(ivr_whip_transport_connected(g_transport));
    check_true(ivr_whep_transport_connected(g_whep_transport));
    const uint64_t survivor_frames = atomic_load(&g_caller_audio.frames);
    const uint64_t retired_frames = atomic_load(&g_dialog_audio.frames);
    check_true(send_audio_frames(g_transport, &g_call, 30u));
    check_true(wait_whep_frames_greater_than(&g_caller_audio, survivor_frames));
    check_equal(atomic_load(&g_dialog_audio.frames), retired_frames);

    /* Removing the remaining owned publisher must clear the manually
       registered caller track too, not just its auto-published track. */
    ivr_media_transport_t caller_sender;
    ivr_whip_transport_get_transport(g_transport, &caller_sender);
    check_equal(ivr_whep_transport_stop(g_whep_transport, &g_call), 0);
    check_equal(caller_sender.stop(caller_sender.context, &g_call), 0);
    check_true(wait_sfu_room_counts(0, 0, 0));
}

static char *issue_prompt_token(const char *audience, const char *participant, const char *subject,
                                const char *scope, unsigned int seconds) {
    const int64_t now = (int64_t)time(NULL);
    const turbo_media_auth_config_t auth = {
        .issuer = "turbomedia", .active_key_id = TEST_PROMPT_AUTH_KEY,
        .active_secret = TEST_PROMPT_AUTH_SECRET, .max_ttl_seconds = 60
    };
    const turbo_media_auth_claims_t claims = {
        .subject = subject, .audience = audience, .scope = scope, .room_id = "room-42",
        .participant_id = participant, .issued_at = now, .expires_at = now + seconds
    };
    return turbo_media_auth_issue(&auth, &claims);
}

static void command_prompt_grant(const char *command, const char *participant, const char *subject,
                                 const char *scope, const char *prompt_grant_id,
                                 const char *expected_status) {
    char request[320];
    const int size = prompt_grant_id ? fmt(request, sizeof(request),
        "{{\"type\":\"{}\",\"room_id\":\"room-42\",\"participant_id\":\"{}\",\"grant_id\":\"{}\",\"prompt_grant_id\":\"{}\"}}",
        command, participant, subject, prompt_grant_id) : fmt(request, sizeof(request),
        "{{\"type\":\"{}\",\"room_id\":\"room-42\",\"participant_id\":\"{}\",\"grant_id\":\"{}\"}}",
        command, participant, subject);
    check_true(size > 0 && (size_t)size < sizeof(request));
    char *token = issue_prompt_token("turbomedia-sfu-control", participant, subject, scope, 15u);
    check_not_null(token);
    char response[2048] = {0};
    const int rc = http_post("/api/v1/commands", token, request, response, sizeof(response));
    free(token);
    check_equal(rc, 0);
    check_contains(response, expected_status);
}

/* Only after the control plane confirms revocation. A second DELETE with
   the retired grant would fail. Local stop still drains the media threads. */
static void stop_revoked_listener(ivr_whep_transport_t *rx) {
    ivr_whep_room_revoked(rx, &g_call);
    check_equal(ivr_whep_transport_stop(rx, &g_call), 0);
}

static void stop_revoked_publisher(ivr_whip_transport_t *tx) {
    ivr_media_transport_t publisher;
    ivr_whip_transport_get_transport(tx, &publisher);
    ivr_whip_room_revoked(tx, &g_call);
    check_equal(publisher.stop(publisher.context, &g_call), 0);
}

static void test_prompt_publisher_in_managed_room(void) {
    const unsigned frames_per_prompt = 30u;
    const uint32_t frame_ticks = RTP_CLOCK_AUDIO * IVR_WHIP_AUDIO_FRAME_MS / 1000u;
    static const char publisher[] = "prompt-tx";
    static const char receiver[] = "prompt-listener";
    static const char publish_subject[] = "baaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    static const char receive_subject[] = "caaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    static const char unrelated_subject[] = "daaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    kill_child(&g_sfu);
    write_sfu_config(1);
    check_true(spawn_sfu());
    check_true(provision_room());
    command_prompt_grant("bind_call_media", receiver, receive_subject,
                         "sfu.control.call_media.bind", publish_subject, " 409 ");
    command_prompt_grant("bind_call_media", publisher, publish_subject,
                         "sfu.control.call_media.bind", NULL, " 200 ");
    command_prompt_grant("bind_call_media", receiver, receive_subject,
                         "sfu.control.call_media.bind", publish_subject, " 200 ");
    command_prompt_grant("bind_call_media", receiver, receive_subject,
                         "sfu.control.call_media.bind", publish_subject, " 200 ");
    command_prompt_grant("bind_call_media", "other-listener", unrelated_subject,
                         "sfu.control.call_media.bind", publish_subject, " 409 ");
    command_prompt_grant("bind_call_media", receiver, receive_subject,
                         "sfu.control.call_media.bind", NULL, " 409 ");

    char *publish_token = issue_prompt_token("turbomedia-sfu-media", publisher, publish_subject,
        "sfu.media.publish sfu.media.trickle sfu.media.delete", 60u);
    check_not_null(publish_token);
    char *receive_token = issue_prompt_token("turbomedia-sfu-media", receiver, receive_subject,
        "sfu.media.subscribe sfu.media.trickle sfu.media.delete", 60u);
    check_not_null(receive_token);
    char base_url[64];
    fmt(base_url, sizeof(base_url), "http://127.0.0.1:{}", TEST_SFU_PORT);
    const ivr_whip_transport_config_t whip = {
        .sfu_base_url = base_url, .media_token = publish_token, .publisher_id = publisher,
        .allow_plaintext_loopback = 1, .allow_loopback = 1, .sample_rate = 16000u,
        .connect_timeout_ms = 15000u
    };
    const ivr_whep_transport_config_t whep = {
        .sfu_base_url = base_url, .media_token = receive_token,
        .allow_plaintext_loopback = 1, .allow_loopback = 1, .sample_rate = 16000u,
        .connect_timeout_ms = 15000u, .on_audio = on_whep_audio, .audio_context = &g_caller_audio
    };
    check_equal(ivr_whip_transport_create(&whip, &g_dialog_whip), IVR_OK);
    check_equal(ivr_whep_transport_create(&whep, &g_dialog_whep), IVR_OK);
    char response[2048] = {0};
    check_equal(http_post("/whip/room-42/call-42", publish_token, "{}", response, sizeof(response)), 0);
    check_not_null(strstr(response, " 401 "));
    check_equal(http_post("/whep/room-42/prompt-tx", publish_token, "{}", response, sizeof(response)), 0);
    check_not_null(strstr(response, " 401 "));
    check_equal(http_post("/whep/room-42/prompt-listener", receive_token, "{}", response, sizeof(response)), 0);
    check_contains(response, " 409 ");
    free(publish_token);
    free(receive_token);

    check_equal(ivr_whip_transport_start(g_dialog_whip, &g_call), IVR_OK);
    check_true(participant_status(publisher, 200));
    check_true(participant_status("call-42", 404));
    check_equal(ivr_whep_transport_start(g_dialog_whep, &g_call, receiver), IVR_OK);
    const uint64_t connected_at = monotonic_ms();
    while ((!ivr_whip_transport_connected(g_dialog_whip) ||
            !ivr_whep_transport_connected(g_dialog_whep)) && monotonic_ms() - connected_at < 15000u) {
        proc_sleep(25u);
    }
    check_true(ivr_whip_transport_connected(g_dialog_whip));
    check_true(ivr_whep_transport_connected(g_dialog_whep));
    ivr_media_transport_t transport;
    ivr_whip_transport_get_transport(g_dialog_whip, &transport);
    char resource[112];
    const ivr_bytes_view_t asset = prepare_prompt(&transport, resource, sizeof(resource),
                                                  frames_per_prompt * 320u);
    const uint64_t began = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 7u, 0, &asset), IVR_OK);
    await_prompt_result(7u, began);
    check_true(wait_whep_frames_greater_than(&g_caller_audio, 0u));

    check_equal(transport.stop(transport.context, &g_call), IVR_OK);
    check_true(wait_sfu_room_counts(1, 1, 0));
    check_equal(ivr_whip_transport_start(g_dialog_whip, &g_call), IVR_OK);
    const uint64_t restarted_at = monotonic_ms();
    while (!ivr_whip_transport_connected(g_dialog_whip) && monotonic_ms() - restarted_at < 15000u)
        proc_sleep(25u);
    check_true(ivr_whip_transport_connected(g_dialog_whip));
    const uint64_t previous_frames = atomic_load(&g_caller_audio.frames);
    check_true(send_audio_frames(g_dialog_whip, &g_call, frames_per_prompt));
    check_true(wait_whep_frames_greater_than(&g_caller_audio, previous_frames + 9u));
    /* A backwards jump can also deliver frames, but with the wrong playout time.
       Allow loss and 32-bit wrap on the same negotiated Opus timeline. */
    const uint64_t received = atomic_load(&g_caller_audio.frames);
    const uint32_t elapsed = atomic_load(&g_caller_audio.last_timestamp) -
                             atomic_load(&g_caller_audio.first_timestamp);
    check_equal(elapsed % frame_ticks, 0u);
    check_greater_equal((uint64_t)elapsed, (received - 1u) * frame_ticks);
    check_less(elapsed, 2u * frames_per_prompt * frame_ticks);

    command_prompt_grant("revoke_call_media", publisher, publish_subject,
                         "sfu.control.call_media.revoke", NULL, " 200 ");
    check_true(participant_status(publisher, 404));
    check_true(wait_sfu_room_counts(1, 1, 0));
    check_true(participant_status(receiver, 200));
    check_true(ivr_whep_transport_connected(g_dialog_whep));
    command_prompt_grant("bind_call_media", publisher, unrelated_subject,
                         "sfu.control.call_media.bind", NULL, " 409 ");
    command_prompt_grant("revoke_call_media", receiver, receive_subject,
                         "sfu.control.call_media.revoke", NULL, " 200 ");
    check_true(wait_sfu_room_counts(0, 0, 0));
    stop_revoked_listener(g_dialog_whep);
    stop_revoked_publisher(g_dialog_whip);
    command_prompt_grant("bind_call_media", publisher, unrelated_subject,
                         "sfu.control.call_media.bind", NULL, " 200 ");
}

#ifdef TEST_AUTOMATIC_IVR_PROMPT
enum { IVR_ROOM_HTTP_PORT = 17933 };
#define IVR_ROOM_TEST_TOKEN "ivr-room-test-control"
#define IVR_CALL_TEST_KEY "test-ivr-browser"
#define IVR_CALL_TEST_SECRET "test-only-ivr-browser-control-secret-over-32-bytes"

static int post_ivr_room(const char *path, const char *token, const char *body,
                         char *response, size_t capacity) {
    if (http_post_port(IVR_ROOM_HTTP_PORT, path, token, body, response, capacity) != 0)
        return 0;
    int status = 0;
    (void)sscanf(response, "HTTP/1.1 %d", &status);
    return status;
}

static void remember_interaction(const json_value_t *obj) {
    const char *id = json_get_string(obj, "interaction_id");
    check_not_null(id);
    check_true(turbo_media_interaction_id_valid(id, strlen(id)));
    memcpy(g_interaction, id, sizeof(g_interaction));
}

static int post_ivr_room_command(const char *type, int generation, int input, char *response,
                                 size_t capacity) {
    char body[512];
    const int size = fmt(body, sizeof(body),
        "{{\"type\":\"{}\",\"room_id\":\"room-42\",\"participant_id\":\"call-42\","
        "\"call_generation\":{},\"interaction_id\":\"{}\",\"input_generation\":{},"
        "\"session_state\":\"connected\",\"digit\":\"1\",\"include_speech\":true}}",
        type, generation, g_interaction, input);
    check_true(size > 0 && (size_t)size < sizeof(body));
    return post_ivr_room("/api/v1/commands", g_ivr_call_token, body, response, capacity);
}

static json_value_t *ivr_room_response(const char *response) {
    const char *body = strstr(response, "\r\n\r\n");
    check_not_null(body);
    json_value_t *result = json_parse(body + 4, strlen(body + 4));
    check_not_null(result);
    return result;
}

static void start_test_prompt_worker(const char *directory, int speech) {
    static const char *const names[] = {
        "IVR_SFU_BASE_URL", "IVR_SFU_ALLOW_PLAINTEXT_LOOPBACK", "IVR_SFU_ALLOW_LOOPBACK", "IVR_PROMPT_DIR",
        "IVR_LINNET_WEIGHTS", "IVR_LINNET_TOKENIZER", "IVR_LINNET_VOICE"
    };
    const char *values[] = {"http://127.0.0.1:17932", "1", "1", directory, NULL, NULL, NULL};
#ifdef IVR_WITH_LINNET
    test_linnet_paths_t paths;
    if (speech) {
        linnet_paths(&paths);
        values[4] = paths.weights;
        values[5] = paths.tokenizer;
        values[6] = paths.voice;
    }
#else
    check_false(speech);
#endif
    char *previous[sizeof(names) / sizeof(names[0])] = {0};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        const char *old = getenv(names[i]);
        previous[i] = old ? strdup(old) : NULL;
#ifdef _WIN32
        SetEnvironmentVariableA(names[i], values[i]);
#else
        if (values[i]) setenv(names[i], values[i], 1);
        else unsetenv(names[i]);
#endif
    }
    const char *args[] = {"--config", g_ivr_paths[1], NULL};
    const int spawn = spawn_with_stdout(TEST_BIN_DIR "/ivr_worker", args, g_ivr_paths[5], &g_ivr_worker);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
#ifdef _WIN32
        SetEnvironmentVariableA(names[i], previous[i]);
#else
        if (previous[i]) setenv(names[i], previous[i], 1);
        else unsetenv(names[i]);
#endif
        free(previous[i]);
    }
    check_equal(spawn, 0);
}

/* The fixture is a 2.64 s, 24 kHz LinnetTTS utterance. Measure the decoded
   caller audio, including the pause between the greeting and the instruction. */
enum {
    MENU_RECEIVE_RATE = 16000,
    MENU_FRAME_SAMPLES = MENU_RECEIVE_RATE * IVR_WHIP_AUDIO_FRAME_MS / 1000,
    MENU_MIN_RMS = 200
};
static atomic_uint_fast64_t g_first_menu_audio;

static int on_menu_audio(void *context, const ivr_call_ref_t *call,
                         const uint8_t *pcm, size_t length,
                         uint32_t sample_rate, uint64_t timestamp) {
    audio_probe_t *probe = context;
    if (!probe || !pcm || sample_rate != MENU_RECEIVE_RATE ||
        length != MENU_FRAME_SAMPLES * sizeof(int16_t)) return -1;
    uint_fast64_t initial = 0;
    atomic_compare_exchange_strong(&g_first_menu_audio, &initial, monotonic_ms());
    uint64_t energy = 0;
    for (size_t i = 0; i < length; i += sizeof(int16_t)) {
        int16_t sample;
        memcpy(&sample, pcm + i, sizeof(sample));
        energy += (uint64_t)((int32_t)sample * sample);
    }
    if (energy >= (uint64_t)MENU_MIN_RMS * MENU_MIN_RMS * MENU_FRAME_SAMPLES)
        atomic_fetch_add(&probe->audible, 1u);
    return on_whep_audio(context, call, pcm, length, sample_rate, timestamp);
}

static void connect_automatic_prompt_receiver(int generation) {
    char response[4096];
    int status = 0;
    for (int attempt = 0; attempt < 60; ++attempt) {
        status = post_ivr_room_command("issue_call_media_grant", generation, 0, response, sizeof(response));
        if (status != 503) break;
        proc_sleep(250u);
    }
    if (status != 200) {
        print_child_output(g_ivr_paths[4]);
        print_child_output(g_ivr_paths[5]);
    }
    check(status == 200, "Linked media grant returned %d (%s)", status, response);
    json_value_t *result = ivr_room_response(response);
    const char *token = json_string(json_object_get(result, "media_token"));
    check_not_null(token);
    const ivr_whep_transport_config_t whep = {
        .sfu_base_url = "http://127.0.0.1:17932", .media_token = token,
        .allow_plaintext_loopback = 1, .allow_loopback = 1, .sample_rate = MENU_RECEIVE_RATE,
        .on_audio = on_menu_audio, .audio_context = &g_caller_audio
    };
    const ivr_status_t create = ivr_whep_transport_create(&whep, &g_dialog_whep);
    json_free(result);
    check_equal(create, IVR_OK);
    check_equal(ivr_whep_transport_start(g_dialog_whep, &g_call, "call-42"), IVR_OK);
    check_true(wait_whep_connected(g_dialog_whep));
}

static void await_automatic_call_closure(int generation) {
    char response[4096];
    int status = 0;
    check_true(wait_sfu_room_counts(0, 0, 0));
    for (int attempt = 0; attempt < 50; ++attempt) {
        status = post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response));
        if (status == 409 && strstr(response, "CCXML_CALL_STALE")) break;
        check(status == 409 && (strstr(response, "CCXML_CALL_ENDING") ||
                                strstr(response, "CALL_INPUT_UNAVAILABLE")),
              "Unexpected status while closing generation %d (HTTP %d)", generation, status);
        proc_sleep(100u);
    }
    if (status != 409 || !strstr(response, "CCXML_CALL_STALE")) {
        print_child_output(g_ivr_paths[4]);
        print_child_output(g_ivr_paths[5]);
    }
    check_equal(status, 409);
    check_contains(response, "CCXML_CALL_STALE");
    if (g_dialog_whep) {
        stop_revoked_listener(g_dialog_whep);
        ivr_whep_transport_destroy(g_dialog_whep);
        g_dialog_whep = NULL;
    }
    if (g_dialog_whip) {
        stop_revoked_publisher(g_dialog_whip);
        ivr_whip_transport_destroy(g_dialog_whip);
        g_dialog_whip = NULL;
    }
}

static int page_command(const char *type, int generation, const char *offer, const char *shift,
                        char response[4096]) {
    const int agent = strncmp(type, "agent_", 6) == 0;
    char body[512];
    const int n = fmt(body, sizeof(body),
        "{{\"type\":\"{}\",\"room_id\":\"room-42\",\"participant_id\":\"{}\","
        "\"call_generation\":{},\"offer_id\":\"{}\",{}{}{}\"include_customer\":true}}",
        type, agent ? "seat-1" : "call-42", generation, offer,
        !agent ? "\"interaction_id\":\"" : shift ? "\"shift_id\":\"" : "",
        !agent ? g_interaction : shift ? shift : "", !agent || shift ? "\"," : "");
    check_true(n > 0 && (size_t)n < sizeof(body));
    return post_ivr_room("/api/v1/commands", agent ? g_agent_token : g_ivr_call_token,
                         body, response, 4096);
}

static int seat_command(const char *type, int generation, const char *offer, char response[4096]) {
    return page_command(type, generation, offer, g_shift, response);
}

static void sign_in(const char *state, char response[4096]) {
    check_equal(page_command("agent_sign_in", 0, "", NULL, response), 200);
    json_value_t *data = ivr_room_response(response);
    check_equal(json_get_string(data, "agent_state"), state);
    const char *id = json_get_string(data, "shift_id");
    check_not_null(id);
    check_equal(strlen(id), sizeof(g_shift) - 1u);
    memcpy(g_shift, id, sizeof(g_shift));
    json_free(data);
}

static void finish_wrap_up(char response[4096]) {
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"wrap_up\"");
    check_equal(seat_command("agent_resume", 0, "", response), 409);
    check_equal(seat_command("agent_sign_out", 0, "", response), 200);
    char previous[sizeof(g_shift)];
    memcpy(previous, g_shift, sizeof(previous));
    sign_in("wrap_up", response);
    check_true(strcmp(previous, g_shift) != 0);
    check_equal(page_command("agent_finish_wrap_up", 0, "", previous, response), 409);
    check_contains(response, "AGENT_SHIFT_STALE");
    check_equal(seat_command("agent_finish_wrap_up", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"idle\"");
}

static void read_offer(const char *response, int generation, char offer[64]) {
    json_value_t *result = ivr_room_response(response);
    check_equal((int)json_number(json_object_get(result, "call_generation")), generation);
    const char *id = json_string(json_object_get(result, "offer_id"));
    check_true(id && *id && strlen(id) < 64);
    memcpy(offer, id, strlen(id) + 1u);
    json_free(result);
}

static void start_handoff_endpoint(const char *response, ivr_whip_transport_t **tx,
                                   ivr_whep_transport_t **rx, audio_probe_t *probe, char listener[64]) {
    json_value_t *result = ivr_room_response(response);
    const char *id = json_string(json_object_get(result, "subscribe_id"));
    check_true(id && *id && strlen(id) < 64);
    memcpy(listener, id, strlen(id) + 1u);
    const ivr_whip_transport_config_t whip = {
        .sfu_base_url = "http://127.0.0.1:17932", .sample_rate = MENU_RECEIVE_RATE,
        .media_token = json_string(json_object_get(result, "publish_token")),
        .publisher_id = json_string(json_object_get(result, "publish_id")),
        .allow_plaintext_loopback = 1, .allow_loopback = 1, .connect_timeout_ms = 10000u
    };
    const ivr_whep_transport_config_t whep = {
        .sfu_base_url = whip.sfu_base_url, .sample_rate = MENU_RECEIVE_RATE,
        .media_token = json_string(json_object_get(result, "subscribe_token")),
        .allow_plaintext_loopback = 1, .allow_loopback = 1, .connect_timeout_ms = 10000u,
        .on_audio = on_menu_audio, .audio_context = probe
    };
    check_true(whip.publisher_id && whip.media_token && whep.media_token);
    probe->call = &g_call;
    atomic_store(&probe->frames, 0u);
    atomic_store(&probe->audible, 0u);
    check_equal(ivr_whip_transport_create(&whip, tx), IVR_OK);
    check_equal(ivr_whep_transport_create(&whep, rx), IVR_OK);
    json_free(result);
    check_equal(ivr_whip_transport_start(*tx, &g_call), IVR_OK);
    check_true(wait_whip_connected(*tx));
}

static void publish_muted_frame(ivr_whip_transport_t *publisher) {
    static const int16_t silence[MENU_FRAME_SAMPLES] = {0};
    ivr_media_transport_t pipe;
    ivr_whip_transport_get_transport(publisher, &pipe);
    const uint64_t began = monotonic_ms();
    check_equal(pipe.play_audio(pipe.context, &g_call, (const uint8_t *)silence,
                                sizeof(silence), MENU_RECEIVE_RATE), 0);
    check_true(monotonic_ms() - began < 1000u);
}

static void check_muted_handoff(void) {
    /* Both real listeners must decode RTP before either endpoint declares
       itself ready. No WAV decoding or worker startup on this path. */
    const uint64_t began = monotonic_ms();
    do {
        publish_muted_frame(g_transport);
        publish_muted_frame(g_dialog_whip);
        proc_sleep(IVR_WHIP_AUDIO_FRAME_MS);
    } while ((atomic_load(&g_caller_audio.frames) < 5 || atomic_load(&g_dialog_audio.frames) < 5) &&
             monotonic_ms() - began < 1000u);
    check_greater_equal(atomic_load(&g_caller_audio.frames), (uint64_t)5);
    check_greater_equal(atomic_load(&g_dialog_audio.frames), (uint64_t)5);
    check_equal(atomic_load(&g_caller_audio.audible), 0u);
    check_equal(atomic_load(&g_dialog_audio.audible), 0u);
    fprintf(stderr, "ACD both muted paths decoded after %llu ms\n",
            (unsigned long long)(monotonic_ms() - began));
}

static void send_handoff_audio(ivr_whip_transport_t *publisher, audio_probe_t *receiver) {
    ivr_media_transport_t pipe;
    ivr_whip_transport_get_transport(publisher, &pipe);
    int16_t samples[MENU_FRAME_SAMPLES];
    for (size_t i = 0; i < MENU_FRAME_SAMPLES; ++i) samples[i] = i % 32 < 16 ? 5000 : -5000;
    const uint64_t previous = atomic_load(&receiver->frames);
    const unsigned audible = atomic_load(&receiver->audible);
    for (int i = 0; i < 16; ++i) {
        check_equal(pipe.play_audio(pipe.context, &g_call, (const uint8_t *)samples,
                                    sizeof(samples), MENU_RECEIVE_RATE), 0);
        proc_sleep(IVR_WHIP_AUDIO_FRAME_MS);
    }
    check_true(wait_whep_frames_greater_than(receiver, previous + 4u));
    check_greater(atomic_load(&receiver->audible), audible);
}

static void sign_agent(const turbo_media_auth_config_t *auth, const char *scopes) {
    const int64_t now = (int64_t)time(NULL);
    const turbo_media_auth_claims_t seat = {
        .subject = "operator", .audience = "turbomedia-room-control",
        .scope = scopes,
        .room_id = "room-42", .participant_id = "seat-1", .issued_at = now, .expires_at = now + 120
    };
    free(g_agent_token);
    g_agent_token = turbo_media_auth_issue(auth, &seat);
    check_not_null(g_agent_token);
}

static void accept_waiting_call(int generation, const char *offer, char response[4096], int sip) {
    check_equal(seat_command("agent_accept", generation, offer, response), 200);
    check_contains(response, "\"agent_state\":\"connecting\"");
    check_null(strstr(response, "publish_token"));
    check_null(strstr(response, "subscribe_token"));
    for (int n = 0; n < 80; ++n) {
        if (sip) trunk_tick(100u);
        else proc_sleep(100u);
        check_equal(seat_command("agent_status", generation, offer, response), 200);
        if (strstr(response, "\"publish_token\"")) return;
    }
    check_contains(response, "\"publish_token\"");
}

static int consult_command(const turbo_media_auth_config_t *auth, const char *type,
                           int generation, const char *offer, const char *consult,
                           const char *shift, char response[4096]) {
    char body[640];
    const char *ticket = "";
    if (!strcmp(type, "agent_set_ticket"))
        ticket = auth ? ",\"ticket\":{\"title\":\"Address change\",\"status\":\"resolved\",\"revision\":1}"
                      : ",\"ticket\":{\"title\":\"Address change\",\"status\":\"open\",\"revision\":0}";
    const int n = fmt(body, sizeof(body),
        "{{\"type\":\"{}\",\"room_id\":\"room-42\",\"participant_id\":\"{}\","
        "\"call_generation\":{},\"offer_id\":\"{}\",\"{}\":\"{}\","
        "\"consult_agent_id\":\"seat-2\",\"include_customer\":true,\"include_ticket\":true{}{}{}{}}}",
        type, auth ? "seat-2" : "seat-1", generation, offer,
        !strcmp(type, "agent_media_ready") ? "publish_id" : "consult_id", consult, ticket,
        shift ? ",\"shift_id\":\"" : "", shift ? shift : "", shift ? "\"" : "");
    check_true(n > 0 && (size_t)n < sizeof(body));
    char *token = NULL;
    if (auth) {
        const int64_t now = time(NULL);
        const turbo_media_auth_claims_t claims = {
            .subject = "second", .audience = "turbomedia-room-control",
            .scope = "room.call.agent room.skill.help room.skill.sales room.customer.read room.ticket.write",
            .room_id = "room-42", .participant_id = "seat-2", .issued_at = now, .expires_at = now + 120
        };
        token = turbo_media_auth_issue(auth, &claims);
        check_not_null(token);
    }
    const int status = post_ivr_room("/api/v1/commands", auth ? token : g_agent_token,
                                     body, response, 4096);
    free(token);
    return status;
}

static const char *check_desk_record(const char *line, const char *channel, const char *match, const char *customer,
                                    const char *outcome) {
    const char *end = strchr(line, '\n');
    check_not_null(end);
    json_value_t *record = json_parse(line, (size_t)(end - line));
    check_not_null(record);
    check_equal(json_get_string(record, "channel"), channel);
    check_equal(json_get_string(record, "match"), match);
    check_equal(json_get_string(record, "customer_id"), customer);
    check_equal(json_get_string(record, "outcome"), outcome);
    if (!strcmp(outcome, "answered")) {
        check_equal(json_get_string(record, "interaction_id"), g_interaction);
        check_equal(json_get_string(record, "agent_id"), "seat-2");
        const json_value_t *ticket = json_object_get(record, "ticket");
        check_not_null(ticket);
        check_equal(json_get_string(ticket, "title"), "Address change");
        check_equal(json_get_string(ticket, "status"), "resolved");
        check_equal(json_number(json_object_get(ticket, "revision")), 2.0);
        check_true(json_number(json_object_get(record, "talk_ms")) > 0);
    } else {
        check_equal(json_get_string(record, "agent_id"), "");
        check_null(json_object_get(record, "ticket"));
        check_equal(json_number(json_object_get(record, "talk_ms")), 0.0);
    }
    json_free(record);
    return end + 1;
}

static void resume_customer(const turbo_media_auth_config_t *auth, int generation,
                            const char *offer, const char *shift, char response[4096]) {
    ivr_whip_transport_t **tx = auth ? &g_consult_tx : &g_dialog_whip;
    ivr_whep_transport_t **rx = auth ? &g_consult_rx : &g_dialog_whep;
    audio_probe_t *audio = auth ? &g_consult_audio : &g_dialog_audio;
    check_contains(response, "\"resume_required\":true");
    check_null(strstr(response, "Case-7"));
    json_value_t *result = ivr_room_response(response);
    const char *publisher = json_get_string(result, "publish_id");
    check_not_null(publisher);
    stop_revoked_listener(*rx);
    stop_revoked_publisher(*tx);
    ivr_whep_transport_destroy(*rx);
    ivr_whip_transport_destroy(*tx);
    *rx = NULL;
    *tx = NULL;
    char listener[64];
    start_handoff_endpoint(response, tx, rx, audio, listener);
    publish_muted_frame(*tx);
    check_equal(ivr_whep_transport_start(*rx, &g_call, listener), IVR_OK);
    check_true(wait_whep_connected(*rx));
    for (int i = 0; i < 8; ++i) {
        publish_muted_frame(*tx);
        proc_sleep(IVR_WHIP_AUDIO_FRAME_MS);
    }
    check_true(wait_whep_frames_greater_than(audio, 0u));
    check_equal(consult_command(auth, "agent_media_ready", generation, offer, "stale", shift, response), 409);
    check_contains(response, "CALL_MEDIA_NOT_READY");
    check_equal(consult_command(auth, "agent_media_ready", generation, offer, publisher, shift, response), 200);
    check_contains(response, "\"agent_state\":\"active\"");
    json_free(result);
}

static void check_consult(const turbo_media_auth_config_t *auth, int generation,
                          const char *offer, char response[4096], int sip) {
    char id[64] = "", shift[33], listener[64], stale[64] = "";
    check_equal(consult_command(NULL, "agent_set_ticket", generation, offer, "", g_shift, response), 403);
    check_contains(response, "TICKET_FORBIDDEN");
    sign_agent(auth, sip ? "room.call.agent room.skill.sales room.customer.read room.ticket.write"
                         : "room.call.agent room.skill.help room.customer.read room.ticket.write");
    check_equal(consult_command(NULL, "agent_status", generation, offer, "", g_shift, response), 200);
    check_contains(response, "\"ticket\":null");
    check_equal(consult_command(NULL, "agent_set_ticket", generation, offer, "", g_shift, response), 200);
    check_contains(response, "\"revision\":1");
    check_equal(consult_command(NULL, "agent_set_ticket", generation, offer, "", g_shift, response), 409);
    check_contains(response, "TICKET_STALE");
    check_equal(consult_command(NULL, "agent_consult", generation, offer, "", g_shift, response), 409);
    check_equal(consult_command(auth, "agent_sign_in", 0, "", "", NULL, response), 200);
    json_value_t *login = ivr_room_response(response);
    const char *value = json_get_string(login, "shift_id");
    check_true(value && strlen(value) == sizeof(shift) - 1);
    memcpy(shift, value, sizeof(shift));
    json_free(login);
    for (int attempt = sip ? 2 : 0; attempt < 3; ++attempt) {
        check_equal(consult_command(NULL, "agent_consult", generation, offer, "", g_shift, response), 200);
        check_contains(response, "\"consult_state\":\"offered\"");
        check_equal(consult_command(auth, "agent_poll", 0, "", "", shift, response), 200);
        read_offer(response, generation, id);
        check_true(strcmp(id, offer) && strcmp(id, stale));
        check_equal(consult_command(NULL, "agent_transfer", generation, offer, id, g_shift, response), 409);
        if (!attempt) {
            check_equal(consult_command(auth, "agent_decline", generation, id, "", shift, response), 200);
            memcpy(stale, id, strlen(id) + 1);
            continue;
        }
        check_equal(consult_command(auth, "agent_accept", generation, id, "", shift, response), 200);
        start_handoff_endpoint(response, &g_consult_tx, &g_consult_rx, &g_consult_audio, listener);
        publish_muted_frame(g_consult_tx);
        check_equal(consult_command(auth, "agent_media_published", generation, id, "", shift, response), 200);
        check_equal(ivr_whep_transport_start(g_consult_rx, &g_call, listener), IVR_OK);
        check_true(wait_whep_connected(g_consult_rx));
        for (int i = 0; i < 8; ++i) {
            publish_muted_frame(g_consult_tx);
            proc_sleep(IVR_WHIP_AUDIO_FRAME_MS);
        }
        check_true(wait_whep_frames_greater_than(&g_consult_audio, 0u));
        check_equal(consult_command(auth, "agent_media_ready", generation, id, "", shift, response), 200);
        check_contains(response, "\"consult\":true");
        check_equal(consult_command(auth, "agent_status", generation, id, "", shift, response), 200);
        check_null(strstr(response, "Case-7"));
        check_null(strstr(response, "\"ticket\""));
        check_equal(consult_command(auth, "agent_set_ticket", generation, id, "", shift, response), 409);
        check_equal(seat_command("agent_status", generation, offer, response), 200);
        check_contains(response, "\"consult_state\":\"private\"");
        if (!sip) {
            check_equal(seat_command("get_call_input", generation, offer, response), 200);
            check_null(strstr(response, "consult_id"));
            check_contains(response, "\"on_hold\":true");
        } else trunk_tick(100u);
        const unsigned heard = atomic_load(&g_caller_audio.audible);
        send_handoff_audio(g_dialog_whip, &g_consult_audio);
        send_handoff_audio(g_consult_tx, &g_dialog_audio);
        check_equal(atomic_load(&g_caller_audio.audible), heard);
        check_equal(consult_command(NULL, "agent_transfer", generation, offer, stale, g_shift, response), 409);
        if (attempt == 1) {
            check_equal(consult_command(NULL, "agent_cancel_consult", generation, offer, id, g_shift, response), 200);
            stop_revoked_listener(g_consult_rx);
            ivr_whep_transport_destroy(g_consult_rx);
            g_consult_rx = NULL;
            stop_revoked_publisher(g_consult_tx);
            ivr_whip_transport_destroy(g_consult_tx);
            g_consult_tx = NULL;
            resume_customer(NULL, generation, offer, g_shift, response);
            send_handoff_audio(g_transport, &g_dialog_audio);
            send_handoff_audio(g_dialog_whip, &g_caller_audio);
            memcpy(stale, id, strlen(id) + 1);
        }
    }
    check_equal(consult_command(NULL, "agent_transfer", generation, offer, id, g_shift, response), 200);
    check_contains(response, "wrap_up");
    check_equal(seat_command("agent_status", generation, offer, response), 409);
    check_null(strstr(response, "Case-7"));
    check_equal(consult_command(NULL, "agent_set_ticket", generation, offer, "", g_shift, response), 409);
    check_equal(seat_command("agent_hangup", generation, offer, response), 409);
    check_equal(consult_command(auth, "agent_leave_consult", generation, id, "", shift, response), 409);
    check_equal(consult_command(auth, "agent_status", generation, id, "", shift, response), 200);
    resume_customer(auth, generation, id, shift, response);
    check_true(wait_sfu_room_counts(4, 4, 2));
    check_equal(consult_command(auth, "agent_status", generation, id, "", shift, response), 200);
    check_contains(response, "Case-7");
    json_value_t *transferred = ivr_room_response(response);
    check_equal(json_get_string(json_object_get(transferred, "customer"), "interaction_id"), g_interaction);
    check_equal(json_get_string(json_object_get(transferred, "ticket"), "status"), "open");
    check_equal(consult_command(auth, "agent_set_ticket", generation, id, "", shift, response), 200);
    check_contains(response, "\"revision\":2");
    json_free(transferred);
    if (sip) return;
    check_equal(seat_command("get_call_input", generation, offer, response), 200);
    check_null(strstr(response, "on_hold"));
    char unchanged[64];
    read_offer(response, generation, unchanged);
    check_equal(unchanged, offer);
    send_handoff_audio(g_transport, &g_consult_audio);
    send_handoff_audio(g_consult_tx, &g_caller_audio);
    fprintf(stderr, "ACD private consult isolated, original resumed, transferred audio verified\n");
    check_equal(consult_command(auth, "agent_hangup", generation, id, "", shift, response), 200);
}

static void check_agent_handoff(const turbo_media_auth_config_t *auth, int generation) {
    char response[4096], old_offer[64], offer[64], customer_rx[64], agent_rx[64];
    sign_agent(auth, "room.call.agent");
    check_equal(page_command("agent_sign_in", 0, "", NULL, response), 403);
    check_contains(response, "AGENT_SKILL_REQUIRED");
    sign_agent(auth, "room.skill.help");
    check_equal(page_command("agent_sign_in", 0, "", NULL, response), 401);
    sign_agent(auth, "room.call.agent room.skill.sales");
    check_equal(post_ivr_room_command("agent_poll", generation, 0, response, sizeof(response)), 401);
    for (int n = 0; n < 80; ++n) {
        check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
        if (strstr(response, "\"agent_state\":\"queued\"")) break;
        proc_sleep(100u);
    }
    check_contains(response, "\"agent_state\":\"queued\"");
    check_contains(response, "\"queue_audio\":true");
    const unsigned before_queue = atomic_load(&g_caller_audio.audible);
    for (int n = 0; n < 80 && atomic_load(&g_caller_audio.audible) < before_queue + 10u; ++n)
        proc_sleep(50u);
    check_greater_equal(atomic_load(&g_caller_audio.audible), before_queue + 10u);
    ivr_whep_transport_destroy(g_whep_transport);
    g_whep_transport = NULL;
    ivr_whip_transport_destroy(g_transport);
    g_transport = NULL;
    check_equal(page_command("agent_poll", 0, "", NULL, response), 409);
    sign_in("idle", response);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"idle\"");
    check_null(strstr(response, "offer_id"));
    sign_agent(auth, "room.call.agent room.skill.sales room.skill.help");
    check_equal(page_command("agent_sign_in", 0, "", NULL, response), 409);
    check_contains(response, "AGENT_SIGNED_IN");
    check_equal(seat_command("agent_pause", 0, "", response), 200);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"paused\"");
    check_null(strstr(response, "offer_id"));
    check_equal(seat_command("agent_resume", 0, "", response), 200);
    char previous[sizeof(g_shift)];
    memcpy(previous, g_shift, sizeof(previous));
    check_equal(seat_command("agent_sign_out", 0, "", response), 200);
    sign_in("idle", response);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    read_offer(response, generation, old_offer);
    sign_agent(auth, "room.call.agent room.skill.sales");
    check_equal(seat_command("agent_poll", 0, "", response), 403);
    check_null(strstr(response, "offer_id"));
    check_equal(seat_command("agent_accept", generation, old_offer, response), 403);
    check_contains(response, "AGENT_SKILL_REQUIRED");
    sign_agent(auth, "room.call.agent room.skill.help");
    check_equal(page_command("agent_accept", generation, old_offer, previous, response), 409);
    check_contains(response, "AGENT_SHIFT_STALE");
    check_equal(seat_command("agent_pause", 0, "", response), 409);
    check_equal(seat_command("agent_sign_out", 0, "", response), 409);
    check_equal(seat_command("agent_decline", generation, old_offer, response), 200);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    read_offer(response, generation, old_offer);
    /* Leave one offer unanswered. The caller stays queued with the same
       generation and can accept a fresh reservation after the ringing lease. */
    const uint64_t ringing = monotonic_ms();
    int status;
    do {
        proc_sleep(250u);
        check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
        status = seat_command("agent_status", generation, old_offer, response);
        check_true(status == 200 || status == 409);
    } while (status == 200 && monotonic_ms() - ringing < 13000u);
    check_equal(status, 409);
    check_contains(response, "AGENT_OFFER_STALE");
    check_greater_equal(monotonic_ms() - ringing, (uint64_t)9500u);
    /* One WAV cannot account for this many audible frames. */
    check_greater(atomic_load(&g_caller_audio.audible), before_queue + MENU_EXPECTED_FRAMES);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    read_offer(response, generation, offer);
    check_true(strcmp(offer, old_offer) != 0);
    check_equal(seat_command("agent_accept", generation, old_offer, response), 409);
    check_equal(seat_command("agent_accept", generation + 1, offer, response), 409);
    accept_waiting_call(generation, offer, response, 0);
    stop_revoked_listener(g_dialog_whep);
    ivr_whep_transport_destroy(g_dialog_whep);
    g_dialog_whep = NULL;
    start_handoff_endpoint(response, &g_dialog_whip, &g_dialog_whep, &g_dialog_audio, agent_rx);
    publish_muted_frame(g_dialog_whip);
    check_equal(seat_command("agent_media_published", generation, offer, response), 200);
    check_equal(seat_command("agent_media_ready", generation, offer, response), 409);
    check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
    start_handoff_endpoint(response, &g_transport, &g_whep_transport, &g_caller_audio, customer_rx);
    publish_muted_frame(g_transport);
    check_true(strcmp(customer_rx, agent_rx) != 0);
    check_equal(seat_command("call_media_published", generation, offer, response), 200);
    check_contains(response, "\"both_published\":true");
    check_equal(ivr_whep_transport_start(g_whep_transport, &g_call, customer_rx), IVR_OK);
    check_true(wait_whep_connected(g_whep_transport));
    check_equal(ivr_whep_transport_start(g_dialog_whep, &g_call, agent_rx), IVR_OK);
    check_true(wait_whep_connected(g_dialog_whep));
    check_muted_handoff();
    check_equal(seat_command("call_media_ready", generation, offer, response), 200);
    check_contains(response, "\"agent_state\":\"connecting\"");
    check_equal(seat_command("agent_status", generation, offer, response), 200);
    check_null(strstr(response, "\"customer\":"));
    check_equal(seat_command("agent_media_ready", generation, offer, response), 200);
    check_contains(response, "\"agent_state\":\"active\"");

    /* Measure the asynchronous first send after synchronous WAV admission.
       The five-second completion budget includes both load and playback. */
    ivr_media_transport_t customer;
    ivr_whip_transport_get_transport(g_transport, &customer);
    char resource[128];
    const ivr_bytes_view_t asset = open_prompt_player(&customer, resource, sizeof(resource));
    const uint64_t before = ivr_whip_transport_frames_sent(g_transport);
    const uint64_t began = monotonic_ms();
    check_equal(ivr_prompt_player_start(g_prompt_player, 1u, 0, &asset), IVR_OK);
    const uint64_t player_started = monotonic_ms();
    while (ivr_whip_transport_frames_sent(g_transport) == before && !atomic_load(&g_prompt_result.done) &&
           monotonic_ms() - player_started < 1000u)
        proc_sleep(5u);
    const int completed = atomic_load(&g_prompt_result.done);
    fprintf(stderr, "ACD WAV admission %llu ms, first send after admission %llu ms, connected %d\n",
            (unsigned long long)(player_started - began), (unsigned long long)(monotonic_ms() - player_started),
            (int)ivr_whip_transport_connected(g_transport));
    if (completed) check_equal(g_prompt_result.outcome, IVR_PROMPT_FINISHED);
    check_greater(ivr_whip_transport_frames_sent(g_transport), before);
    await_prompt_result(1u, began);
    check_equal(g_prompt_result.frames_sent, MENU_EXPECTED_FRAMES);
    check_equal(ivr_whip_transport_frames_sent(g_transport), before + MENU_EXPECTED_FRAMES);
    check_greater(atomic_load(&g_dialog_audio.audible), 4u);
    check_equal(seat_command("agent_status", generation, offer, response), 200);
    check_null(strstr(response, "\"customer\":"));
    sign_agent(auth, "room.call.agent room.skill.sales room.customer.read");
    check_equal(seat_command("agent_status", generation, offer, response), 403);
    check_null(strstr(response, "\"customer\":"));
    check_null(strstr(response, "publish_token"));
    sign_agent(auth, "room.call.agent room.skill.help room.customer.read");
    check_equal(seat_command("agent_status", generation, offer, response), 200);
    check_contains(response, "\"match\":\"rtc_account\"");
    json_value_t *status_json = ivr_room_response(response);
    check_equal(json_get_string(json_object_get(status_json, "customer"), "interaction_id"), g_interaction);
    json_free(status_json);
    check_contains(response, "Case-7");
    check_null(strstr(response, "\"phone\""));
    check_equal(seat_command("get_call_input", generation, offer, response), 200);
    check_null(strstr(response, "\"customer\":"));
    send_handoff_audio(g_transport, &g_dialog_audio);
    check_equal(atomic_load(&g_caller_audio.audible), 0u);
    send_handoff_audio(g_dialog_whip, &g_caller_audio);
    fprintf(stderr, "ACD decoded customer to agent %llu frames, agent to customer %llu frames\n",
            (unsigned long long)atomic_load(&g_dialog_audio.frames),
            (unsigned long long)atomic_load(&g_caller_audio.frames));
    check_equal(page_command("agent_hangup", generation, offer, previous, response), 409);
    check_contains(response, "AGENT_SHIFT_STALE");
    check_consult(auth, generation, offer, response, 0);
    await_automatic_call_closure(generation);
    size_t journal_size;
    char *journal = tt_read_file(g_ivr_paths[7], &journal_size);
    check_not_null(journal);
    const char *end = check_desk_record(journal, "rtc", "rtc_account", "account-A", "answered");
    check_equal((size_t)(end - journal), journal_size);
    free(journal);
    stop_revoked_listener(g_consult_rx);
    stop_revoked_publisher(g_consult_tx);
    stop_revoked_listener(g_whep_transport);
    stop_revoked_publisher(g_transport);
    check_equal(seat_command("agent_status", generation, offer, response), 409);
    finish_wrap_up(response);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"idle\"");
}

static int menu_input_generation(int generation) {
    char response[4096];
    check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
    json_value_t *result = ivr_room_response(response);
    const int input = (int)json_number(json_object_get(result, "input_generation"));
    json_free(result);
    return input;
}

static int sip_wait_for_offer(char offer[64]) {
    enum { MENU_TIMEOUT_MS = 5000, GATEWAY_POLL_GRACE_MS = 300,
           OFFER_TIMEOUT_MS = 8000, ANSWER_TO_OFFER_MS = 11900 };
    char response[4096];
    trunk_invite();
    /* The gateway owns the join reply. Observe its actual input window
       rather than sending customer commands from another client. */
    const uint64_t answered = monotonic_ms();
    while (trunk.audible <= 25u && monotonic_ms() - answered < MENU_TIMEOUT_MS)
        trunk_tick(50u);
    check_greater(trunk.audible, 25u);
    check_equal(post_ivr_room("/api/v1/commands", IVR_ROOM_TEST_TOKEN,
        "{\"type\":\"get_participant\",\"room_id\":\"room-42\",\"participant_id\":\"call-42\"}",
        response, sizeof(response)), 200);
    json_value_t *result = ivr_room_response(response);
    const int generation = (int)json_number(json_object_get(json_object_get(result, "participant"), "call_generation"));
    check_null(json_object_get(json_object_get(result, "participant"), "interaction_id"));
    json_free(result);
    check_greater(generation, 0);
    int input = 0;
    while (!input && monotonic_ms() - answered < MENU_TIMEOUT_MS) {
        trunk_tick(100u);
        input = (int)gateway_desk_input_window(trunk.gateway, 0);
    }
    const uint64_t elapsed = monotonic_ms() - answered;
    check(input > 0 && elapsed <= MENU_TIMEOUT_MS,
          "SIP dialog %u input %d after %llu ms (%u audible frames)",
          trunk.dialog, input, (unsigned long long)elapsed, trunk.audible);
    fprintf(stderr, "SIP dialog %u opened input after %llu ms, %u audible frames\n",
            trunk.dialog, (unsigned long long)elapsed, trunk.audible);
    trunk_tick(GATEWAY_POLL_GRACE_MS);
    check_equal(gateway_desk_input_window(trunk.gateway, 0), (uint32_t)input);
    /* One telephone event with three identical final reports. */
    for (unsigned i = 1; i <= 8; ++i) {
        const unsigned duration = (i < 6 ? i : 6u) * 160u;
        const uint8_t digit[] = {1, i < 6 ? 10 : 138, (uint8_t)(duration >> 8), (uint8_t)duration};
        trunk_packet(101, i == 1, digit, sizeof(digit));
        trunk_tick(20u);
    }
    trunk.timestamp += 960u;
    const uint64_t start = monotonic_ms();
    do {
        trunk_tick(150u);
        check_equal(seat_command("agent_poll", 0, "", response), 200);
    } while (!strstr(response, "\"agent_state\":\"offered\"") &&
             monotonic_ms() - start < OFFER_TIMEOUT_MS && monotonic_ms() - answered < ANSWER_TO_OFFER_MS);
    const uint64_t now = monotonic_ms();
    check(strstr(response, "\"agent_state\":\"offered\"") && now - start <= OFFER_TIMEOUT_MS &&
          now - answered <= ANSWER_TO_OFFER_MS,
          "SIP dialog %u no timely offer after input %d (%llu ms since DTMF)",
          trunk.dialog, input, (unsigned long long)(now - start));
    read_offer(response, generation, offer);
    return generation;
}

static void sip_caller_hangup(int generation, const char *offer) {
    char response[4096];
    trunk_request("BYE", 2u, "");
    const uint64_t closing = monotonic_ms();
    while ((!trunk.hung_up || !gateway_idle(trunk.gateway)) && monotonic_ms() - closing < 15000u)
        trunk_tick(10u);
    check_true(trunk.hung_up && gateway_idle(trunk.gateway));
    await_automatic_call_closure(generation);
    check_equal(seat_command("agent_status", generation, offer, response), 409);
}

static void start_assigned_room(const char *join) {
    const char *args[] = {"--config", g_ivr_paths[0], NULL};
    check_equal(spawn_with_stdout(TEST_BIN_DIR "/room_service", args, g_ivr_paths[4], &g_room_service), 0);
    char response[4096];
    int status = 0;
    for (int attempt = 0; attempt < 50 && !status; ++attempt) {
        status = post_ivr_room("/api/v1/commands", IVR_ROOM_TEST_TOKEN,
            "{\"type\":\"create_room\",\"room_id\":\"room-42\",\"room_type\":\"call\"}",
            response, sizeof(response));
        if (!status) proc_sleep(100u);
    }
    if (status != 200) print_child_output(g_ivr_paths[4]);
    check_equal(status, 200);
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, join, response, sizeof(response)), 409);
    check_contains(response, "CALL_MEDIA_ROUTE_UNAVAILABLE");
    const char *assign = "{\"type\":\"assign_sfu_node\",\"room_id\":\"room-42\","
        "\"participant_id\":\"call-42\",\"node_id\":\"sfu-whip-1\"}";
    check_equal(post_ivr_room("/api/v1/commands", g_ivr_call_token, assign, response, sizeof(response)), 401);
    check_equal(post_ivr_room("/api/v1/commands", IVR_ROOM_TEST_TOKEN, assign, response, sizeof(response)), 200);
}

/* Crash only RoomService before media allocation. Keep the SFU, credentials
   and files, then replay a delayed request against the replacement process. */
static int restart_after_admission(const char *join) {
    char response[4096];
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, join, response, sizeof(response)), 200);
    json_value_t *result = ivr_room_response(response);
    const json_value_t *participant = json_object_get(result, "participant");
    remember_interaction(participant);
    const int generation = (int)json_number(json_object_get(participant, "call_generation"));
    json_free(result);
    check_greater(generation, 0);
    kill_child(&g_room_service);
    start_assigned_room(join);
    return generation;
}

static void check_delayed_hangup(int previous, int current) {
    char response[4096];
    check_equal(current, previous);
    check_equal(post_ivr_room_command("remove_participant", previous, 0, response, sizeof(response)), 409);
    check_contains(response, "CCXML_CALL_STALE");
}

static void check_sip_audio(ivr_whip_transport_t *tx, audio_probe_t *probe) {
    ivr_media_transport_t publisher;
    ivr_whip_transport_get_transport(tx, &publisher);
    int16_t samples[MENU_FRAME_SAMPLES];
    uint8_t pcmu[160];
    for (size_t i = 0; i < MENU_FRAME_SAMPLES; ++i) samples[i] = i % 32 < 16 ? 5000 : -5000;
    for (size_t i = 0; i < sizeof(pcmu); ++i) pcmu[i] = i % 16 < 8 ? 0x97 : 0x17;
    const unsigned heard = atomic_load(&probe->audible);
    trunk.audible = 0;
    for (int i = 0; i < 150 && (trunk.audible < 8u || atomic_load(&probe->audible) < heard + 8u); ++i) {
        check_equal(publisher.play_audio(publisher.context, &g_call, (const uint8_t *)samples,
                                         sizeof(samples), MENU_RECEIVE_RATE), 0);
        trunk_packet(0, 0, pcmu, sizeof(pcmu));
        trunk.timestamp += 160u;
        trunk_tick(20u);
    }
    check_greater_equal(trunk.audible, 8u);
    check_greater_equal(atomic_load(&probe->audible), heard + 8u);
}

static void check_sip_handoff(const turbo_media_auth_config_t *auth, int previous) {
    sign_agent(auth, "room.call.agent room.skill.sales room.customer.read");
    trunk_start(g_ivr_call_token);
    char response[4096], offer[64], agent_rx[64];
    sign_in("idle", response);
    const int generation = sip_wait_for_offer(offer);
    check_delayed_hangup(previous, generation);
    check_equal(seat_command("agent_status", generation, offer, response), 200);
    check_null(strstr(response, "\"customer\":"));
    const unsigned before_queue = trunk.audible;
    for (int n = 0; n < 40 && trunk.audible < before_queue + 10u; ++n) trunk_tick(100u);
    check_greater_equal(trunk.audible, before_queue + 10u);
    accept_waiting_call(generation, offer, response, 1);
    start_handoff_endpoint(response, &g_dialog_whip, &g_dialog_whep, &g_dialog_audio, agent_rx);
    check_equal(seat_command("agent_media_published", generation, offer, response), 200);
    const uint64_t publishing = monotonic_ms();
    while (!strstr(response, "\"both_published\":true") && monotonic_ms() - publishing < 8000u) {
        trunk_tick(100u);
        check_equal(seat_command("agent_status", generation, offer, response), 200);
    }
    check_contains(response, "\"both_published\":true");
    check_equal(ivr_whep_transport_start(g_dialog_whep, &g_call, agent_rx), IVR_OK);
    check_true(wait_whep_connected(g_dialog_whep));
    check_true(wait_whep_frames_greater_than(&g_dialog_audio, 2u));
    check_equal(atomic_load(&g_dialog_audio.audible), 0u);
    check_equal(seat_command("agent_media_ready", generation, offer, response), 200);
    check_sip_audio(g_dialog_whip, &g_dialog_audio);
    check_equal(seat_command("agent_status", generation, offer, response), 200);
    check_contains(response, "\"agent_state\":\"active\"");
    check_contains(response, "\"match\":\"number_hint\"");
    check_contains(response, "Case-7");
    check_null(strstr(response, "\"phone\""));
    check_null(strstr(response, "\"rtc_id\""));
    json_value_t *status_json = ivr_room_response(response);
    remember_interaction(json_object_get(status_json, "customer"));
    json_free(status_json);
    check_consult(auth, generation, offer, response, 1);
    check_sip_audio(g_consult_tx, &g_consult_audio);
    fprintf(stderr, "SIP private consult transferred with two-way PCMU audio\n");
    sip_caller_hangup(generation, offer);
    stop_revoked_listener(g_consult_rx);
    stop_revoked_publisher(g_consult_tx);
    finish_wrap_up(response);

    /* A withheld caller reuses the same physical slot. Neither the previous
       customer's hangup nor the previous seat reservation owns this call. */
    char next_offer[64];
    const int next = sip_wait_for_offer(next_offer);
    check_greater(next, generation);
    check_true(strcmp(offer, next_offer) != 0);
    check_equal(post_ivr_room_command("remove_participant", generation, 0, response, sizeof(response)), 409);
    check_contains(response, "CCXML_CALL_STALE");
    check_equal(seat_command("agent_accept", generation, offer, response), 409);
    check_equal(seat_command("agent_status", next, next_offer, response), 200);
    check_contains(response, "\"agent_state\":\"offered\"");
    check_null(strstr(response, "Case-7"));
    sip_caller_hangup(next, next_offer);

    /* A third caller hangs up after the seat accepts but before either
       listener confirms reception. No conversation has started yet. */
    const int connecting = sip_wait_for_offer(offer);
    check_greater(connecting, next);
    check_equal(seat_command("agent_accept", connecting, offer, response), 200);
    check_contains(response, "\"agent_state\":\"connecting\"");
    check_null(strstr(response, "\"customer\":"));
    sip_caller_hangup(connecting, offer);
    check_equal(seat_command("agent_media_ready", connecting, offer, response), 409);
    check_contains(response, "AGENT_OFFER_STALE");
    check_null(strstr(response, "Case-7"));
    size_t size;
    char *cdr = tt_read_file(g_ivr_paths[7], &size);
    check_not_null(cdr);
    const char *second = check_desk_record(cdr, "sip", "number_hint", "account-A", "answered");
    const char *third = check_desk_record(second, "sip", "anonymous", "", "abandoned");
    const char *end = check_desk_record(third, "sip", "number_hint", "account-A", "abandoned");
    check_equal((size_t)(end - cdr), size);
    check_null(strstr(cdr, "\"phone\""));
    check_null(strstr(cdr, "Case-7"));
    check_null(strstr(cdr, "call-42"));
    const char *query = "{\"type\":\"get_call_operations\",\"room_id\":\"room-42\","
                        "\"participant_id\":\"supervisor\"}";
    check_equal(post_ivr_room("/api/v1/commands", IVR_ROOM_TEST_TOKEN, query, response, 4096), 403);
    const int64_t now = time(NULL);
    const turbo_media_auth_claims_t supervisor = {
        .subject = "supervisor", .audience = "turbomedia-room-control", .scope = "room.ops.read",
        .room_id = "room-42", .participant_id = "supervisor", .issued_at = now, .expires_at = now + 120
    };
    char *token = turbo_media_auth_issue(auth, &supervisor);
    check_not_null(token);
    check_equal(post_ivr_room("/api/v1/commands", token, query, response, 4096), 200);
    free(token);
    check_null(strstr(response, "account-A"));
    check_null(strstr(response, "Address change"));
    check_null(strstr(response, g_interaction));
    json_value_t *stats = ivr_room_response(response);
    check_equal(json_number(json_object_get(stats, "calls")), 3.0);
    check_equal(json_number(json_object_get(stats, "sip")), 3.0);
    check_equal(json_number(json_object_get(stats, "connected")), 1.0);
    check_equal(json_number(json_object_get(stats, "abandoned")), 2.0);
    check_equal(json_number(json_object_get(stats, "tickets_resolved")), 1.0);
    json_free(stats);
    free(cdr);
    check_equal(seat_command("agent_poll", 0, "", response), 200);
    check_contains(response, "\"agent_state\":\"idle\"");
}

typedef enum {
    MENU_WAV, MENU_SPEECH, MENU_SPEECH_UNAVAILABLE, MENU_AGENT, MENU_SIP,
    MENU_QUEUE_TIMEOUT, MENU_QUEUE_MISSING
} menu_prompt_t;

static void test_automatic_voice_prompt(menu_prompt_t prompt) {
    const int speech = prompt == MENU_SPEECH || prompt == MENU_SPEECH_UNAVAILABLE;
    const int unattended = prompt == MENU_QUEUE_TIMEOUT || prompt == MENU_QUEUE_MISSING;
    const int handoff = prompt == MENU_AGENT || prompt == MENU_SIP || unattended;
    static const char ccxml[] =
        "<ccxml xmlns='http://www.w3.org/2002/09/ccxml' version='1.0'>"
        "<eventprocessor><transition event='connection.alerting'><accept/></transition>"
        "<transition event='connection.connected'>"
        "<dialogstart src=\"'dialog.vxml#main'\" dialogid='dialog' connectionid='event$.connectionid'/>"
        "</transition><transition event='dialog.exit' cond='event$.values == 2'><disconnect/>"
        "</transition></eventprocessor></ccxml>";
    static const char *const extensions[] = {".toml", ".toml", ".ccxml", ".vxml", ".out", ".out",
                                             ".json", ".jsonl"};
    for (size_t i = 0; i < (handoff ? 8u : 6u); ++i) {
        g_ivr_paths[i] = tt_make_temp_file("ivr-auto", extensions[i]);
        check_not_null(g_ivr_paths[i]);
    }
    char directory[1024], audio[128], asset[80];
    check_equal(fs_path_dirname(g_ivr_paths[3], directory, sizeof(directory)), 0);
    if (!speech) {
        g_prompt_file = tt_make_temp_file("ivr-auto-wav", ".wav");
        check_not_null(g_prompt_file);
        check_equal(fs_path_basename(g_prompt_file, asset, sizeof(asset)), 0);
        check_equal(fs_path_dirname(g_prompt_file, directory, sizeof(directory)), 0);
        size_t wave_size = 0;
        char *wave = tt_read_file(IVR_TEST_MENU_WAV, &wave_size);
        check_not_null(wave);
        const int copied = tt_write_file(g_prompt_file, wave, wave_size);
        free(wave);
        check_equal(copied, 0);
        const int size = fmt(audio, sizeof(audio), "<audio src='{}'/>", asset);
        check_true(size > 0 && (size_t)size < sizeof(audio));
    }
    atomic_store(&g_caller_audio.audible, 0u);
    atomic_store(&g_first_menu_audio, 0u);
    char document[2048];
    const int voice_size = fmt(document, sizeof(document),
        "<vxml xmlns='http://www.w3.org/2001/vxml' version='2.1' datamodel='cmeta'>"
        "<menu id='main'><prompt bargein='false'>{}</prompt>"
        "<choice dtmf='1' next='#done'>Technical support</choice></menu>"
        "<form id='done'><block><exit expr='{}'/></block></form></vxml>",
        speech ? "Welcome. Press one to continue." : audio, prompt == MENU_SIP ? 9 : handoff ? 7 : 2);
    check_true(voice_size > 0 && (size_t)voice_size < sizeof(document));
    check_equal(tt_write_file(g_ivr_paths[2], ccxml, sizeof(ccxml) - 1u), 0);
    check_equal(tt_write_file(g_ivr_paths[3], document, (size_t)voice_size), 0);
    char customer_config[3072] = "";
    if (handoff) {
        static const char customers[] =
            "{\"tenant\":\"room-42\",\"room\":\"room-42\",\"customers\":[{\"id\":\"account-A\","
            "\"name\":\"Avery\",\"tier\":\"Gold\",\"phone\":\"1002\",\"rtc_id\":\"call-42\","
            "\"tickets\":[{\"id\":\"Case-7\",\"title\":\"Delivery\",\"status\":\"Open\"}]}]}";
        check_equal(tt_write_file(g_ivr_paths[6], customers, sizeof(customers) - 1u), 0);
        const int n = fmt(customer_config, sizeof(customer_config),
            "queue_prompt='{}'\ncustomer_file='{}'\ncdr_file='{}'\n"
            "[[ccxml.routes]]\nexit=7\nqueue='support'\nskill='help'\npriority=5\n"
            "[[ccxml.routes]]\nexit=9\nqueue='orders'\nskill='sales'\npriority=10\n",
            asset, g_ivr_paths[6], g_ivr_paths[7]);
        check_true(n > 0 && (size_t)n < sizeof(customer_config));
    }
    char config[8192];
    int config_size = fmt(config, sizeof(config),
        "[server]\nhost='127.0.0.1'\nport=17933\n[control]\ntoken='" IVR_ROOM_TEST_TOKEN "'\n"
        "[auth]\nactive_key_id='" IVR_CALL_TEST_KEY "'\nactive_secret='" IVR_CALL_TEST_SECRET "'\n"
        "[sfu]\nnodes='sfu-whip-1=http://127.0.0.1:17932'\n[sfu_auth]\nkey_id='" TEST_PROMPT_AUTH_KEY "'\n"
        "secret='" TEST_PROMPT_AUTH_SECRET "'\n[ccxml]\nroom_id='room-42'\n"
        "admission_file='{}'\nvoice_dialog_file='{}'\nprompt_worker_tenant='room-42'\n{}"
        "[control_ws]\nbind_host='127.0.0.1'\nbind_port=17934\nuse_tls=true\n"
        "ca_file='" IVR_TEST_CERT_DIR "/ivr-test-ca.pem'\ncert_file='" IVR_TEST_CERT_DIR "/ivr-test-server.pem'\n"
        "key_file='" IVR_TEST_CERT_DIR "/ivr-test-server-key.pem'\n[[control_ws.workers]]\nworker_id='ivr-test-worker'\n"
        "active_certificate_sha256='sha256:0138f2ccfd470717d1eec4c48e93f84429523decfd15bc55ae6195333fd38a7c'\n"
        "generation=1\ntenant_id='room-42'\nroom_scope='room-42'\ncall_scope='call-42'\n",
        g_ivr_paths[2], g_ivr_paths[3], customer_config);
    check_true(config_size > 0 && (size_t)config_size < sizeof(config));
    check_equal(tt_write_file(g_ivr_paths[0], config, (size_t)config_size), 0);
    static const char worker_config[] =
        "[worker]\nworker_id='ivr-test-worker'\nrouter_host='127.0.0.1'\nrouter_port=17934\n"
        "health_port=17935\nmax_sessions=1\nheartbeat_ms=1000\n"
        "tenant_id='room-42'\nroom_scope='room-42'\ncall_scope='call-42'\n"
        "control_ws_use_tls=true\ncontrol_ws_server_name='localhost'\n"
        "control_ws_ca_file='" IVR_TEST_CERT_DIR "/ivr-test-ca.pem'\n"
        "control_ws_cert_file='" IVR_TEST_CERT_DIR "/ivr-test-worker.pem'\n"
        "control_ws_key_file='" IVR_TEST_CERT_DIR "/ivr-test-worker-key.pem'\n";
    check_equal(tt_write_file(g_ivr_paths[1], worker_config, sizeof(worker_config) - 1u), 0);

    kill_child(&g_sfu);
    write_sfu_config(1);
    check_true(spawn_sfu());
    char response[4096];
    int status = 0;
    const char *join = "{\"room_id\":\"room-42\",\"room_type\":\"call\","
        "\"participant\":{\"participant_id\":\"call-42\",\"role\":\"guest\"}}";
    const turbo_media_auth_config_t signing = {
        .issuer = "turbomedia", .active_key_id = IVR_CALL_TEST_KEY, .active_secret = IVR_CALL_TEST_SECRET,
        .max_ttl_seconds = TURBO_MEDIA_AUTH_DEFAULT_MAX_TTL_SECONDS
    };
    const int64_t now = (int64_t)time(NULL);
    turbo_media_auth_claims_t claims = {
        .subject = "browser-42", .audience = "turbomedia-room-control",
        .scope = "room.call.control room.call.speech",
        .room_id = "room-42", .participant_id = "call-42", .issued_at = now, .expires_at = now + 120
    };
    g_ivr_call_token = turbo_media_auth_issue(&signing, &claims);
    check_not_null(g_ivr_call_token);
    start_assigned_room(join);
    if (prompt == MENU_SIP) {
        const char *identified = "{\"room_id\":\"room-42\",\"room_type\":\"call\",\"sip_caller\":\"1002\","
            "\"participant\":{\"participant_id\":\"call-42\",\"role\":\"guest\"}}";
        check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, identified, response, sizeof(response)), 403);
        claims.scope = "room.call.control room.call.sip room.call.speech";
        free(g_ivr_call_token);
        g_ivr_call_token = turbo_media_auth_issue(&signing, &claims);
        check_not_null(g_ivr_call_token);
        check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, join, response, sizeof(response)), 403);
        const int previous = restart_after_admission(identified);
        start_test_prompt_worker(directory, 0);
        check_sip_handoff(&signing, previous);
        return;
    }
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token,
        "{\"room_id\":\"room-42\",\"room_type\":\"call\",\"participant\":{\"participant_id\":\"call-42\",\"role\":\"host\"}}",
        response, sizeof(response)), 403);
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token,
        "{\"room_id\":\"room-42\",\"room_type\":\"call\",\"participant\":{\"participant_id\":\"another-call\"}}",
        response, sizeof(response)), 401);
    const int previous = prompt == MENU_WAV ? restart_after_admission(join) : 0;
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, join, response, sizeof(response)), 200);
    json_value_t *result = ivr_room_response(response);
    const int generation = (int)json_number(json_object_get(json_object_get(result, "participant"), "call_generation"));
    if (previous) {
        check_delayed_hangup(previous, generation);
        const char *current_id = json_get_string(json_object_get(result, "participant"), "interaction_id");
        check_not_null(current_id);
        check_true(strcmp(g_interaction, current_id) != 0);
    }
    remember_interaction(json_object_get(result, "participant"));
    json_free(result);
    check_true(generation > 0);
    check_equal(post_ivr_room_command("issue_call_media_grant", generation, 0, response, sizeof(response)), 503);
    check_contains(response, "CALL_PROMPT_PENDING");
    start_test_prompt_worker(directory, prompt == MENU_SPEECH);
    connect_automatic_prompt_receiver(generation);
    const uint64_t began = monotonic_ms();
    check_equal(post_ivr_room_command("set_participant_session_state", generation, 0, response, sizeof(response)), 200);
    if (prompt == MENU_SPEECH_UNAVAILABLE) {
        await_automatic_call_closure(generation);
        check_equal(atomic_load(&g_caller_audio.frames), (uint64_t)0);
        return;
    }
    check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
    check_contains(response, "\"input_generation\":0");
    check_null(strstr(response, "speech_choices"));
    check_equal(post_ivr_room_command("submit_call_dtmf", generation, 1, response, sizeof(response)), 409);
    check_contains(response, "CALL_INPUT_STALE");
    check_true(wait_whep_frames_greater_than(&g_caller_audio, 20u));
    int input = 0;
    for (int attempt = 0; attempt < 50 && !input; ++attempt) {
        input = menu_input_generation(generation);
        if (!input) proc_sleep(100u);
    }
    check_true(input > 0);
    check_equal(post_ivr_room_command("get_call_input", generation, 0, response, sizeof(response)), 200);
    check_contains(response, "\"speech_choices\":{\"1\":\"technical support\"}");
    /* Allow a small playout tail and packet loss. Silence, a constant tone,
       or 24 kHz samples played at 16 kHz must not pass as this prompt. */
    check_true(wait_whep_frames_greater_than(&g_caller_audio, MENU_EXPECTED_FRAMES * 95u / 100u));
    const uint64_t received = atomic_load(&g_caller_audio.frames);
    const unsigned audible = atomic_load(&g_caller_audio.audible);
    fprintf(stderr, "Menu %s first WHEP frame after %llu ms, %llu frames, %u audible\n",
            speech ? "Linnet" : "WAV", (unsigned long long)(atomic_load(&g_first_menu_audio) - began),
            (unsigned long long)received, audible);
    check_less_equal(received, (uint64_t)MENU_EXPECTED_FRAMES);
    check_greater(audible, MENU_EXPECTED_FRAMES / 3u);
    check_less(audible, MENU_EXPECTED_FRAMES * 3u / 4u);
    check_equal(ivr_whep_transport_frames_rejected(g_dialog_whep), (uint64_t)0);
    if (prompt == MENU_QUEUE_MISSING) check_equal(tt_remove_file(g_prompt_file), 0);
    status = post_ivr_room_command("submit_call_dtmf", generation, input, response, sizeof(response));
    if (handoff) {
        check_equal(status, 200);
        check_null(strstr(response, "speech_choices"));
        check_contains(response, "\"agent_state\":\"draining\"");
        check_contains(response, "\"queue_audio\":true");
        if (!unattended) {
            check_agent_handoff(&signing, generation);
            return;
        }
        sign_agent(&signing, "room.call.agent room.skill.help");
        if (prompt == MENU_QUEUE_TIMEOUT) {
            sign_in("idle", response);
            /* Let the customer heartbeat expire without renewing it by polling. */
            proc_sleep(15000u);
            check_greater(atomic_load(&g_caller_audio.audible), audible + MENU_EXPECTED_FRAMES);
        }
        await_automatic_call_closure(generation);
        if (prompt == MENU_QUEUE_TIMEOUT) {
            check_equal(seat_command("agent_poll", 0, "", response), 409);
            check_contains(response, "AGENT_SHIFT_STALE");
        }
        sign_in("idle", response);
        check_equal(seat_command("agent_poll", 0, "", response), 200);
        check_contains(response, "\"agent_state\":\"idle\"");
        size_t size;
        char *cdr = tt_read_file(g_ivr_paths[7], &size);
        check_not_null(cdr);
        json_value_t *record = json_parse(cdr, size);
        check_not_null(record);
        check_equal(json_get_string(record, "outcome"), prompt == MENU_QUEUE_TIMEOUT ? "timeout" : "failed");
        json_free(record);
        free(cdr);
        return;
    }
    check(status == 200 || (status == 503 && strstr(response, "CALL_MEDIA_CLOSE_PENDING")),
          "DTMF exit returned %d (%s)", status, response);
    await_automatic_call_closure(generation);
    if (speech) return;

    /* The sole Worker slot can serve the next generation. A missing asset
       returns a failed play outcome to VoiceXML and ends the call. */
    check_equal(tt_remove_file(g_prompt_file), 0);
    check_equal(post_ivr_room("/api/v1/join", g_ivr_call_token, join, response, sizeof(response)), 200);
    result = ivr_room_response(response);
    const int second = (int)json_number(json_object_get(json_object_get(result, "participant"), "call_generation"));
    remember_interaction(json_object_get(result, "participant"));
    json_free(result);
    check_greater(second, generation);
    const uint64_t frames = atomic_load(&g_caller_audio.frames);
    connect_automatic_prompt_receiver(second);
    check_equal(post_ivr_room_command("set_participant_session_state", second, 0, response, sizeof(response)), 200);
    await_automatic_call_closure(second);
    check_equal(atomic_load(&g_caller_audio.frames), frames);
}
#endif

spec("test_ivr_whip_transport") {
  before_each() { setUp(); }
  after_each() { tearDown(); }

#ifdef TEST_AUTOMATIC_IVR_PROMPT
  it("retires looping audio when the queued customer stops polling") { test_automatic_voice_prompt(MENU_QUEUE_TIMEOUT); };
  it("ends an unattended call if the local queue WAV disappears") { test_automatic_voice_prompt(MENU_QUEUE_MISSING); };
  it("hands VoiceXML to a signed seat and carries isolated audio in both directions") { test_automatic_voice_prompt(MENU_AGENT); };
  it("routes an inbound SIP dialog through VoiceXML to a seat and releases it on BYE") { test_automatic_voice_prompt(MENU_SIP); };
#endif

  it("test_whip_publish_connect_and_send_audio") { test_whip_publish_connect_and_send_audio(); };
  it("test_create_copies_config_and_null_token") { test_create_copies_config_and_null_token(); };
  it("test_whep_subscribe_connect_and_stop") { test_whep_subscribe_connect_and_stop(); };
  it("test_sfu_restart_reconnects_same_call_and_resumes_rtp") { test_sfu_restart_reconnects_same_call_and_resumes_rtp(); };
  it("test_owned_dialog_detach_preserves_other_media") { test_owned_dialog_detach_preserves_other_media(); };
  it("publishes a prompt under a scoped identity in a call-bound room") { test_prompt_publisher_in_managed_room(); };
#ifdef TEST_AUTOMATIC_IVR_PROMPT
  it("plays a 24 kHz LinnetTTS WAV through RoomService and Worker at 16 kHz") { test_automatic_voice_prompt(MENU_WAV); };
  it("closes a text menu without audio on a WAV-only publisher") { test_automatic_voice_prompt(MENU_SPEECH_UNAVAILABLE); };
#ifdef IVR_WITH_LINNET
  it("streams English VoiceXML text through LinnetTTS, WHIP and WHEP") { test_automatic_voice_prompt(MENU_SPEECH); };
#endif
#endif
}
