/**
 * @file turbo_peer_connection.c
 * @brief High-level WebRTC Peer Connection Implementation
 */

#include "turbo_peer_connection.h"
#include "salts_ice_owner.h"
#include "turbo_media_engine_internal.h"
#include "turbo_rtp.h"
#include "turbo_sdp.h"
#include "ice/salts_ice.h"
#include "core/tlog.h"
#include <core/platform.h>
#include <threads/threads.h>
#include <core/tstr.h>
#include <errno.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TURBO_TRANSPORT_CC_URI "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"
#define TURBO_STUN_SCHEME "stun:"
#define TURBO_TURN_SCHEME "turn:"
#define TURBO_ICE_SDPFRAG_MAX_LENGTH 65536u
#define TURBO_ICE_DEFAULT_GATHER_WAIT_MS 10u
#define TURBO_DC_MAX_MESSAGE_SIZE (24 * 1024)

struct turbo_peer_connection_s {
    turbo_peer_config_t config;

    turbo_peer_callbacks_t callbacks;
    
    turbo_ice_owner_t *ice_owner;
    sync_thread_t ice_worker;
    sync_mutex_t ice_mutex;
    sync_cond_t ice_cond;
    int ice_sync_initialized;
    int ice_worker_started;
    int ice_stop_requested;
    int ice_gather_requested;
    int ice_checks_requested;
    uint32_t ice_gathering_timeout_ms;
    turbo_dc_context_t *dc_ctx;
    turbo_dc_peer_t *dc_peer;
    turbo_media_context_t *media_ctx;
    
    atomic_int state;
    
    /* Local credentials */
    turbo_ice_credentials_t local_ice;
    
    /* Remote info */
    tstr remote_ufrag;
    tstr remote_pwd;
    sdp_session_t remote_sdp;
    int have_remote_sdp;
    
    /* Internal */
    atomic_int ice_connected;
    atomic_int dtls_connected;
    atomic_int dtls_connect_pending;
    int gathering_start_pending;
    atomic_int checks_start_pending;
    int remote_ice_ready_for_checks;
    int have_dtls_role;
    int local_ice_restart_pending;
    atomic_int negotiation_terminal;
    atomic_int destroying;
};

static int copy_ice_server_url(char *destination, size_t destination_size,
                               const char *source, const char *scheme) {
    size_t length;

    if (!destination || destination_size == 0 || !source || !scheme ||
        strncmp(source, scheme, strlen(scheme)) != 0) {
        return -1;
    }
    length = strlen(source);
    if (length == 0 || length >= destination_size) {
        return -1;
    }
    memcpy(destination, source, length + 1);
    return 0;
}

static int configure_turn_server(ice_server_t *destination, const char *source) {
    const char *username;
    const char *username_end;
    const char *password;
    const char *password_end;
    const char *host;
    size_t username_length;
    size_t password_length;
    int written;

    if (!destination || !source ||
        strncmp(source, TURBO_TURN_SCHEME, strlen(TURBO_TURN_SCHEME)) != 0) {
        return -1;
    }

    username = source + strlen(TURBO_TURN_SCHEME);
    username_end = strchr(username, ':');
    if (!username_end || username_end == username) {
        return -1;
    }
    password = username_end + 1;
    password_end = strchr(password, '@');
    if (!password_end || password_end == password || password_end[1] == '\0') {
        return -1;
    }
    host = password_end + 1;
    username_length = (size_t)(username_end - username);
    password_length = (size_t)(password_end - password);
    if (username_length >= sizeof(destination->username) ||
        password_length >= sizeof(destination->credential)) {
        return -1;
    }

    written = snprintf(destination->url, sizeof(destination->url),
                       "%s%s", TURBO_TURN_SCHEME, host);
    if (written < 0 || (size_t)written >= sizeof(destination->url)) {
        return -1;
    }
    memcpy(destination->username, username, username_length);
    destination->username[username_length] = '\0';
    memcpy(destination->credential, password, password_length);
    destination->credential[password_length] = '\0';
    return 0;
}

static int configure_ice_servers(const turbo_peer_config_t *source,
                                 ice_config_t *destination) {
    int i;

    if (!source || !destination ||
        source->stun_server_count < 0 ||
        source->stun_server_count > ICE_MAX_STUN_SERVERS ||
        source->turn_server_count < 0 ||
        source->turn_server_count > ICE_MAX_TURN_SERVERS ||
        (source->stun_server_count > 0 && !source->stun_servers) ||
        (source->turn_server_count > 0 && !source->turn_servers)) {
        return -1;
    }

    for (i = 0; i < source->stun_server_count; ++i) {
        if (copy_ice_server_url(destination->stun_servers[i].url,
                                sizeof(destination->stun_servers[i].url),
                                source->stun_servers[i],
                                TURBO_STUN_SCHEME) != 0) {
            return -1;
        }
        destination->stun_server_count++;
    }
    for (i = 0; i < source->turn_server_count; ++i) {
        if (configure_turn_server(&destination->turn_servers[i],
                                  source->turn_servers[i]) != 0) {
            return -1;
        }
        destination->turn_server_count++;
    }
    return 0;
}

static int refresh_local_ice_credentials(turbo_peer_connection_t *pc) {
    return turbo_ice_owner_get_local_credentials(pc->ice_owner,
        pc->local_ice.ufrag, sizeof(pc->local_ice.ufrag),
        pc->local_ice.pwd, sizeof(pc->local_ice.pwd));
}

/* ============================================================================
 * Internal Callbacks
 * ============================================================================ */

static void on_ice_candidate(salts_ice_agent_t *agent, const ice_candidate_t *candidate, void *user_data) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)user_data;
    (void)agent;

    if (!pc || pc->destroying || atomic_load(&pc->negotiation_terminal)) {
        return;
    }

    if (pc->callbacks.on_ice_candidate) {
        char sdp_line[512];
        ice_candidate_to_sdp(candidate, sdp_line, sizeof(sdp_line));
        turbo_media_callback_scope_t scope;
        turbo_media_callback_enter(&scope, pc->media_ctx, pc);
        pc->callbacks.on_ice_candidate(pc, sdp_line, pc->config.user_data);
        turbo_media_callback_leave(&scope);
    }
}

static void notify_state_change(turbo_peer_connection_t *pc, turbo_peer_state_t state) {
    if (!pc || atomic_load(&pc->destroying) ||
        (atomic_load(&pc->negotiation_terminal) && state != TURBO_PEER_STATE_FAILED)) {
        return;
    }

    if ((turbo_peer_state_t)atomic_exchange(&pc->state, (int)state) == state) {
        return;
    }
    if (pc->callbacks.on_state_change) {
        turbo_media_callback_scope_t scope;
        turbo_media_callback_enter(&scope, pc->media_ctx, pc);
        pc->callbacks.on_state_change(pc, state, pc->config.user_data);
        turbo_media_callback_leave(&scope);
    }
}

static void ice_worker_main(void *arg) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)arg;
    if (!pc) return;
    for (;;) {
        int gather;
        int checks;
        int rc;
        sync_mutex_lock(&pc->ice_mutex);
        while (!pc->ice_stop_requested && !pc->ice_gather_requested &&
               !pc->ice_checks_requested) {
            sync_cond_wait(&pc->ice_cond, &pc->ice_mutex);
        }
        if (pc->ice_stop_requested) {
            sync_mutex_unlock(&pc->ice_mutex);
            break;
        }
        gather = pc->ice_gather_requested;
        checks = pc->ice_checks_requested;
        pc->ice_gather_requested = 0;
        pc->ice_checks_requested = 0;
        sync_mutex_unlock(&pc->ice_mutex);
        if (gather) {
            rc = turbo_ice_owner_gather_candidates(pc->ice_owner);
            sync_mutex_lock(&pc->ice_mutex);
            pc->gathering_start_pending = 0;
            sync_cond_broadcast(&pc->ice_cond);
            sync_mutex_unlock(&pc->ice_mutex);
            if (rc != 0 && !pc->destroying)
                notify_state_change(pc, TURBO_PEER_STATE_FAILED);
        }
        if (checks) {
            rc = turbo_ice_owner_start_checks(pc->ice_owner);
            atomic_store(&pc->checks_start_pending, 0);
            if (rc != 0 && !atomic_load(&pc->destroying) &&
                (turbo_peer_state_t)atomic_load(&pc->state) != TURBO_PEER_STATE_CLOSED)
                notify_state_change(pc, TURBO_PEER_STATE_FAILED);
        }
    }
}

static int wait_for_local_ice_gathering(turbo_peer_connection_t *pc) {
    uint64_t deadline_ms;
    int complete;

    if (!pc || !pc->ice_sync_initialized || !pc->ice_owner ||
        pc->ice_gathering_timeout_ms == 0u) {
        return -1;
    }
    deadline_ms = monotonic_ms() + pc->ice_gathering_timeout_ms;
    sync_mutex_lock(&pc->ice_mutex);
    while (pc->gathering_start_pending && !pc->ice_stop_requested) {
        uint64_t now_ms = monotonic_ms();
        uint64_t remaining_ms;
        if (now_ms >= deadline_ms) {
            break;
        }
        remaining_ms = deadline_ms - now_ms;
        (void)sync_cond_timedwait(
            &pc->ice_cond, &pc->ice_mutex,
            remaining_ms * UINT64_C(1000000));
    }
    complete = !pc->gathering_start_pending && !pc->ice_stop_requested;
    sync_mutex_unlock(&pc->ice_mutex);
    return complete &&
                   turbo_ice_owner_get_gathering_state(pc->ice_owner) ==
                       ICE_GATHERING_COMPLETE &&
                   turbo_ice_owner_get_local_candidate_count(pc->ice_owner) > 0
               ? 0
               : -1;
}

