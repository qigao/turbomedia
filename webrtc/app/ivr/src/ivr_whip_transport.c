#include "ivr_whip_transport.h"
#include "ivr_peer_link.h"
#include "ivr_room_revocation.h"
#include "turbo_http_media_client.h"
#include "ivr_internal.h"
#include "ivr_thread.h"
#include "turbo_peer_connection.h"
#include <core/clock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IVR_WHIP_DEFAULT_SAMPLE_RATE 16000u

/* ------------------------------------------------------------------ */
/* transport state                                                     */
/* ------------------------------------------------------------------ */

struct ivr_whip_transport_s {
    ivr_whip_transport_config_t config;
    char publisher_id[IVR_MEDIA_ID_CAPACITY];
    turbo_http_media_client_t *http_client;
    ivr_mutex_t lock;
    ivr_mutex_t lifecycle_lock;
    int lifecycle_lock_initialized;
    int destroying;
    /* active call */
    int active;
    ivr_media_link_state_t link;
    ivr_str_t tenant_id;
    ivr_str_t provider_session_id;
    ivr_str_t dialog_id;
    ivr_str_t room_id;
    ivr_str_t call_id;
    uint64_t call_generation;
    uint64_t expected_room_version;
    uint64_t attempt_generation;
    ivr_media_state_fn on_state;
    void *state_context;
    /* media */
    turbo_peer_connection_t *pc;
    turbo_media_track_t *audio_track;
    uint64_t frames_sent;
    char session_location[512];
    char session_etag[128];
    /* poll thread */
    ivr_thread_t poll_thread;
    int poll_started;
};

typedef struct {
    ivr_call_ref_t view;
    char tenant_id[IVR_MEDIA_ID_CAPACITY];
    char provider_session_id[IVR_MEDIA_ID_CAPACITY];
    char dialog_id[IVR_MEDIA_ID_CAPACITY];
    char room_id[IVR_MEDIA_ID_CAPACITY];
    char call_id[IVR_MEDIA_ID_CAPACITY];
} whip_call_copy_t;

static int call_view_valid(const ivr_bytes_view_t *view) {
    return view && view->data && view->size > 0u &&
           view->size < IVR_MEDIA_ID_CAPACITY;
}

static int call_view_matches(const ivr_bytes_view_t *view,
                             const ivr_str_t *owned) {
    return view && owned && view->size == owned->size &&
           (view->size == 0u ||
            (view->data && owned->data &&
             memcmp(view->data, owned->data, view->size) == 0));
}

/* Caller holds lock or has crossed the lifecycle barrier and is quiescent. */
static void whip_clear_call(ivr_whip_transport_t *transport) {
    ivr_str_free(&transport->tenant_id);
    ivr_str_free(&transport->provider_session_id);
    ivr_str_free(&transport->dialog_id);
    ivr_str_free(&transport->room_id);
    ivr_str_free(&transport->call_id);
    transport->call_generation = 0u;
    transport->expected_room_version = 0u;
}

static int whip_call_matches_locked(const ivr_whip_transport_t *transport,
                                    const ivr_call_ref_t *call) {
    return transport->active && call &&
           call->call_generation == transport->call_generation &&
           call_view_matches(&call->tenant_id, &transport->tenant_id) &&
           call_view_matches(&call->provider_session_id,
                             &transport->provider_session_id) &&
           call_view_matches(&call->dialog_id, &transport->dialog_id) &&
           call_view_matches(&call->room_id, &transport->room_id) &&
           call_view_matches(&call->call_id, &transport->call_id);
}

