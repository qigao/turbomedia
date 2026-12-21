/**
 * @file server.h
 * @brief SFU node application wrapper
 */
#ifndef TURBO_SFU_NODE_APP_SERVER_H
#define TURBO_SFU_NODE_APP_SERVER_H

#include <signal.h>
#include "sfu_node/config.h"
#include "turbo_sfu_node.h"
#include "turbo_media_revocation.h"
#include "turbo_media_tenant_quota.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sfu_node_app_server_s sfu_node_app_server_t;

#define SFU_NODE_MEDIA_SESSION_NOT_FOUND (-2)
#define SFU_NODE_MEDIA_SESSION_PRECONDITION_FAILED (-3)
#define SFU_NODE_MEDIA_SESSION_TERMINAL (-4)

typedef enum {
    SFU_NODE_MEDIA_RESOURCE_NONE = 0, /* Management-owned, not an HTTP resource. */
    SFU_NODE_MEDIA_RESOURCE_WHIP = 1,
    SFU_NODE_MEDIA_RESOURCE_WHEP = 2
} sfu_node_media_resource_kind_t;

sfu_node_app_server_t *sfu_node_app_server_create(const sfu_node_app_config_t *config);
int sfu_node_app_server_start(sfu_node_app_server_t *server);
int sfu_node_app_server_ensure_webrtc_worker(sfu_node_app_server_t *server);
/* Run until the server stops or the CLI sets its borrowed stop flag. */
int sfu_node_app_server_run(sfu_node_app_server_t *server,
    const volatile sig_atomic_t *stop_requested);
void sfu_node_app_server_stop(sfu_node_app_server_t *server);
void sfu_node_app_server_destroy(sfu_node_app_server_t *server);
turbo_sfu_node_t *sfu_node_app_server_get_node(sfu_node_app_server_t *server);
void sfu_node_app_server_lock_node(sfu_node_app_server_t *server);
void sfu_node_app_server_unlock_node(sfu_node_app_server_t *server);
const sfu_node_app_config_t *sfu_node_app_server_get_config(sfu_node_app_server_t *server);

int sfu_node_app_server_dynamic_revocation_enabled(
    sfu_node_app_server_t *server);
turbo_media_auth_revocation_status_t
sfu_node_app_server_revocation_check(
    void *context, const uint8_t *sha256, size_t sha256_size);
turbo_media_revocation_apply_result_t
sfu_node_app_server_apply_revocation_snapshot(
    sfu_node_app_server_t *server, uint64_t epoch, uint64_t sequence,
    const char *const *sha256_hex, size_t count);
turbo_media_revocation_apply_result_t
sfu_node_app_server_apply_revocation(
    sfu_node_app_server_t *server, uint64_t epoch, uint64_t sequence,
    const char *sha256_hex);
int sfu_node_app_server_get_revocation_status(
    sfu_node_app_server_t *server, int *out_synchronized,
    uint64_t *out_epoch, uint64_t *out_sequence, size_t *out_count);

int sfu_node_app_server_tenant_quota_enabled(
    sfu_node_app_server_t *server);
turbo_media_tenant_quota_apply_result_t
sfu_node_app_server_apply_tenant_quota_snapshot(
    sfu_node_app_server_t *server, const char *node_id,
    uint64_t epoch, uint64_t sequence,
    const turbo_media_tenant_quota_lease_t *leases,
    size_t lease_count);
turbo_media_tenant_quota_apply_result_t
sfu_node_app_server_apply_tenant_quota_update(
    sfu_node_app_server_t *server, const char *node_id,
    uint64_t epoch, uint64_t sequence,
    const turbo_media_tenant_quota_lease_t *lease);
int sfu_node_app_server_get_tenant_quota_status(
    sfu_node_app_server_t *server, int *out_synchronized,
    uint64_t *out_epoch, uint64_t *out_sequence,
    size_t *out_lease_count);
turbo_media_tenant_quota_reserve_result_t
sfu_node_app_server_tenant_quota_reserve(
    sfu_node_app_server_t *server, const char *tenant_id,
    turbo_media_tenant_quota_resource_t resource,
    uint32_t amount, uint64_t now_unix_ms);