static int maybe_start_checks(turbo_peer_connection_t *pc) {
    ice_state_t ice_state;

    if (!pc || pc->destroying || atomic_load(&pc->negotiation_terminal) || !pc->ice_owner) {
        return -1;
    }

    if (!pc->remote_ufrag || !pc->remote_ufrag[0] || !pc->remote_ice_ready_for_checks) {
        return 0;
    }

    if (turbo_ice_owner_get_gathering_state(pc->ice_owner) !=
        ICE_GATHERING_COMPLETE) {
        return 0;
    }

    ice_state = turbo_ice_owner_get_state(pc->ice_owner);
    if (atomic_load(&pc->checks_start_pending) ||
        ice_state == ICE_STATE_CONNECTING ||
        ice_state == ICE_STATE_CONNECTED ||
        ice_state == ICE_STATE_COMPLETED) {
        return 0;
    }

    notify_state_change(pc, TURBO_PEER_STATE_CONNECTING);
    sync_mutex_lock(&pc->ice_mutex);
    atomic_store(&pc->checks_start_pending, 1);
    pc->ice_checks_requested = 1;
    sync_cond_broadcast(&pc->ice_cond);
    sync_mutex_unlock(&pc->ice_mutex);
    return 0;
}

static void maybe_start_dtls(turbo_peer_connection_t *pc) {
    if (!pc || atomic_load(&pc->destroying) || atomic_load(&pc->negotiation_terminal) ||
        !pc->dc_peer || !atomic_exchange(&pc->dtls_connect_pending, 0)) {
        return;
    }

    if (turbo_dc_peer_connect(pc->dc_peer) != 0) {
        notify_state_change(pc, TURBO_PEER_STATE_FAILED);
    }
}

static void send_dc_transport(void *transport, const void *data, size_t len) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)transport;
    int rc;

    if (!pc || atomic_load(&pc->destroying) || atomic_load(&pc->negotiation_terminal) || !pc->ice_owner) {
        return;
    }
    rc = turbo_ice_owner_send_async(pc->ice_owner, data, len);
    if (rc == 0 || rc == TURBO_ICE_OWNER_ERR_FULL) {
        return;
    }
    {
        ice_state_t ice_state = turbo_ice_owner_get_state(pc->ice_owner);
        atomic_store(&pc->ice_connected, 0);
        notify_state_change(
            pc, ice_state == ICE_STATE_DISCONNECTED
                    ? TURBO_PEER_STATE_DISCONNECTED
                    : TURBO_PEER_STATE_FAILED);
    }
}

static int send_dc_dtls(void *transport, const void *data, size_t len,
    turbo_dc_transport_send_done_cb done, void *operation) {
    turbo_peer_connection_t *pc = transport;
    if (!pc || atomic_load(&pc->destroying) || atomic_load(&pc->negotiation_terminal) || !pc->ice_owner) return -1;
    return turbo_ice_owner_send_tracked(pc->ice_owner, data, len, done, operation);
}


static void on_ice_state_change(salts_ice_agent_t *agent, ice_state_t old_state,
                                ice_state_t new_state, void *user_data) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)user_data;
    (void)agent; (void)old_state;

    if (!pc || atomic_load(&pc->destroying) || atomic_load(&pc->negotiation_terminal)) {
        return;
    }

    if (new_state == ICE_STATE_CONNECTED || new_state == ICE_STATE_COMPLETED) {
        if (!atomic_exchange(&pc->ice_connected, 1)) {
            /* Bridge ICE and DataChannel if ready */
            if (pc->dc_peer) {
                if (turbo_dc_peer_set_external_transport_async(
                        pc->dc_peer, pc, send_dc_transport, send_dc_dtls) != 0) {
                    atomic_store(&pc->ice_connected, 0);
                    notify_state_change(pc, TURBO_PEER_STATE_FAILED);
                    return;
                }
                if (atomic_load(&pc->dtls_connected)) {
                    notify_state_change(pc, TURBO_PEER_STATE_CONNECTED);
                } else {
                    atomic_store(&pc->dtls_connect_pending, 1);
                }
            }
        }
    } else if (new_state == ICE_STATE_DISCONNECTED) {
        atomic_store(&pc->ice_connected, 0);
        atomic_store(&pc->dtls_connect_pending, 0);
        notify_state_change(pc, TURBO_PEER_STATE_DISCONNECTED);
    } else if (new_state == ICE_STATE_FAILED) {
        atomic_store(&pc->ice_connected, 0);
        atomic_store(&pc->dtls_connect_pending, 0);
        notify_state_change(pc, TURBO_PEER_STATE_FAILED);
    }

}

static void on_ice_data(salts_ice_agent_t *agent, const void *data, size_t len, void *user_data) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)user_data;
    (void)agent;

    if (!pc || pc->destroying || atomic_load(&pc->negotiation_terminal)) {
        return;
    }

    /* ICE supplies datagrams, not a second RTP/RTCP dispatcher.
     * Use the same transport owner and registered media callback as
     * every other DataChannel transport. Callback detachment must
     * also stop/drain PeerConnection media ingress. */
    if (pc->dc_peer)
        turbo_dc_peer_feed_transport_data(pc->dc_peer, data, len);
}

static void on_dc_state(turbo_dc_peer_t *peer, turbo_dc_state_t old_state,
                        turbo_dc_state_t new_state, void *user_data) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)user_data;
    (void)peer; (void)old_state;

    if (!pc || pc->destroying || atomic_load(&pc->negotiation_terminal)) {
        return;
    }

    if (new_state == TURBO_DC_STATE_CONNECTED) {
        atomic_store(&pc->dtls_connected, 1);
        if (pc->media_ctx && turbo_media_activate_receive_tracks(pc->media_ctx) != 0) {
            TLOG_ERROR("PeerConnection SRTP/receive activation failed");
            notify_state_change(pc, TURBO_PEER_STATE_FAILED);
            return;
        }

        notify_state_change(pc, TURBO_PEER_STATE_CONNECTED);
    } else if (new_state == TURBO_DC_STATE_FAILED) {
        atomic_store(&pc->dtls_connected, 0);
        notify_state_change(pc, TURBO_PEER_STATE_FAILED);
    } else if (new_state == TURBO_DC_STATE_CLOSED) {
        atomic_store(&pc->dtls_connected, 0);
        notify_state_change(pc, TURBO_PEER_STATE_DISCONNECTED);
    }

}

static void on_dc_channel(turbo_dc_peer_t *peer, turbo_dc_channel_t *channel, void *user_data) {
    turbo_peer_connection_t *pc = (turbo_peer_connection_t *)user_data;
    (void)peer;

    if (!pc || pc->destroying || atomic_load(&pc->negotiation_terminal)) {
        return;
    }

    if (pc->callbacks.on_datachannel) {
        turbo_media_callback_scope_t scope;
        turbo_media_callback_enter(&scope, pc->media_ctx, pc);
        pc->callbacks.on_datachannel(pc, channel, pc->config.user_data);
        turbo_media_callback_leave(&scope);
    }
}

/* Signaling transactions belong to the external control owner, not to an
 * inline notification or the transport owner that an ICE operation may need.
 * Configuration and observations of published tracks are separate APIs. */
static int peer_control_allowed(const turbo_peer_connection_t *pc) {
    return pc && !pc->destroying &&
        !turbo_dc_peer_is_on_owner(pc->dc_peer) &&
        !turbo_media_callback_contains(pc->media_ctx, pc);
}

static int configure_local_offer_roles(turbo_peer_connection_t *pc) {
    if (turbo_ice_owner_apply_remote_ice(pc->ice_owner, NULL, NULL, 0,
            ICE_ADMISSION_ROLE_CONTROLLING, NULL, 0u, 0, NULL) != 0) return -1;
    if (!pc->have_dtls_role) {
        if (turbo_dc_peer_set_dtls_role(pc->dc_peer, 0) != 0) return -1;
        pc->have_dtls_role = 1;
    }
    return 0;
}

static void retire_remote_negotiation(turbo_peer_connection_t *pc) {
    atomic_store(&pc->negotiation_terminal, 1);
    atomic_store(&pc->ice_connected, 0);
    atomic_store(&pc->dtls_connect_pending, 0);
    turbo_ice_owner_close(pc->ice_owner);
    turbo_dc_peer_close(pc->dc_peer);
    notify_state_change(pc, TURBO_PEER_STATE_FAILED);
}

int turbo_peer_connection_restart_ice(turbo_peer_connection_t *pc) {
    ice_restart_options_t options;

    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !pc->ice_owner ||
        (turbo_peer_state_t)atomic_load(&pc->state) == TURBO_PEER_STATE_CLOSED ||
        atomic_load(&pc->checks_start_pending)) {
        return -1;
    }

    const int prev_ice_connected = atomic_exchange(&pc->ice_connected, 0);
    const int prev_dtls_pending = atomic_exchange(&pc->dtls_connect_pending, 0);
    options = ice_restart_options_default();
    {
        int restart_result = turbo_ice_owner_restart(pc->ice_owner, &options);
        if (restart_result != 0) {
            atomic_store(&pc->ice_connected, prev_ice_connected);
            atomic_store(&pc->dtls_connect_pending, prev_dtls_pending);
            return -1;
        }
    }
    if (refresh_local_ice_credentials(pc) != 0) {
        atomic_store(&pc->ice_connected, 0);
        atomic_store(&pc->dtls_connect_pending, 0);
        notify_state_change(pc, TURBO_PEER_STATE_FAILED);
        return -1;
    }

    pc->remote_ice_ready_for_checks = 0;
    pc->local_ice_restart_pending = 1;
    notify_state_change(pc, TURBO_PEER_STATE_CONNECTING);
    return 0;
}