static int whip_copy_call_locked(const ivr_whip_transport_t *transport,
                                 whip_call_copy_t *copy) {
    if (!transport || !copy || !transport->tenant_id.data ||
        !transport->provider_session_id.data ||
        !transport->dialog_id.data || !transport->room_id.data ||
        !transport->call_id.data ||
        transport->tenant_id.size >= sizeof(copy->tenant_id) ||
        transport->provider_session_id.size >=
            sizeof(copy->provider_session_id) ||
        transport->dialog_id.size >= sizeof(copy->dialog_id) ||
        transport->room_id.size >= sizeof(copy->room_id) ||
        transport->call_id.size >= sizeof(copy->call_id)) {
        return 0;
    }
    memset(copy, 0, sizeof(*copy));
    memcpy(copy->tenant_id, transport->tenant_id.data,
           transport->tenant_id.size);
    memcpy(copy->provider_session_id, transport->provider_session_id.data,
           transport->provider_session_id.size);
    memcpy(copy->dialog_id, transport->dialog_id.data,
           transport->dialog_id.size);
    memcpy(copy->room_id, transport->room_id.data, transport->room_id.size);
    memcpy(copy->call_id, transport->call_id.data, transport->call_id.size);
    copy->view.tenant_id.data = copy->tenant_id;
    copy->view.tenant_id.size = transport->tenant_id.size;
    copy->view.provider_session_id.data = copy->provider_session_id;
    copy->view.provider_session_id.size = transport->provider_session_id.size;
    copy->view.dialog_id.data = copy->dialog_id;
    copy->view.dialog_id.size = transport->dialog_id.size;
    copy->view.room_id.data = copy->room_id;
    copy->view.room_id.size = transport->room_id.size;
    copy->view.call_id.data = copy->call_id;
    copy->view.call_id.size = transport->call_id.size;
    copy->view.call_generation = transport->call_generation;
    copy->view.expected_room_version = transport->expected_room_version;
    return 1;
}

static void whip_emit_state(ivr_whip_transport_t *t,
                            ivr_media_link_state_t state, int error_code) {
    ivr_media_state_fn callback;
    void *context;
    whip_call_copy_t call;
    uint64_t generation;
    int have_call;
    if (!t) {
        return;
    }
    ivr_mutex_lock(&t->lock);
    callback = t->on_state;
    context = t->state_context;
    generation = t->attempt_generation;
    have_call = whip_copy_call_locked(t, &call);
    ivr_mutex_unlock(&t->lock);
    if (callback && have_call) {
        callback(context, &call.view, generation, state, error_code);
    }
}

void ivr_whip_room_revoked(ivr_whip_transport_t *t, const ivr_call_ref_t *call) {
    if (!t) return;
    ivr_mutex_lock(&t->lifecycle_lock);
    ivr_mutex_lock(&t->lock);
    if (t->active && whip_call_matches_locked(t, call))
        t->session_location[0] = '\0';
    ivr_mutex_unlock(&t->lock);
    ivr_mutex_unlock(&t->lifecycle_lock);
}

static int whip_delete_session(ivr_whip_transport_t *t,
                               const char *location) {
    turbo_http_media_response_t resp;
    int request_status;

    if (!t || !location || location[0] == '\0') {
        return 0;
    }
    memset(&resp, 0, sizeof(resp));
    request_status = turbo_http_media_request_resource(
        t->http_client, "DELETE", location, NULL, NULL, NULL, &resp);
    if (request_status != 0 ||
        (resp.status != 200 && resp.status != 204 && resp.status != 404)) {
        fprintf(stderr,
                "[ivr_whip] delete session rc=%d status=%d location=%s\n",
                request_status, resp.status, location);
        return -1;
    }
    return 0;
}

static void whip_state_change(turbo_peer_connection_t *pc,
                              turbo_peer_state_t state, void *user_data) {
    ivr_whip_transport_t *t = (ivr_whip_transport_t *)user_data;
    (void)pc;
    int error;
    ivr_mutex_lock(&t->lock);
    const int changed = t->active && ivr_peer_link_update(&t->link, state, &error);
    const ivr_media_link_state_t link = t->link;
    ivr_mutex_unlock(&t->lock);
    if (changed) whip_emit_state(t, link, error);
}

static void whip_on_track(turbo_peer_connection_t *pc,
                          turbo_media_track_t *track, void *user_data) {
    (void)pc;
    (void)track;
    (void)user_data;
}