int sfu_node_app_server_tenant_quota_release(
    sfu_node_app_server_t *server, const char *tenant_id,
    turbo_media_tenant_quota_resource_t resource,
    uint32_t amount);
int sfu_node_app_server_set_draining(sfu_node_app_server_t *server, int draining);
int sfu_node_app_server_is_draining(sfu_node_app_server_t *server);
void sfu_node_app_server_poll_webrtc(sfu_node_app_server_t *server);
int sfu_node_app_server_create_webrtc_session(sfu_node_app_server_t *server,
                                              const char *room_id,
                                              const char *participant_id,
                                              const char *session_id);
int sfu_node_app_server_create_owned_media_session(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind);
int sfu_node_app_server_remove_webrtc_session(sfu_node_app_server_t *server,
                                              const char *room_id,
                                              const char *session_id);
int sfu_node_app_server_disconnect_media_participant(
    sfu_node_app_server_t *server, const char *room_id,
    const char *participant_id);
int sfu_node_app_server_remove_room_webrtc_sessions(sfu_node_app_server_t *server,
                                                    const char *room_id);
int sfu_node_app_server_set_remote_offer(sfu_node_app_server_t *server,
                                         const char *room_id,
                                         const char *session_id,
                                         const char *sdp);
int sfu_node_app_server_add_remote_ice_candidate(sfu_node_app_server_t *server,
                                                 const char *room_id,
                                                 const char *session_id,
                                                 const char *candidate);
char *sfu_node_app_server_copy_local_answer(sfu_node_app_server_t *server,
                                            const char *room_id,
                                            const char *participant_id,
                                            const char *session_id);
int sfu_node_app_server_get_media_session_version(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind, uint64_t *version_out);
int sfu_node_app_server_apply_remote_ice_sdpfrag(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind,
    uint64_t expected_version, const char *sdpfrag,
    size_t sdpfrag_len, char *local_sdpfrag_out,
    size_t local_sdpfrag_capacity, uint64_t *version_out);
int sfu_node_app_server_remove_media_session(
    sfu_node_app_server_t *server, const char *room_id, const char *participant_id,
    const char *session_id, sfu_node_media_resource_kind_t kind);
int sfu_node_app_server_register_published_track(sfu_node_app_server_t *server,
                                                 const char *room_id,
                                                 const char *participant_id,
                                                 const char *track_id,
                                                 uint32_t main_ssrc,
                                                 const uint32_t *layer_ssrcs,
                                                 int layer_count,
                                                 turbo_room_track_kind_t kind,
                                                 const char *codec_name);
int sfu_node_app_server_unregister_published_track(sfu_node_app_server_t *server,
                                                   const char *room_id,
                                                   const char *track_id);
int sfu_node_app_server_set_track_subscription(sfu_node_app_server_t *server,
                                               const char *room_id,
                                               const char *receiver_participant_id,
                                               const char *track_id,
                                               int enabled,
                                               turbo_room_video_layer_t max_layer);
int sfu_node_app_server_apply_track_subscription(
    sfu_node_app_server_t *server, const char *room_id,
    const turbo_sfu_node_track_subscription_t *subscription);
int sfu_node_app_server_start_recording(sfu_node_app_server_t *server,
                                        const char *room_id,
                                        const char *recording_id,
                                        const char *mode);
int sfu_node_app_server_stop_recording(sfu_node_app_server_t *server,
                                       const char *room_id);
void sfu_node_app_server_clear_room_runtime(sfu_node_app_server_t *server,
                                            const char *room_id);
char *sfu_node_app_server_build_webrtc_session_json(sfu_node_app_server_t *server,
                                                    const char *room_id,
                                                    const char *session_id);
char *sfu_node_app_server_build_recording_status_json(sfu_node_app_server_t *server,
                                                      const char *room_id);

#ifdef __cplusplus
}
#endif

#endif /* TURBO_SFU_NODE_APP_SERVER_H */