static sdp_direction_t media_direction_to_sdp(turbo_media_direction_t direction) {
    switch (direction) {
        case TURBO_MEDIA_DIRECTION_SENDONLY:
            return SDP_DIRECTION_SENDONLY;
        case TURBO_MEDIA_DIRECTION_RECVONLY:
            return SDP_DIRECTION_RECVONLY;
        case TURBO_MEDIA_DIRECTION_SENDRECV:
        default:
            return SDP_DIRECTION_SENDRECV;
    }
}

static int peer_ascii_equal_ignore_case(const char *left, const char *right) {
    unsigned char a;
    unsigned char b;

    if (!left || !right) return 0;
    while (*left && *right) {
        a = (unsigned char)*left++;
        b = (unsigned char)*right++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return 0;
    }
    return *left == '\0' && *right == '\0';
}

static int sdp_codec_to_media_codec(
    const sdp_codec_t *codec,
    turbo_rtc_media_track_type_t type,
    turbo_codec_type_t *codec_type
) {
    if (!codec || !codec_type) return -1;
    if (type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
        if (peer_ascii_equal_ignore_case(codec->name, "opus")) {
            *codec_type = TURBO_CODEC_OPUS;
            return 0;
        }
        if (peer_ascii_equal_ignore_case(codec->name, "PCMU")) {
            *codec_type = TURBO_CODEC_PCMU;
            return 0;
        }
        if (peer_ascii_equal_ignore_case(codec->name, "PCMA")) {
            *codec_type = TURBO_CODEC_PCMA;
            return 0;
        }
        return -1;
    }

    if (peer_ascii_equal_ignore_case(codec->name, "VP8")) {
        *codec_type = TURBO_CODEC_VP8;
        return 0;
    }
    if (peer_ascii_equal_ignore_case(codec->name, "VP9")) {
        *codec_type = TURBO_CODEC_VP9;
        return 0;
    }
    if (peer_ascii_equal_ignore_case(codec->name, "H264")) {
        *codec_type = TURBO_CODEC_H264;
        return 0;
    }
    if (peer_ascii_equal_ignore_case(codec->name, "H265") ||
        peer_ascii_equal_ignore_case(codec->name, "HEVC")) {
        *codec_type = TURBO_CODEC_H265;
        return 0;
    }

    return -1;
}

static int fill_remote_track_config(
    const sdp_media_t *media,
    const sdp_codec_t *codec,
    turbo_media_track_config_t *config
) {
    if (!media || !codec || !config) {
        return -1;
    }

    memset(config, 0, sizeof(*config));
    config->type = media->type == SDP_MEDIA_AUDIO
        ? TURBO_RTC_MEDIA_TRACK_AUDIO
        : TURBO_RTC_MEDIA_TRACK_VIDEO;
    config->direction = TURBO_MEDIA_DIRECTION_RECVONLY;
    if (sdp_codec_to_media_codec(codec, config->type, &config->codec) != 0) {
        return -1;
    }

    if (config->type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
        config->audio.sample_rate = codec->clock_rate > 0 ? codec->clock_rate : 48000;
        config->audio.channels = codec->channels > 0 ? codec->channels : 2;
        config->audio.bitrate = 64000;
        config->audio.frame_size_ms = 20;
    } else {
        config->video.width = 1280;
        config->video.height = 720;
        config->video.framerate = 30;
        config->video.bitrate = 1500000;
        config->video.keyframe_interval = 30;
    }
    return 0;
}

static int fill_sdp_codec(turbo_codec_type_t codec_type, sdp_codec_t *codec) {
    if (!codec) {
        return -1;
    }

    memset(codec, 0, sizeof(*codec));
    codec->payload_type = (int)codec_type;
    codec->supports_nack = 1;
    codec->supports_transport_cc = 1;

    switch (codec_type) {
        case TURBO_CODEC_OPUS:
            strcpy(codec->name, "opus");
            codec->clock_rate = 48000;
            codec->channels = 2;
            strcpy(codec->fmtp, "minptime=10;useinbandfec=1");
            return 0;
        case TURBO_CODEC_PCMU:
            strcpy(codec->name, "PCMU");
            codec->clock_rate = 8000;
            codec->channels = 1;
            return 0;
        case TURBO_CODEC_PCMA:
            strcpy(codec->name, "PCMA");
            codec->clock_rate = 8000;
            codec->channels = 1;
            return 0;
        case TURBO_CODEC_VP8:
            strcpy(codec->name, "VP8");
            codec->clock_rate = 90000;
            codec->supports_pli = 1;
            codec->supports_fir = 1;
            codec->supports_remb = 1;
            return 0;
        case TURBO_CODEC_VP9:
            strcpy(codec->name, "VP9");
            codec->clock_rate = 90000;
            codec->supports_pli = 1;
            codec->supports_fir = 1;
            codec->supports_remb = 1;
            return 0;
        case TURBO_CODEC_H264:
            strcpy(codec->name, "H264");
            codec->clock_rate = 90000;
            codec->supports_pli = 1;
            codec->supports_fir = 1;
            codec->supports_remb = 1;
            strcpy(codec->fmtp, "packetization-mode=1;profile-level-id=42e01f;level-asymmetry-allowed=1");
            return 0;
        case TURBO_CODEC_H265:
            strcpy(codec->name, "H265");
            codec->clock_rate = 90000;
            codec->supports_pli = 1;
            codec->supports_fir = 1;
            codec->supports_remb = 1;
            return 0;
        default:
            return -1;
    }
}

static const sdp_codec_t *find_offered_codec(
    const sdp_media_t *media,
    turbo_codec_type_t codec_type
) {
    sdp_codec_t local_codec;

    if (!media || fill_sdp_codec(codec_type, &local_codec) != 0) {
        return NULL;
    }
    for (int i = 0; i < media->codec_count; ++i) {
        if (peer_ascii_equal_ignore_case(
                media->codecs[i].name, local_codec.name)) {
            return &media->codecs[i];
        }
    }
    return NULL;
}

static const sdp_codec_t *find_first_supported_codec(
    const sdp_media_t *media,
    turbo_rtc_media_track_type_t type
) {
    turbo_codec_type_t codec_type;

    if (!media) return NULL;
    for (int i = 0; i < media->codec_count; ++i) {
        if (sdp_codec_to_media_codec(
                &media->codecs[i], type, &codec_type) == 0) {
            return &media->codecs[i];
        }
    }
    return NULL;
}

static int sdp_media_transport_cc_ext_id(const sdp_media_t *media) {
    if (!media) {
        return 0;
    }

    for (int i = 0; i < media->extension_count; i++) {
        const sdp_extension_t *ext = &media->extensions[i];
        if (ext->id >= 1 && ext->id <= 14 && strstr(ext->uri, "transport-wide-cc")) {
            return ext->id;
        }
    }

    return 0;
}

static void add_common_media_security(turbo_peer_connection_t *pc, sdp_media_t *media,
                                      sdp_setup_role_t setup_role) {
    char hash[16];
    char fp[128];

    if (!pc || !media) {
        return;
    }

    sdp_media_set_ice(media, pc->local_ice.ufrag, pc->local_ice.pwd);
    media->setup = setup_role;

    if (turbo_dc_context_get_local_fingerprint(pc->dc_ctx, hash, sizeof(hash), fp, sizeof(fp)) == 0) {
        sdp_media_set_fingerprint(media, hash, fp);
    }
}

static int add_local_candidates_to_media(turbo_peer_connection_t *pc, sdp_media_t *media) {
    int count = turbo_ice_owner_get_local_candidate_count(pc->ice_owner);
    if (count < 0 || count > SDP_MAX_CANDIDATES) return -1;
    for (int i = 0; i < count; ++i) {
        ice_candidate_t candidate;
        char line[SDP_CANDIDATE_CAPACITY];
        if (turbo_ice_owner_get_local_candidate(pc->ice_owner, i, &candidate) != 0)
            return -1;
        int length = ice_candidate_to_sdp(&candidate, line, sizeof(line));
        if (length <= 0 || (size_t)length >= sizeof(line) ||
            sdp_media_add_candidate(media, line) != 0) return -1;
    }
    return 0;
}

static sdp_direction_t negotiate_answer_direction(turbo_media_direction_t local_direction,
                                                  sdp_direction_t remote_direction) {
    int local_can_send = (local_direction & TURBO_MEDIA_DIRECTION_SENDONLY) != 0;
    int local_can_recv = (local_direction & TURBO_MEDIA_DIRECTION_RECVONLY) != 0;
    int remote_can_send = (remote_direction == SDP_DIRECTION_SENDRECV ||
                           remote_direction == SDP_DIRECTION_SENDONLY);
    int remote_can_recv = (remote_direction == SDP_DIRECTION_SENDRECV ||
                           remote_direction == SDP_DIRECTION_RECVONLY);
    int answer_can_send = local_can_send && remote_can_recv;
    int answer_can_recv = local_can_recv && remote_can_send;

    if (answer_can_send && answer_can_recv) {
        return SDP_DIRECTION_SENDRECV;
    }
    if (answer_can_send) {
        return SDP_DIRECTION_SENDONLY;
    }
    if (answer_can_recv) {
        return SDP_DIRECTION_RECVONLY;
    }
    return SDP_DIRECTION_INACTIVE;
}

static int sdp_direction_can_send(sdp_direction_t direction) {
    return direction == SDP_DIRECTION_SENDRECV || direction == SDP_DIRECTION_SENDONLY;
}

static int sdp_direction_can_recv(sdp_direction_t direction) {
    return direction == SDP_DIRECTION_SENDRECV || direction == SDP_DIRECTION_RECVONLY;
}