static void *whip_poll_thread_main(void *opaque) {
    ivr_whip_transport_t *t = (ivr_whip_transport_t *)opaque;
    const uint64_t timeout = t->config.connect_timeout_ms
                            ? t->config.connect_timeout_ms
                            : 10000;
    const uint64_t started = monotonic_ms();
    for (;;) {
        ivr_mutex_lock(&t->lock);
        turbo_peer_connection_t *pc = t->pc;
        /* Commit expiry under the callback lock. A connection completed by
           the previous poll must keep its poller for the entire session. */
        const int expired = ivr_peer_link_expire(&t->link, started, monotonic_ms(), timeout);
        const int stop = !ivr_peer_link_live(t->link);
        ivr_mutex_unlock(&t->lock);
        if (expired) {
            whip_emit_state(t, IVR_MEDIA_LINK_FAILED, IVR_MEDIA_ERROR_CONNECT_TIMEOUT);
            break;
        }
        if (stop || !pc) {
            break;
        }
        turbo_peer_connection_poll(pc);
        ivr_thread_sleep_ms(10);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

ivr_status_t ivr_whip_transport_create(const ivr_whip_transport_config_t *config,
                                       ivr_whip_transport_t **out_transport) {
    turbo_http_media_client_config_t http_config =
        TURBO_HTTP_MEDIA_CLIENT_CONFIG_INIT;
    if (!config || !config->sfu_base_url || !out_transport ||
        (config->publisher_id && (!config->publisher_id[0] ||
                                  strlen(config->publisher_id) >= IVR_MEDIA_ID_CAPACITY))) {
        return IVR_EINVAL;
    }
    ivr_whip_transport_t *t =
        (ivr_whip_transport_t *)calloc(1, sizeof(*t));
    if (!t) {
        return IVR_ENOSPC;
    }
    t->config = *config;
    if (config->publisher_id) {
        memcpy(t->publisher_id, config->publisher_id, strlen(config->publisher_id) + 1u);
    }
    t->config.sample_rate = config->sample_rate
                                ? config->sample_rate
                                : IVR_WHIP_DEFAULT_SAMPLE_RATE;
    t->config.sfu_base_url = NULL;
    t->config.media_token = NULL;
    t->config.publisher_id = NULL;
    t->config.ca_file = NULL;
    t->config.cert_file = NULL;
    t->config.key_file = NULL;
    t->config.key_password = NULL;
    http_config.base_url = config->sfu_base_url;
    http_config.media_token = config->media_token;
    http_config.ca_file = config->ca_file;
    http_config.cert_file = config->cert_file;
    http_config.key_file = config->key_file;
    http_config.key_password = config->key_password;
    http_config.timeout_ms = config->http_timeout_ms;
    http_config.allow_plaintext_loopback = config->allow_plaintext_loopback;
    if (turbo_http_media_client_create(&http_config, &t->http_client) != 0) {
        free(t);
        return IVR_EINVAL;
    }
    t->on_state = config->on_state;
    t->state_context = config->state_context;
    ivr_str_init(&t->tenant_id);
    ivr_str_init(&t->provider_session_id);
    ivr_str_init(&t->dialog_id);
    ivr_str_init(&t->room_id);
    ivr_str_init(&t->call_id);
    if (ivr_mutex_init(&t->lock) != 0) {
        turbo_http_media_client_destroy(t->http_client);
        free(t);
        return IVR_ENOSPC;
    }
    if (ivr_mutex_init(&t->lifecycle_lock) != 0) {
        ivr_mutex_destroy(&t->lock);
        turbo_http_media_client_destroy(t->http_client);
        free(t);
        return IVR_ENOSPC;
    }
    t->lifecycle_lock_initialized = 1;
    *out_transport = t;
    return IVR_OK;
}

static int whip_play_audio(void *ctx, const ivr_call_ref_t *call,
                           const uint8_t *pcm, size_t len,
                           uint32_t sample_rate) {
    ivr_whip_transport_t *t = (ivr_whip_transport_t *)ctx;
    if (!t || !call || !pcm || sample_rate != t->config.sample_rate ||
        len != ((size_t)sample_rate * IVR_WHIP_AUDIO_FRAME_MS / 1000u) * sizeof(int16_t)) {
        return -1;
    }
    ivr_mutex_lock(&t->lifecycle_lock);
    if (t->destroying) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return -1;
    }
    ivr_mutex_lock(&t->lock);
    int active = whip_call_matches_locked(t, call);
    turbo_media_track_t *track = t->audio_track;
    int connected = t->link == IVR_MEDIA_LINK_CONNECTED;
    ivr_mutex_unlock(&t->lock);
    if (!active || !connected || !track) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return -1;
    }
    if (turbo_media_track_send_frame(track, pcm, len, 0) != 0) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return -1;
    }
    ivr_mutex_lock(&t->lock);
    t->frames_sent++;
    ivr_mutex_unlock(&t->lock);
    ivr_mutex_unlock(&t->lifecycle_lock);
    return 0;
}

static int whip_stop_impl(ivr_whip_transport_t *t) {
    char location[512];
    ivr_mutex_lock(&t->lock);
    if (!t->active) {
        ivr_mutex_unlock(&t->lock);
        return 0;
    }
    snprintf(location, sizeof(location), "%s", t->session_location);
    t->active = 0;
    t->link = IVR_MEDIA_LINK_CLOSED;
    turbo_peer_connection_t *pc = t->pc;
    t->pc = NULL;
    t->audio_track = NULL;
    whip_clear_call(t);
    ivr_mutex_unlock(&t->lock);
    if (t->poll_started) {
        ivr_thread_join(&t->poll_thread);
        t->poll_started = 0;
    }
    int delete_status = whip_delete_session(t, location);
    if (pc) {
        turbo_peer_connection_destroy(pc);
    }
    return delete_status;
}

static int whip_stop(void *ctx, const ivr_call_ref_t *call) {
    ivr_whip_transport_t *t = (ivr_whip_transport_t *)ctx;
    int rc;
    int active;
    int matches;

    if (!t || !call) {
        return -1;
    }
    ivr_mutex_lock(&t->lifecycle_lock);
    if (t->destroying) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return -1;
    }
    ivr_mutex_lock(&t->lock);
    active = t->active;
    matches = whip_call_matches_locked(t, call);
    ivr_mutex_unlock(&t->lock);
    rc = !active ? 0 : (matches ? whip_stop_impl(t) : -1);
    ivr_mutex_unlock(&t->lifecycle_lock);
    return rc;
}