static int track_is_claimed(turbo_media_track_t *track,
                            turbo_media_track_t *const *claimed_tracks,
                            int claimed_track_count) {
    for (int i = 0; i < claimed_track_count; ++i) {
        if (claimed_tracks[i] == track) {
            return 1;
        }
    }
    return 0;
}

static turbo_media_track_t *find_track_for_remote_media(
    turbo_media_context_t *ctx,
    const sdp_media_t *remote_media,
    turbo_media_track_t *const *claimed_tracks,
    int claimed_track_count,
    const sdp_codec_t **negotiated_codec_out) {
    int count = turbo_media_get_track_count(ctx);
    turbo_rtc_media_track_type_t type;
    int need_send;
    int need_recv;

    if (negotiated_codec_out) {
        *negotiated_codec_out = NULL;
    }
    if (!ctx || !remote_media) {
        return NULL;
    }
    if (remote_media->type == SDP_MEDIA_AUDIO) {
        type = TURBO_RTC_MEDIA_TRACK_AUDIO;
    } else if (remote_media->type == SDP_MEDIA_VIDEO) {
        type = TURBO_RTC_MEDIA_TRACK_VIDEO;
    } else {
        return NULL;
    }

    need_send = sdp_direction_can_recv(remote_media->direction);
    need_recv = sdp_direction_can_send(remote_media->direction);

    if (!need_send && !need_recv) {
        return NULL;
    }

    for (int i = 0; i < count; i++) {
        turbo_media_track_t *track = turbo_media_get_track(ctx, i);
        turbo_media_direction_t direction;

        const sdp_codec_t *negotiated_codec;

        if (!track || turbo_media_track_get_type(track) != type ||
            track_is_claimed(track, claimed_tracks, claimed_track_count)) {
            continue;
        }

        direction = turbo_media_track_get_direction(track);
        if (need_send && !(direction & TURBO_MEDIA_DIRECTION_SENDONLY)) {
            continue;
        }
        if (need_recv && !(direction & TURBO_MEDIA_DIRECTION_RECVONLY)) {
            continue;
        }

        negotiated_codec = find_offered_codec(
            remote_media, turbo_media_track_get_codec(track));
        if (!negotiated_codec) {
            continue;
        }
        if (negotiated_codec_out) {
            *negotiated_codec_out = negotiated_codec;
        }
        return track;
    }

    return NULL;
}

static const sdp_media_t *find_media_by_mid(const sdp_session_t *sdp,
                                            const char *mid) {
    if (!sdp || !mid || !mid[0]) {
        return NULL;
    }
    for (int i = 0; i < sdp->media_count; ++i) {
        if (strcmp(sdp->media[i].mid, mid) == 0) {
            return &sdp->media[i];
        }
    }
    return NULL;
}

static int media_is_in_bundle(const sdp_session_t *sdp,
                              const sdp_media_t *media) {
    if (!sdp || !media || !media->mid[0]) {
        return 0;
    }
    for (int i = 0; i < sdp->bundle_count; ++i) {
        if (strcmp(sdp->bundle_mids[i], media->mid) == 0) {
            return 1;
        }
    }
    return 0;
}

static const sdp_media_t *select_remote_transport_media(
    const sdp_session_t *sdp) {
    const sdp_media_t *first_active = NULL;
    const sdp_media_t *bundle_tag = NULL;
    int active_count = 0;

    if (!sdp) {
        return NULL;
    }

    for (int i = 0; i < sdp->media_count; ++i) {
        const sdp_media_t *media = &sdp->media[i];
        if (media->port == 0) {
            continue;
        }
        if (!first_active) {
            first_active = media;
        }
        ++active_count;
    }
    if (active_count == 0) {
        return NULL;
    }
    if (sdp->bundle_count == 0) {
        return active_count == 1 ? first_active : NULL;
    }

    bundle_tag = find_media_by_mid(sdp, sdp->bundle_mids[0]);
    if (!bundle_tag || bundle_tag->port == 0) {
        return NULL;
    }
    for (int i = 0; i < sdp->media_count; ++i) {
        const sdp_media_t *media = &sdp->media[i];
        if (media->port != 0 && !media_is_in_bundle(sdp, media)) {
            return NULL;
        }
    }
    return bundle_tag;
}

static sdp_media_t *add_track_media_section(turbo_peer_connection_t *pc, sdp_session_t *sdp,
                                            turbo_media_track_t *track, const char *mid,
                                            sdp_direction_t direction,
                                            sdp_setup_role_t setup_role,
                                            const sdp_codec_t *negotiated_codec) {
    sdp_codec_t codec;
    sdp_media_t *media;
    turbo_rtc_media_track_type_t track_type;
    turbo_codec_type_t codec_type;
    uint32_t ssrc;

    if (!pc || !sdp || !track) {
        return NULL;
    }

    track_type = turbo_media_track_get_type(track);
    codec_type = turbo_media_track_get_codec(track);
    if (negotiated_codec) {
        codec = *negotiated_codec;
    } else {
        if (fill_sdp_codec(codec_type, &codec) != 0) {
            return NULL;
        }
    }

    media = (track_type == TURBO_RTC_MEDIA_TRACK_AUDIO)
        ? sdp_add_audio(sdp, mid, direction)
        : sdp_add_video(sdp, mid, direction);
    if (!media) {
        return NULL;
    }

    add_common_media_security(pc, media, setup_role);
    if (add_local_candidates_to_media(pc, media) != 0) return NULL;
    if (turbo_media_track_get_transport_cc_ext_id(track) > 0) {
        sdp_media_add_extension(media, turbo_media_track_get_transport_cc_ext_id(track),
                                TURBO_TRANSPORT_CC_URI);
    }
    sdp_media_add_codec(media, &codec);

    ssrc = turbo_media_track_get_ssrc(track);
    if (ssrc != 0) {
        sdp_media_add_ssrc(media, ssrc, turbo_media_get_cname(pc->media_ctx),
                           track_type == TURBO_RTC_MEDIA_TRACK_AUDIO ? "audio" : "video");
    }

    return media;
}

static sdp_media_t *add_rejected_media_section(
    sdp_session_t *sdp,
    const sdp_media_t *remote_media,
    const char *mid
) {
    sdp_media_t *media;

    if (!sdp || !remote_media || !mid) return NULL;
    if (remote_media->type == SDP_MEDIA_AUDIO) {
        media = sdp_add_audio(sdp, mid, SDP_DIRECTION_INACTIVE);
    } else if (remote_media->type == SDP_MEDIA_VIDEO) {
        media = sdp_add_video(sdp, mid, SDP_DIRECTION_INACTIVE);
    } else if (remote_media->type == SDP_MEDIA_APPLICATION) {
        media = sdp_add_datachannel(
            sdp, mid, remote_media->sctp_port > 0
                          ? remote_media->sctp_port
                          : 5000);
    } else {
        return NULL;
    }
    if (!media) return NULL;

    media->port = 0;
    media->direction = SDP_DIRECTION_INACTIVE;
    media->setup = SDP_ROLE_PASSIVE;
    if (remote_media->protocol[0]) {
        strncpy(media->protocol, remote_media->protocol,
                sizeof(media->protocol) - 1);
    }
    for (int i = 0; i < remote_media->codec_count; ++i) {
        if (sdp_media_add_codec(media, &remote_media->codecs[i]) != 0) {
            return NULL;
        }
    }
    return media;
}


/* ============================================================================
 * Public API
 * ============================================================================ */