void ivr_whip_transport_get_transport(ivr_whip_transport_t *transport,
                                      ivr_media_transport_t *out) {
    if (!transport || !out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->context = transport;
    out->play_audio = whip_play_audio;
    out->stop = whip_stop;
}

static ivr_status_t whip_transport_start_impl(ivr_whip_transport_t *t,
                                              const ivr_call_ref_t *call,
                                              uint64_t explicit_generation) {
    if (!t || !call || !call_view_valid(&call->tenant_id) ||
        !call_view_valid(&call->provider_session_id) ||
        !call_view_valid(&call->dialog_id) ||
        !call_view_valid(&call->room_id) ||
        !call_view_valid(&call->call_id) || call->call_generation == 0u) {
        return IVR_EINVAL;
    }
    ivr_mutex_lock(&t->lifecycle_lock);
    if (t->destroying) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ESTATE;
    }
    ivr_mutex_lock(&t->lock);
    if (t->active) {
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ESTATE;
    }
    if (ivr_str_assign(&t->tenant_id, call->tenant_id.data,
                       call->tenant_id.size) < 0 ||
        ivr_str_assign(&t->provider_session_id,
                       call->provider_session_id.data,
                       call->provider_session_id.size) < 0 ||
        ivr_str_assign(&t->dialog_id, call->dialog_id.data,
                       call->dialog_id.size) < 0 ||
        ivr_str_assign(&t->room_id, call->room_id.data, call->room_id.size) < 0 ||
        ivr_str_assign(&t->call_id, call->call_id.data, call->call_id.size) < 0) {
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ENOSPC;
    }
    t->call_generation = call->call_generation;
    t->expected_room_version = call->expected_room_version;
    t->attempt_generation =
        explicit_generation ? explicit_generation : (t->attempt_generation + 1u);
    t->active = 1;
    t->link = IVR_MEDIA_LINK_CONNECTING;
    ivr_mutex_unlock(&t->lock);
    whip_emit_state(t, IVR_MEDIA_LINK_CONNECTING, IVR_MEDIA_ERROR_NONE);

    turbo_peer_config_t pc_cfg;
    memset(&pc_cfg, 0, sizeof(pc_cfg));
    pc_cfg.allow_loopback = t->config.allow_loopback;
    pc_cfg.disable_datachannel = 1;
    pc_cfg.user_data = t;
    turbo_peer_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_state_change = whip_state_change;
    cb.on_track = whip_on_track;
    turbo_peer_connection_t *pc = turbo_peer_connection_create(&pc_cfg, &cb);
    if (!pc) {
        fprintf(stderr, "[ivr_whip] start failed stage=peer_create\n");
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ENOSPC;
    }
    turbo_media_track_config_t track_cfg;
    memset(&track_cfg, 0, sizeof(track_cfg));
    track_cfg.type = TURBO_RTC_MEDIA_TRACK_AUDIO;
    track_cfg.direction = TURBO_MEDIA_DIRECTION_SENDONLY;
    track_cfg.codec = TURBO_CODEC_OPUS;
    track_cfg.audio.sample_rate = (int)t->config.sample_rate;
    track_cfg.audio.channels = 1;
    track_cfg.audio.frame_size_ms = IVR_WHIP_AUDIO_FRAME_MS;
    turbo_media_track_t *audio_track =
        turbo_peer_connection_add_track_ex(pc, &track_cfg);
    /* This send-only track owns an Opus encoder, no capture device. Activate
       it before negotiation can publish CONNECTED to another thread. */
    if (!audio_track || turbo_media_track_start(audio_track) != 0) {
        const ivr_status_t error = audio_track ? IVR_ESTATE : IVR_ENOSPC;
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return error;
    }

    char offer[TURBO_HTTP_MEDIA_MAX_SDP];
    if (turbo_peer_connection_create_offer(pc, offer, sizeof(offer)) <= 0) {
        fprintf(stderr, "[ivr_whip] start failed stage=create_offer\n");
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ESTATE;
    }

    char path[IVR_MEDIA_ID_CAPACITY * 6u + 16u];
    char *room_segment = turbo_http_media_encode_path_segment(t->room_id.data);
    char *call_segment = turbo_http_media_encode_path_segment(
        t->publisher_id[0] ? t->publisher_id : t->call_id.data);
    int path_length;
    if (!room_segment || !call_segment) {
        free(room_segment);
        free(call_segment);
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_EINVAL;
    }
    path_length = snprintf(path, sizeof(path), "/whip/%s/%s", room_segment,
                           call_segment);
    free(room_segment);
    free(call_segment);
    if (path_length < 0 || (size_t)path_length >= sizeof(path)) {
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_EINVAL;
    }
    turbo_http_media_response_t resp;
    memset(&resp, 0, sizeof(resp));
    /* Build a minimal WHIP offer from the peer connection ICE credentials and
       fingerprint (candidates go via PATCH; the SFU answers a minimal offer). */
    char offer_min[TURBO_HTTP_MEDIA_MAX_SDP];
    turbo_http_media_sdp_build_minimal_audio_offer(offer, offer_min, sizeof(offer_min),
                                      (int)t->config.sample_rate, "sendonly");
    int whip_rc = turbo_http_media_request(t->http_client, "POST", path,
                                         "application/sdp", NULL, offer_min,
                                         &resp);
    if (whip_rc != 0 ||
        resp.status != 201 || resp.location[0] == '\0' ||
        resp.etag[0] == '\0' || resp.body[0] == '\0') {
        fprintf(stderr,
                "[ivr_whip] start failed stage=post rc=%d status=%d "
                "location=%d etag=%d body=%d\n",
                whip_rc, resp.status, resp.location[0] != '\0',
                resp.etag[0] != '\0', resp.body[0] != '\0');
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ESTATE;
    }
    if (turbo_peer_connection_set_remote_description(pc, "answer",
                                                     resp.body) != 0) {
        fprintf(stderr, "[ivr_whip] start failed stage=remote_description\n");
        (void)whip_delete_session(t, resp.location);
        turbo_peer_connection_destroy(pc);
        ivr_mutex_lock(&t->lock);
        t->active = 0;
        whip_clear_call(t);
        ivr_mutex_unlock(&t->lock);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ESTATE;
    }
    /* trickle the client ICE credentials AND local candidates to the SFU
       (If-Match = ETag); WHIP keeps candidates out of the offer */
    char fragment[2048];
    char ufrag[64];
    char pwd[96];
    if (turbo_http_media_sdp_attr_value(offer, "a=ice-ufrag:", ufrag, sizeof(ufrag)) &&
        turbo_http_media_sdp_attr_value(offer, "a=ice-pwd:", pwd, sizeof(pwd))) {
        snprintf(fragment, sizeof(fragment),
                 "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\n", ufrag, pwd);
        size_t used = strlen(fragment);
        turbo_http_media_sdp_append_candidates(offer, fragment + used,
                                  sizeof(fragment) - used);
        turbo_http_media_response_t trickle;
        memset(&trickle, 0, sizeof(trickle));
        int patch_rc = turbo_http_media_request_resource(
            t->http_client, "PATCH", resp.location,
            "application/trickle-ice-sdpfrag", resp.etag, fragment,
            &trickle);
        if (patch_rc != 0 ||
            (trickle.status != 200 && trickle.status != 204)) {
            fprintf(stderr,
                    "[ivr_whip] start failed stage=trickle_request rc=%d "
                    "status=%d etag=%s\n",
                    patch_rc, trickle.status, resp.etag);
            (void)whip_delete_session(t, resp.location);
            turbo_peer_connection_destroy(pc);
            ivr_mutex_lock(&t->lock);
            t->active = 0;
            whip_clear_call(t);
            ivr_mutex_unlock(&t->lock);
            ivr_mutex_unlock(&t->lifecycle_lock);
            return IVR_ESTATE;
        }
        if (trickle.body[0] &&
            turbo_peer_connection_apply_remote_ice_sdpfrag(
                pc, trickle.body, strlen(trickle.body)) != 0) {
            fprintf(stderr,
                    "[ivr_whip] start failed stage=apply_remote_sdpfrag\n");
            (void)whip_delete_session(t, resp.location);
            turbo_peer_connection_destroy(pc);
            ivr_mutex_lock(&t->lock);
            t->active = 0;
            whip_clear_call(t);
            ivr_mutex_unlock(&t->lock);
            ivr_mutex_unlock(&t->lifecycle_lock);
            return IVR_ESTATE;
        }
    }
    ivr_mutex_lock(&t->lock);
    snprintf(t->session_location, sizeof(t->session_location), "%s",
             resp.location);
    snprintf(t->session_etag, sizeof(t->session_etag), "%s", resp.etag);
    t->pc = pc;
    t->audio_track = audio_track;
    ivr_mutex_unlock(&t->lock);
    if (ivr_thread_create(&t->poll_thread, whip_poll_thread_main, t) != 0) {
        (void)whip_stop_impl(t);
        ivr_mutex_unlock(&t->lifecycle_lock);
        return IVR_ENOSPC;
    }
    t->poll_started = 1;
    ivr_mutex_unlock(&t->lifecycle_lock);
    return IVR_OK;
}

ivr_status_t ivr_whip_transport_start(ivr_whip_transport_t *t,
                                      const ivr_call_ref_t *call) {
    return whip_transport_start_impl(t, call, 0u);
}

ivr_status_t ivr_whip_transport_start_generation(ivr_whip_transport_t *t,
                                                 const ivr_call_ref_t *call,
                                                 uint64_t attempt_generation) {
    if (attempt_generation == 0u) {
        return IVR_EINVAL;
    }
    return whip_transport_start_impl(t, call, attempt_generation);
}

int ivr_whip_transport_connected(const ivr_whip_transport_t *t) {
    if (!t) {
        return 0;
    }
    ivr_mutex_lock((ivr_mutex_t *)&t->lifecycle_lock);
    ivr_mutex_lock((ivr_mutex_t *)&t->lock);
    int connected = t->active && t->link == IVR_MEDIA_LINK_CONNECTED;
    ivr_mutex_unlock((ivr_mutex_t *)&t->lock);
    ivr_mutex_unlock((ivr_mutex_t *)&t->lifecycle_lock);
    return connected;
}

uint32_t ivr_whip_transport_ssrc(const ivr_whip_transport_t *t) {
    uint32_t ssrc = 0;

    if (!t) {
        return 0;
    }
    ivr_mutex_lock((ivr_mutex_t *)&t->lifecycle_lock);
    ivr_mutex_lock((ivr_mutex_t *)&t->lock);
    if (t->audio_track) {
        ssrc = turbo_media_track_get_ssrc(t->audio_track);
    }
    ivr_mutex_unlock((ivr_mutex_t *)&t->lock);
    ivr_mutex_unlock((ivr_mutex_t *)&t->lifecycle_lock);
    return ssrc;
}