turbo_peer_connection_t *turbo_peer_connection_create(
    const turbo_peer_config_t *config,
    const turbo_peer_callbacks_t *callbacks
) {

    turbo_peer_connection_t *pc = calloc(1, sizeof(turbo_peer_connection_t));
    if (!pc) return NULL;
    atomic_init(&pc->state, (int)TURBO_PEER_STATE_NEW);
    atomic_init(&pc->ice_connected, 0);
    atomic_init(&pc->dtls_connected, 0);
    atomic_init(&pc->dtls_connect_pending, 0);
    atomic_init(&pc->checks_start_pending, 0);
    atomic_init(&pc->negotiation_terminal, 0);
    atomic_init(&pc->destroying, 0);
    
    if (config) pc->config = *config;

    if (callbacks) pc->callbacks = *callbacks;
    
    /* 1. Create ICE Agent */
    ice_config_t ice_cfg = ice_default_config();
    /* ice_cfg.loop is no longer needed in config */
    ice_cfg.is_controlling = 1; /* Default, will update based on role */
    ice_cfg.allow_loopback = pc->config.allow_loopback ? 1 : 0;
    pc->ice_gathering_timeout_ms =
        ice_cfg.gathering_timeout_ms > 0
            ? (uint32_t)ice_cfg.gathering_timeout_ms
            : TURBO_ICE_DEFAULT_GATHER_WAIT_MS;


    
    if (configure_ice_servers(&pc->config, &ice_cfg) != 0) {
        free(pc);
        return NULL;
    }
    
    sync_mutex_init(&pc->ice_mutex);
    sync_cond_init(&pc->ice_cond);
    pc->ice_sync_initialized = 1;

    ice_callbacks_t ice_cb = {
        .on_state_change = on_ice_state_change,
        .on_candidate = on_ice_candidate,
        .on_data = on_ice_data,
        .user_data = pc
    };

    pc->ice_owner = turbo_ice_owner_create(&ice_cfg, &ice_cb);
    if (!pc->ice_owner) {
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
    
    if (refresh_local_ice_credentials(pc) != 0) {
        turbo_ice_owner_destroy(pc->ice_owner);
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
                                    
    /* 2. Create DataChannel Context */
    turbo_dc_config_t dc_cfg = {
        .transport = TURBO_DC_TRANSPORT_ICE, 
        .is_server = 0, /* Will be updated */
        .disable_sctp = pc->config.disable_datachannel ? 1 : 0
    };
    pc->dc_ctx = turbo_dc_context_create(&dc_cfg);
    if (!pc->dc_ctx) {
        turbo_ice_owner_destroy(pc->ice_owner);
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
    
    /* 3. Create DataChannel Peer */
    pc->dc_peer = turbo_dc_peer_create(pc->dc_ctx, NULL, 0, pc);
    if (!pc->dc_peer) {
        turbo_dc_context_destroy(pc->dc_ctx);
        turbo_ice_owner_destroy(pc->ice_owner);
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
    
    turbo_dc_peer_on_state(pc->dc_peer, on_dc_state);
    turbo_dc_peer_on_channel(pc->dc_peer, on_dc_channel);
    
    /* 4. Create Media Context */
    pc->media_ctx = turbo_media_create(pc->dc_peer, pc);
    if (!pc->media_ctx) {
        turbo_dc_peer_destroy(pc->dc_peer);
        turbo_dc_context_destroy(pc->dc_ctx);
        turbo_ice_owner_destroy(pc->ice_owner);
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
    
    turbo_media_bind_ice_owner(pc->media_ctx, pc->ice_owner);

    /* Start gathering candidates immediately */
    if (sync_thread_create(&pc->ice_worker, ice_worker_main, pc) != 0) {
        turbo_media_destroy(pc->media_ctx);
        turbo_dc_peer_destroy(pc->dc_peer);
        turbo_dc_context_destroy(pc->dc_ctx);
        turbo_ice_owner_destroy(pc->ice_owner);
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        free(pc);
        return NULL;
    }
    pc->ice_worker_started = 1;
    pc->gathering_start_pending = 1;
    sync_mutex_lock(&pc->ice_mutex);
    pc->ice_gather_requested = 1;
    sync_cond_broadcast(&pc->ice_cond);
    sync_mutex_unlock(&pc->ice_mutex);
    
    return pc;
}

int turbo_peer_connection_destroy(turbo_peer_connection_t *pc) {
    if (!pc) return 0;
    if (pc->destroying || turbo_dc_peer_is_on_owner(pc->dc_peer) ||
        turbo_media_callback_contains(NULL, pc))
        return -1;

    /* Acquire the media retirement transaction before changing the peer
     * state or revoking callbacks. A STOPPED callback cannot destroy its
     * enclosing PeerConnection while another media retirement owns it. */
    if (pc->media_ctx && turbo_media_begin_destroy(pc->media_ctx) != 0)
        return -1;

    atomic_store(&pc->destroying, 1);

    /* Stop ICE command production, interrupt any outstanding gather/check,
     * then drain the ICE owner (including callbacks already entered and
     * accepted tracked sends). Keep Media and DataChannel alive until that
     * producer has joined. The ICE allocation stays alive for their queries. */
    if (pc->ice_owner) {
        sync_mutex_lock(&pc->ice_mutex);
        pc->ice_stop_requested = 1;
        sync_cond_broadcast(&pc->ice_cond);
        sync_mutex_unlock(&pc->ice_mutex);
        turbo_ice_owner_close(pc->ice_owner);
        if (pc->ice_worker_started) {
            sync_thread_join(&pc->ice_worker);
            sync_thread_destroy(&pc->ice_worker);
            pc->ice_worker_started = 0;
        }
        turbo_ice_owner_stop(pc->ice_owner);
    }

    /* Revoke and drain the DataChannel owner state/channel callbacks before
     * destroying the media context they borrow. */
    if (pc->dc_peer) {
        turbo_dc_peer_on_state(pc->dc_peer, NULL);
        turbo_dc_peer_on_channel(pc->dc_peer, NULL);
        turbo_dc_peer_on_error(pc->dc_peer, NULL);
    }
    atomic_store(&pc->state, (int)TURBO_PEER_STATE_CLOSED);
    if (pc->media_ctx) {
        turbo_media_finish_destroy(pc->media_ctx);
        pc->media_ctx = NULL;
    }

    if (pc->dc_peer) {
        turbo_dc_peer_set_external_transport(pc->dc_peer, NULL, NULL);
        turbo_dc_peer_destroy(pc->dc_peer);
        pc->dc_peer = NULL;
    }
    
    if (pc->ice_owner) {
        turbo_ice_owner_destroy(pc->ice_owner);
        pc->ice_owner = NULL;
    }
    if (pc->dc_ctx) {
        turbo_dc_context_destroy(pc->dc_ctx);
    }
    if (pc->ice_sync_initialized) {
        sync_cond_destroy(&pc->ice_cond);
        sync_mutex_destroy(&pc->ice_mutex);
        pc->ice_sync_initialized = 0;
    }
    
    tstr_free(pc->remote_ufrag);
    tstr_free(pc->remote_pwd);
    
    free(pc);
    return 0;
}

turbo_media_track_t *turbo_peer_connection_add_track(
    turbo_peer_connection_t *pc,
    turbo_rtc_media_track_type_t type,
    turbo_media_direction_t direction
) {
    turbo_media_track_config_t config = {
        .type = type,
        .direction = direction,
        /* Defaults */
        .codec = (type == TURBO_RTC_MEDIA_TRACK_AUDIO) ? TURBO_CODEC_OPUS : TURBO_CODEC_VP8
    };
    
    /* Set sensible defaults */
    if (type == TURBO_RTC_MEDIA_TRACK_AUDIO) {
        config.audio.sample_rate = 48000;
        config.audio.channels = 2;
        config.audio.bitrate = 64000;
        config.audio.frame_size_ms = 20;
    } else {
        config.video.width = 1280;
        config.video.height = 720;
        config.video.framerate = 30;
        config.video.bitrate = 1500000;
    }

    return turbo_peer_connection_add_track_ex(pc, &config);
}

turbo_media_track_t *turbo_peer_connection_add_track_ex(
    turbo_peer_connection_t *pc,
    const turbo_media_track_config_t *config
) {
    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !pc->media_ctx || !config) return NULL;
    return turbo_media_add_track(pc->media_ctx, config);
}

turbo_dc_channel_t *turbo_peer_connection_create_datachannel(
    turbo_peer_connection_t *pc,
    const char *label,
    const turbo_dc_channel_config_t *config
) {
    if (!pc || atomic_load(&pc->negotiation_terminal) || !pc->dc_peer) return NULL;
    return turbo_dc_channel_create(pc->dc_peer, label, config);
}

int turbo_peer_connection_create_offer(
    turbo_peer_connection_t *pc,
    char *sdp_out,
    size_t max_len
) {
    sdp_session_t sdp;
    char mid[16];
    int media_mid = 0;

    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !sdp_out || max_len == 0) return -1;
    if (configure_local_offer_roles(pc) != 0) return -1;
    if (wait_for_local_ice_gathering(pc) != 0) return -1;
    maybe_start_checks(pc);

    sdp_session_init(&sdp);

    if (pc->media_ctx) {
        int track_count = turbo_media_get_track_count(pc->media_ctx);
        if (track_count < 0) return -1;

        for (int i = 0; i < track_count; i++) {
            turbo_media_track_t *track = turbo_media_get_track(pc->media_ctx, i);
            if (!track) {
                continue;
            }

            snprintf(mid, sizeof(mid), "%d", media_mid++);
            if (turbo_media_track_get_transport_cc_ext_id(track) == 0) {
                turbo_media_track_set_transport_cc_ext_id(track, RTP_EXT_TRANSPORT_CC);
            }
            if (!add_track_media_section(pc, &sdp, track, mid,
                    media_direction_to_sdp(turbo_media_track_get_direction(track)),
                    SDP_ROLE_ACTPASS, NULL)) return -1;
        }
    }

    if (!pc->config.disable_datachannel) {
        sdp_media_t *m;

        snprintf(mid, sizeof(mid), "%d", media_mid++);
        m = sdp_add_datachannel(&sdp, mid, 5000);
        if (!m) return -1;
        add_common_media_security(pc, m, SDP_ROLE_ACTPASS);
        if (add_local_candidates_to_media(pc, m) != 0) return -1;
        m->max_message_size = TURBO_DC_MAX_MESSAGE_SIZE;
    }

    return sdp_generate_offer(&sdp, sdp_out, max_len);
}

int turbo_peer_connection_create_answer(
    turbo_peer_connection_t *pc,
    char *sdp_out,
    size_t max_len
) {
    sdp_session_t sdp;
    turbo_media_track_t *claimed_tracks[TURBO_MEDIA_MAX_TRACKS] = {0};
    int claimed_track_count = 0;

    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !sdp_out || max_len == 0 || !pc->have_remote_sdp) return -1;
    if (wait_for_local_ice_gathering(pc) != 0) return -1;
    maybe_start_checks(pc);

    sdp_session_init(&sdp);

    for (int i = 0; i < pc->remote_sdp.media_count; i++) {
        sdp_media_t *remote_media = &pc->remote_sdp.media[i];
        char mid[16];

        snprintf(mid, sizeof(mid), "%s", remote_media->mid[0] ? remote_media->mid : "0");

        if (remote_media->port == 0) {
            if (!add_rejected_media_section(&sdp, remote_media, mid)) {
                return -1;
            }
            continue;
        }

        if (remote_media->type == SDP_MEDIA_APPLICATION) {
            if (pc->config.disable_datachannel) {
                if (!add_rejected_media_section(&sdp, remote_media, mid)) {
                    return -1;
                }
                continue;
            }
            sdp_media_t *m = sdp_add_datachannel(&sdp, mid,
                                                 remote_media->sctp_port > 0 ? remote_media->sctp_port : 5000);
            if (!m) {
                return -1;
            }
            add_common_media_security(pc, m, SDP_ROLE_PASSIVE);
            if (add_local_candidates_to_media(pc, m) != 0) return -1;
            m->max_message_size = (remote_media->max_message_size > 0 &&
                                   remote_media->max_message_size < TURBO_DC_MAX_MESSAGE_SIZE)
                                      ? remote_media->max_message_size
                                      : TURBO_DC_MAX_MESSAGE_SIZE;
            continue;
        }

        if (pc->media_ctx) {
            const sdp_codec_t *negotiated_codec = NULL;
            turbo_media_track_t *track = find_track_for_remote_media(
                pc->media_ctx, remote_media, claimed_tracks,
                claimed_track_count, &negotiated_codec);
            if (track) {
                if (claimed_track_count >= TURBO_MEDIA_MAX_TRACKS) {
                    return -1;
                }
                claimed_tracks[claimed_track_count++] = track;
                turbo_media_track_set_transport_cc_ext_id(track,
                    sdp_media_transport_cc_ext_id(remote_media));
                sdp_media_t *local_media = add_track_media_section(
                    pc, &sdp, track, mid,
                    negotiate_answer_direction(turbo_media_track_get_direction(track), remote_media->direction),
                    SDP_ROLE_PASSIVE, negotiated_codec);
                if (!local_media) {
                    return -1;
                }
                continue;
            }
        }
        if (!add_rejected_media_section(&sdp, remote_media, mid)) {
            return -1;
        }
    }

    return sdp_generate(&sdp, sdp_out, max_len);
}

/* One entry per selected media section. New tracks own their resources but
 * remain detached until the transport admission has succeeded. Existing
 * track metadata is not changed during preparation. */
typedef struct {
    turbo_media_track_t *track;
    uint8_t payload_type;
    int transport_cc_ext_id;
    uint32_t remote_ssrc;
    int prepared;
    int notify;
} remote_track_plan_t;

static void discard_remote_track_plan(remote_track_plan_t *plan, int count) {
    for (int i = 0; i < count; ++i) {
        if (plan[i].prepared)
            turbo_media_discard_prepared_track(plan[i].track);
    }
}

static int prepare_remote_track_plan(turbo_peer_connection_t *pc,
    const sdp_session_t *remote_sdp, remote_track_plan_t *plan, int *plan_count) {
    turbo_media_track_t *claimed[TURBO_MEDIA_MAX_TRACKS] = {0};
    if (!pc->media_ctx) return 0;
    const int registered = turbo_media_get_track_count(pc->media_ctx);
    if (registered < 0) return -1;
    int remaining = TURBO_MEDIA_MAX_TRACKS - registered;

    for (int i = 0; i < remote_sdp->media_count; ++i) {
        const sdp_media_t *media = &remote_sdp->media[i];
        const sdp_codec_t *codec = NULL;
        int prepared = 0;
        if (!media->port || media->type == SDP_MEDIA_APPLICATION) continue;

        turbo_media_track_t *track = find_track_for_remote_media(
            pc->media_ctx, media, claimed, *plan_count, &codec);
        if (!track) {
            if (!sdp_direction_can_send(media->direction)) continue;
            turbo_rtc_media_track_type_t type = media->type == SDP_MEDIA_AUDIO
                ? TURBO_RTC_MEDIA_TRACK_AUDIO : TURBO_RTC_MEDIA_TRACK_VIDEO;
            codec = find_first_supported_codec(media, type);
            if (!codec) continue; /* The answer rejects unsupported media. */
        }
        if (*plan_count >= TURBO_MEDIA_MAX_TRACKS ||
            codec->payload_type < 0 || codec->payload_type > 127)
            return -1;

        if (!track) {
            turbo_media_track_config_t config;
            if (!remaining || fill_remote_track_config(media, codec, &config) != 0)
                return -1;
            track = turbo_media_prepare_track(pc->media_ctx, &config);
            if (!track) return -1;
            --remaining;
            prepared = 1;
        }

        claimed[*plan_count] = track;
        plan[*plan_count] = (remote_track_plan_t){
            .track = track,
            .payload_type = (uint8_t)codec->payload_type,
            .transport_cc_ext_id = sdp_media_transport_cc_ext_id(media),
            .remote_ssrc = media->ssrc_count > 0 ? media->ssrcs[0].ssrc : 0,
            .prepared = prepared,
            .notify = sdp_direction_can_send(media->direction)
        };
        ++*plan_count;
    }
    return 0;
}

static void commit_remote_track_plan(remote_track_plan_t *plan, int count) {
    for (int i = 0; i < count; ++i) {
        remote_track_plan_t *entry = &plan[i];
        entry->notify = turbo_media_publish_remote_track(entry->track,
            entry->payload_type, entry->transport_cc_ext_id, entry->remote_ssrc,
            entry->prepared, entry->notify);
    }
}

/* This bounded, non-fallible publication runs on the DataChannel owner,
 * serialized with RTP/RTCP demux and DTLS state/SRTP setup. Application
 * callbacks remain on the external signaling owner, with ingress drained. */
typedef struct {
    turbo_peer_connection_t *pc;
    const sdp_session_t *sdp;
    remote_track_plan_t *tracks;
    int track_count;
    tstr ufrag;
    tstr pwd;
    int restart;
    int ice_ready_for_checks;
    int published;
} remote_description_commit_t;

static void publish_remote_description(void *context) {
    remote_description_commit_t *commit = context;
    turbo_peer_connection_t *pc = commit->pc;
    pc->have_dtls_role = 1;
    tstr_free(pc->remote_ufrag);
    tstr_free(pc->remote_pwd);
    pc->remote_ufrag = commit->ufrag;
    pc->remote_pwd = commit->pwd;
    pc->remote_sdp = *commit->sdp;
    pc->have_remote_sdp = 1;
    if (commit->restart) {
        pc->remote_ice_ready_for_checks = 0;
    }
    if (commit->ice_ready_for_checks) pc->remote_ice_ready_for_checks = 1;
    pc->local_ice_restart_pending = 0;
    commit_remote_track_plan(commit->tracks, commit->track_count);
    commit->published = 1;
}

int turbo_peer_connection_set_remote_description(
    turbo_peer_connection_t *pc,
    const char *type,
    const char *sdp_str
) {
    const sdp_media_t *transport_media = NULL;
    tstr new_ufrag = NULL;
    tstr new_pwd = NULL;
    turbo_dc_remote_dtls_t prepared_dtls;
    int terminal_failure = 0;
    int ingress_disabled = 0;
    remote_description_commit_t commit = {0};
    int ice_controlling;
    int dtls_server = 0;
    int remote_credentials_changed = 0;
    int remote_restart = 0;
    int completing_local_restart = 0;
    remote_track_plan_t track_plan[TURBO_MEDIA_MAX_TRACKS];
    int track_plan_count = 0;

    if (!peer_control_allowed(pc) || !type || !sdp_str || !pc->ice_owner ||
        atomic_load(&pc->negotiation_terminal) ||
        (turbo_peer_state_t)atomic_load(&pc->state) == TURBO_PEER_STATE_CLOSED) return -1;
    if (strcmp(type, "offer") == 0) {
        ice_controlling = 0;
    } else if (strcmp(type, "answer") == 0) {
        ice_controlling = 1;
    } else {
        return -1;
    }
    
    sdp_session_t remote_sdp;
    if (sdp_parse(sdp_str, strlen(sdp_str), &remote_sdp) < 0) return -1;

    transport_media = select_remote_transport_media(&remote_sdp);
    if (!transport_media) {
        return -1;
    }

    for (int i = 0; i < remote_sdp.media_count; ++i) {
        const sdp_media_t *media = &remote_sdp.media[i];

        if (media->port == 0) {
            continue;
        }

        /*
         * Initial BUNDLE offers carry unique transport attributes on every
         * active m-line. The first BUNDLE mid selects the attributes that
         * become authoritative for the negotiated shared transport.
         */
        if (!ice_controlling &&
            (!media->ice_ufrag[0] || !media->ice_pwd[0] ||
             !media->fingerprint_hash[0] || !media->fingerprint[0] ||
             media->setup != SDP_ROLE_ACTPASS)) {
            return -1;
        }
    }
    if (!transport_media->ice_ufrag[0] || !transport_media->ice_pwd[0] ||
        !transport_media->fingerprint_hash[0] ||
        !transport_media->fingerprint[0] ||
        (ice_controlling && transport_media->setup == SDP_ROLE_ACTPASS)) {
        return -1;
    }
    dtls_server = !ice_controlling ||
                  transport_media->setup == SDP_ROLE_ACTIVE;
    completing_local_restart = pc->local_ice_restart_pending;
    if (pc->remote_ufrag && pc->remote_pwd) {
        remote_credentials_changed =
            strcmp(pc->remote_ufrag, transport_media->ice_ufrag) != 0 ||
            strcmp(pc->remote_pwd, transport_media->ice_pwd) != 0;
        if (completing_local_restart && !remote_credentials_changed) {
            return -1;
        }
    }
    remote_restart = remote_credentials_changed && !completing_local_restart;
    if ((remote_restart && atomic_load(&pc->checks_start_pending)) ||
        turbo_dc_peer_prepare_remote_dtls(pc->dc_peer, dtls_server,
            transport_media->fingerprint_hash, transport_media->fingerprint,
            &prepared_dtls) != 0) return -1;

    new_ufrag = tstr_dup(transport_media->ice_ufrag);
    new_pwd = tstr_dup(transport_media->ice_pwd);
    if (!new_ufrag || !new_pwd ||
        prepare_remote_track_plan(pc, &remote_sdp, track_plan, &track_plan_count) != 0)
        goto reject;
    /* A track plan is ready. Pause and drain delivery before admitting ICE.
     * Preserve the actual registered handler and its context: the application
     * may have replaced or removed the media engine's original handler.
     * Never hold a media/transport mutex while waiting for another owner. */
    if (turbo_dc_peer_set_transport_data_enabled(pc->dc_peer, 0) != 0)
        goto reject;
    ingress_disabled = 1;

    /* The selected BUNDLE tag (or single media section) owns this
     * transport. Do not mix candidate lists from separate offered transports.
     * Preserve the original attributes for the canonical SaltsNet parser. */
    const char *candidates[SDP_MAX_CANDIDATES];
    for (int i = 0; i < transport_media->candidate_count; ++i)
        candidates[i] = transport_media->candidates[i];
    const int clearing_ice = remote_restart || completing_local_restart;
    const int prev_ice_connected = clearing_ice ? atomic_exchange(&pc->ice_connected, 0) : 0;
    const int prev_dtls_pending = clearing_ice ? atomic_exchange(&pc->dtls_connect_pending, 0) : 0;
    const int ice_result = turbo_ice_owner_apply_remote_ice(
        pc->ice_owner, transport_media->ice_ufrag, transport_media->ice_pwd,
        remote_restart, ice_controlling ? ICE_ADMISSION_ROLE_CONTROLLING
                                        : ICE_ADMISSION_ROLE_CONTROLLED,
        candidates, (size_t)transport_media->candidate_count,
        transport_media->end_of_candidates, remote_restart ? &pc->local_ice : NULL);
    if (ice_result != 0) {
        terminal_failure = ice_result == ICE_AGENT_ERROR_CLOSED;
        if (clearing_ice && !terminal_failure) {
            atomic_store(&pc->ice_connected, prev_ice_connected);
            atomic_store(&pc->dtls_connect_pending, prev_dtls_pending);
        }
        goto reject;
    }

    /* ICE is committed. Subsequent failure is terminal, not a rejected offer
     * that the application can retry on a partially committed transport. */
    commit = (remote_description_commit_t){
        .pc = pc, .sdp = &remote_sdp, .tracks = track_plan,
        .track_count = track_plan_count, .ufrag = new_ufrag, .pwd = new_pwd,
        .restart = remote_restart || completing_local_restart,
        /* A complete initial offer can rely on authenticated incoming
         * checks to discover a peer-reflexive candidate on the answerer. */
        .ice_ready_for_checks = transport_media->candidate_count != 0 ||
            (!ice_controlling && !remote_restart && !completing_local_restart &&
             transport_media->end_of_candidates)
    };
    if (turbo_dc_peer_commit_remote_dtls(pc->dc_peer, &prepared_dtls,
            publish_remote_description, &commit) != 0) {
        terminal_failure = 1;
        goto reject;
    }

    /* Publish only after the SDP and all track metadata are visible. */
    if (remote_restart) notify_state_change(pc, TURBO_PEER_STATE_CONNECTING);
    if (pc->callbacks.on_track) {
        turbo_media_callback_scope_t scope;
        turbo_media_callback_enter(&scope, pc->media_ctx, pc);
        for (int i = 0; i < track_plan_count; ++i) {
            if (track_plan[i].notify)
                pc->callbacks.on_track(pc, track_plan[i].track, pc->config.user_data);
        }
        turbo_media_callback_leave(&scope);
    }
    if (turbo_dc_peer_set_transport_data_enabled(pc->dc_peer, 1) != 0 ||
        maybe_start_checks(pc) != 0) {
        retire_remote_negotiation(pc);
        return -1;
    }
    return 0;

reject:
    if (!commit.published) {
        discard_remote_track_plan(track_plan, track_plan_count);
        tstr_free(new_ufrag);
        tstr_free(new_pwd);
    }
    if (!terminal_failure && ingress_disabled &&
        turbo_dc_peer_set_transport_data_enabled(pc->dc_peer, 1) != 0)
        terminal_failure = 1;
    if (terminal_failure) retire_remote_negotiation(pc);
    return -1;
}

int turbo_peer_connection_add_ice_candidate(
    turbo_peer_connection_t *pc,
    const char *candidate
) {
    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !pc->ice_owner || !candidate || pc->local_ice_restart_pending)
        return -1;
    if (turbo_ice_owner_apply_remote_ice(pc->ice_owner, NULL, NULL, 0,
            ICE_ADMISSION_ROLE_KEEP, &candidate, 1u, 0, NULL) != 0) return -1;
    pc->remote_ice_ready_for_checks = 1;
    return maybe_start_checks(pc);
}

typedef struct turbo_ice_sdpfrag_s {
    char ufrag[32];
    char pwd[64];
    char candidates[SDP_MAX_CANDIDATES][SDP_CANDIDATE_CAPACITY];
    int candidate_count;
    int have_ufrag;
    int have_pwd;
    int end_of_candidates;
} turbo_ice_sdpfrag_t;

static int copy_sdpfrag_attribute(char *destination, size_t capacity,
                                  const char *value, size_t value_len) {
    if (!destination || capacity == 0 || !value || value_len == 0 ||
        value_len >= capacity) {
        return -1;
    }
    memcpy(destination, value, value_len);
    destination[value_len] = '\0';
    return 0;
}

static int parse_ice_sdpfrag(const sdp_session_t *remote_sdp,
                             const char *sdpfrag, size_t sdpfrag_len,
                             turbo_ice_sdpfrag_t *parsed) {
    size_t offset = 0;
    unsigned int seen_media = 0;
    int awaiting_mid = 0;
    int section_ended = 0;
    char media_type[16];
    char media_protocol[32];

    if (!sdpfrag || !parsed || sdpfrag_len == 0 ||
        sdpfrag_len > TURBO_ICE_SDPFRAG_MAX_LENGTH ||
        memchr(sdpfrag, '\0', sdpfrag_len) != NULL) {
        return -1;
    }
    memset(parsed, 0, sizeof(*parsed));

    while (offset < sdpfrag_len) {
        size_t line_start = offset;
        size_t line_len;
        const char *value;
        size_t value_len;

        while (offset < sdpfrag_len &&
               sdpfrag[offset] != '\r' && sdpfrag[offset] != '\n') {
            ++offset;
        }
        line_len = offset - line_start;
        while (offset < sdpfrag_len &&
               (sdpfrag[offset] == '\r' || sdpfrag[offset] == '\n')) {
            ++offset;
        }
        if (line_len == 0) {
            continue;
        }

        if (line_len > strlen("a=ice-ufrag:") &&
            memcmp(sdpfrag + line_start, "a=ice-ufrag:",
                   strlen("a=ice-ufrag:")) == 0) {
            value = sdpfrag + line_start + strlen("a=ice-ufrag:");
            value_len = line_len - strlen("a=ice-ufrag:");
            if ((parsed->have_ufrag &&
                 (strlen(parsed->ufrag) != value_len ||
                  memcmp(parsed->ufrag, value, value_len) != 0)) ||
                copy_sdpfrag_attribute(parsed->ufrag, sizeof(parsed->ufrag),
                                       value, value_len) != 0) {
                return -1;
            }
            parsed->have_ufrag = 1;
            continue;
        }
        if (line_len > strlen("a=ice-pwd:") &&
            memcmp(sdpfrag + line_start, "a=ice-pwd:",
                   strlen("a=ice-pwd:")) == 0) {
            value = sdpfrag + line_start + strlen("a=ice-pwd:");
            value_len = line_len - strlen("a=ice-pwd:");
            if ((parsed->have_pwd &&
                 (strlen(parsed->pwd) != value_len ||
                  memcmp(parsed->pwd, value, value_len) != 0)) ||
                copy_sdpfrag_attribute(parsed->pwd, sizeof(parsed->pwd),
                                       value, value_len) != 0) {
                return -1;
            }
            parsed->have_pwd = 1;
            continue;
        }
        if (line_len > strlen("a=candidate:") &&
            memcmp(sdpfrag + line_start, "a=candidate:",
                   strlen("a=candidate:")) == 0) {
            if (awaiting_mid || section_ended ||
                parsed->candidate_count >= SDP_MAX_CANDIDATES ||
                line_len - 2 >= SDP_CANDIDATE_CAPACITY) {
                return -1;
            }
            memcpy(parsed->candidates[parsed->candidate_count],
                   sdpfrag + line_start + 2, line_len - 2);
            parsed->candidates[parsed->candidate_count][line_len - 2] = '\0';
            parsed->candidate_count++;
            continue;
        }
        if (line_len == strlen("a=end-of-candidates") &&
            memcmp(sdpfrag + line_start, "a=end-of-candidates", line_len) == 0) {
            if (awaiting_mid || section_ended) return -1;
            section_ended = 1;
            parsed->end_of_candidates = 1;
            continue;
        }
        if (line_len >= 2 &&
            memcmp(sdpfrag + line_start, "m=", 2) == 0) {
            char line[SDP_CANDIDATE_CAPACITY];
            char port[6];
            char *port_end;
            unsigned long port_number;
            char format_start;
            if (awaiting_mid ||
                copy_sdpfrag_attribute(line, sizeof(line),
                    sdpfrag + line_start + 2, line_len - 2) != 0 ||
                sscanf(line, "%15s %5s %31s %c", media_type, port,
                       media_protocol, &format_start) != 4) return -1;
            for (const char *p = port; *p; ++p) {
                if (*p < '0' || *p > '9') return -1;
            }
            port_number = strtoul(port, &port_end, 10);
            if (*port_end || port_number == 0 || port_number > 65535u)
                return -1;
            awaiting_mid = 1;
            section_ended = 0;
            continue;
        }
        if (line_len >= 6 &&
            memcmp(sdpfrag + line_start, "a=mid:", 6) == 0) {
            char mid[sizeof(remote_sdp->media[0].mid)];
            const sdp_media_t *media;
            const char *expected_type;
            unsigned int bit;
            if (!awaiting_mid ||
                copy_sdpfrag_attribute(mid, sizeof(mid),
                    sdpfrag + line_start + 6, line_len - 6) != 0) return -1;
            media = find_media_by_mid(remote_sdp, mid);
            if (!media || !media->port) return -1;
            expected_type = media->type == SDP_MEDIA_AUDIO ? "audio" :
                            media->type == SDP_MEDIA_VIDEO ? "video" :
                            media->type == SDP_MEDIA_APPLICATION ? "application" : NULL;
            if (!expected_type || strcmp(media_type, expected_type) != 0 ||
                strcmp(media_protocol, media->protocol) != 0) return -1;
            bit = 1u << (unsigned int)(media - remote_sdp->media);
            if (seen_media & bit) return -1;
            seen_media |= bit;
            awaiting_mid = 0;
            continue;
        }
        return -1;
    }

    if (awaiting_mid || parsed->have_ufrag != parsed->have_pwd ||
        (!parsed->have_ufrag && parsed->candidate_count == 0 &&
         !parsed->end_of_candidates)) {
        return -1;
    }
    return 0;
}

int turbo_peer_connection_apply_remote_ice_sdpfrag(
    turbo_peer_connection_t *pc,
    const char *sdpfrag,
    size_t sdpfrag_len
) {
    turbo_ice_sdpfrag_t parsed;
    if (!pc || !pc->ice_owner) return TURBO_ICE_SDPFRAG_REJECTED;
    if (atomic_load(&pc->destroying) || atomic_load(&pc->negotiation_terminal) ||
        (turbo_peer_state_t)atomic_load(&pc->state) == TURBO_PEER_STATE_CLOSED) return TURBO_ICE_SDPFRAG_TERMINAL;
    if (!peer_control_allowed(pc) || !pc->have_remote_sdp)
        return TURBO_ICE_SDPFRAG_REJECTED;
    if (parse_ice_sdpfrag(&pc->remote_sdp, sdpfrag, sdpfrag_len, &parsed) != 0)
        return TURBO_ICE_SDPFRAG_REJECTED;

    const int changed = parsed.have_ufrag &&
        (!pc->remote_ufrag || !pc->remote_pwd ||
         strcmp(pc->remote_ufrag, parsed.ufrag) != 0 ||
         strcmp(pc->remote_pwd, parsed.pwd) != 0);
    /* Until the local restart has its new answer, untagged trickle or
     * the old credential pair must not populate the empty generation. */
    if (pc->local_ice_restart_pending && !changed)
        return TURBO_ICE_SDPFRAG_REJECTED;
    const int restart = changed && !pc->local_ice_restart_pending;
    if (restart && atomic_load(&pc->checks_start_pending))
        return TURBO_ICE_SDPFRAG_REJECTED;

    /* Allocate the peer's new remote credential copies before asking the
     * owner to commit. Its fixed local credential output cannot allocate. */
    tstr next_ufrag = changed ? tstr_dup(parsed.ufrag) : NULL;
    tstr next_pwd = changed ? tstr_dup(parsed.pwd) : NULL;
    if (changed && (!next_ufrag || !next_pwd)) {
        tstr_free(next_ufrag);
        tstr_free(next_pwd);
        return TURBO_ICE_SDPFRAG_REJECTED;
    }

    const char *candidates[SDP_MAX_CANDIDATES];
    for (int i = 0; i < parsed.candidate_count; ++i)
        candidates[i] = parsed.candidates[i];
    const int prev_ice_connected = changed ? atomic_exchange(&pc->ice_connected, 0) : 0;
    const int prev_dtls_pending = changed ? atomic_exchange(&pc->dtls_connect_pending, 0) : 0;
    const int rc = turbo_ice_owner_apply_remote_ice(pc->ice_owner,
        parsed.have_ufrag ? parsed.ufrag : NULL,
        parsed.have_pwd ? parsed.pwd : NULL, restart,
        ICE_ADMISSION_ROLE_KEEP, candidates,
        (size_t)parsed.candidate_count, parsed.end_of_candidates,
        restart ? &pc->local_ice : NULL);
    if (rc != 0) {
        tstr_free(next_ufrag);
        tstr_free(next_pwd);
        if (rc == ICE_AGENT_ERROR_CLOSED) {
            atomic_store(&pc->ice_connected, 0);
            atomic_store(&pc->dtls_connect_pending, 0);
            notify_state_change(pc, TURBO_PEER_STATE_FAILED);
            return TURBO_ICE_SDPFRAG_TERMINAL;
        }
        if (changed) {
            atomic_store(&pc->ice_connected, prev_ice_connected);
            atomic_store(&pc->dtls_connect_pending, prev_dtls_pending);
        }
        return TURBO_ICE_SDPFRAG_REJECTED;
    }

    if (changed) {
        tstr_free(pc->remote_ufrag);
        tstr_free(pc->remote_pwd);
        pc->remote_ufrag = next_ufrag;
        pc->remote_pwd = next_pwd;
        pc->remote_ice_ready_for_checks = 0;
        for (int i = 0; i < pc->remote_sdp.media_count; ++i) {
            if (pc->remote_sdp.media[i].port != 0)
                sdp_media_set_ice(&pc->remote_sdp.media[i], parsed.ufrag, parsed.pwd);
        }
        pc->local_ice_restart_pending = 0;
    }
    if (parsed.candidate_count) pc->remote_ice_ready_for_checks = 1;
    if (changed) notify_state_change(pc, TURBO_PEER_STATE_CONNECTING);
    if (maybe_start_checks(pc) != 0) {
        notify_state_change(pc, TURBO_PEER_STATE_FAILED);
        return TURBO_ICE_SDPFRAG_TERMINAL;
    }
    return changed;
}

static int append_sdpfrag(char *output, size_t capacity, size_t *length,
                          const char *format, ...) {
    va_list args;
    int written;

    if (!output || !length || *length >= capacity) {
        return -1;
    }
    va_start(args, format);
    written = vsnprintf(output + *length, capacity - *length, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= capacity - *length) {
        return -1;
    }
    *length += (size_t)written;
    return 0;
}

int turbo_peer_connection_create_local_ice_sdpfrag(
    turbo_peer_connection_t *pc,
    char *sdpfrag_out,
    size_t max_len
) {
    const sdp_media_t *media;
    const char *media_name;
    size_t length = 0;
    int candidate_count;

    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal) ||
        !pc->ice_owner || !pc->have_remote_sdp ||
        !pc->local_ice.ufrag[0] || !pc->local_ice.pwd[0] || !sdpfrag_out || max_len == 0) {
        return -1;
    }
    media = select_remote_transport_media(&pc->remote_sdp);
    if (!media || media->port == 0) {
        return -1;
    }
    media_name = media->type == SDP_MEDIA_AUDIO ? "audio" :
                 media->type == SDP_MEDIA_VIDEO ? "video" :
                 media->type == SDP_MEDIA_APPLICATION ? "application" : NULL;
    if (!media_name ||
        append_sdpfrag(sdpfrag_out, max_len, &length,
                       "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\n",
                       pc->local_ice.ufrag, pc->local_ice.pwd) != 0) {
        return -1;
    }
    if (media->mid[0]) {
        if (append_sdpfrag(sdpfrag_out, max_len, &length, "m=%s 9 %s",
                           media_name, media->protocol) != 0) {
            return -1;
        }
        if (media->type == SDP_MEDIA_APPLICATION) {
            if (append_sdpfrag(sdpfrag_out, max_len, &length,
                               " webrtc-datachannel\r\n") != 0) {
                return -1;
            }
        } else {
            if (media->codec_count == 0) {
                return -1;
            }
            for (int i = 0; i < media->codec_count; ++i) {
                if (append_sdpfrag(sdpfrag_out, max_len, &length, " %d",
                                   media->codecs[i].payload_type) != 0) {
                    return -1;
                }
            }
            if (append_sdpfrag(sdpfrag_out, max_len, &length, "\r\n") != 0) {
                return -1;
            }
        }
        if (append_sdpfrag(sdpfrag_out, max_len, &length, "a=mid:%s\r\n",
                           media->mid) != 0) {
            return -1;
        }
    }

    candidate_count = turbo_ice_owner_get_local_candidate_count(pc->ice_owner);
    for (int i = 0; i < candidate_count; ++i) {
        ice_candidate_t candidate;
        char candidate_line[SDP_CANDIDATE_CAPACITY];

        if (turbo_ice_owner_get_local_candidate(
                pc->ice_owner, i, &candidate) != 0 ||
            ice_candidate_to_sdp(
                &candidate, candidate_line, sizeof(candidate_line)) < 0 ||
            append_sdpfrag(sdpfrag_out, max_len, &length, "a=%s\r\n",
                           candidate_line) != 0) {
            return -1;
        }
    }
    if (append_sdpfrag(sdpfrag_out, max_len, &length,
                       "a=end-of-candidates\r\n") != 0) {
        return -1;
    }
    return (int)length;
}

int turbo_peer_connection_poll(turbo_peer_connection_t *pc) {
    if (!peer_control_allowed(pc) || atomic_load(&pc->negotiation_terminal))
        return -1;

    maybe_start_dtls(pc);
    if (pc->media_ctx) {
        turbo_media_handle_timers(pc->media_ctx);
    }
    turbo_dc_handle_timers();
    return maybe_start_checks(pc);
}

turbo_media_context_t *turbo_peer_connection_get_media_context(turbo_peer_connection_t *pc) {
    return pc ? pc->media_ctx : NULL;
}

turbo_dc_peer_t *turbo_peer_connection_get_dc_peer(turbo_peer_connection_t *pc) {
    return pc ? pc->dc_peer : NULL;
}