uint64_t ivr_whip_transport_frames_sent(const ivr_whip_transport_t *t) {
    if (!t) {
        return 0;
    }
    ivr_mutex_lock((ivr_mutex_t *)&t->lifecycle_lock);
    ivr_mutex_lock((ivr_mutex_t *)&t->lock);
    uint64_t frames = t->frames_sent;
    ivr_mutex_unlock((ivr_mutex_t *)&t->lock);
    ivr_mutex_unlock((ivr_mutex_t *)&t->lifecycle_lock);
    return frames;
}

int ivr_whip_transport_send_rtp_packet(ivr_whip_transport_t *t,
                                       const uint8_t *packet, size_t length) {
    turbo_media_track_t *track;
    int ready;
    int result;
    if (!t || !packet || length < 12u) {
        return -1;
    }
    ivr_mutex_lock(&t->lifecycle_lock);
    if (t->destroying) {
        ivr_mutex_unlock(&t->lifecycle_lock);
        return -1;
    }
    ivr_mutex_lock(&t->lock);
    track = t->audio_track;
    ready = t->active && t->link == IVR_MEDIA_LINK_CONNECTED && track != NULL;
    ivr_mutex_unlock(&t->lock);
    /* IVR publishes on its locally originated WHIP audio track, including
     * explicit RTP telephone events; it has no upstream sender-clock anchor. */
    result = ready ? turbo_media_track_send_rtp_packet(track, packet, length, NULL)
                   : -1;
    ivr_mutex_unlock(&t->lifecycle_lock);
    return result;
}

void ivr_whip_transport_destroy(ivr_whip_transport_t *t) {
    if (!t) {
        return;
    }
    ivr_mutex_lock(&t->lifecycle_lock);
    t->destroying = 1;
    (void)whip_stop_impl(t);
    ivr_mutex_unlock(&t->lifecycle_lock);
    whip_clear_call(t);
    if (t->lifecycle_lock_initialized) {
        ivr_mutex_destroy(&t->lifecycle_lock);
        t->lifecycle_lock_initialized = 0;
    }
    ivr_mutex_destroy(&t->lock);
    turbo_http_media_client_destroy(t->http_client);
    free(t);
}
