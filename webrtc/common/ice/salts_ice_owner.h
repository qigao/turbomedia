#ifndef TURBO_MEDIA_SALTS_ICE_OWNER_H
#define TURBO_MEDIA_SALTS_ICE_OWNER_H

#include <errno.h>
#include <ice/salts_ice.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct turbo_ice_owner_s turbo_ice_owner_t;

enum {
    TURBO_ICE_OWNER_SEND_CAPACITY = 32,
    TURBO_ICE_OWNER_MAX_DATAGRAM_BYTES = 2048
};

/* Returned by turbo_ice_owner_send_async/tracked when the send ring is full.
 * 0 = accepted/sent, -EAGAIN = full (transient backpressure), -1 = fatal/closed/invalid. */
#define TURBO_ICE_OWNER_ERR_FULL (-EAGAIN)

turbo_ice_owner_t *turbo_ice_owner_create(
    const ice_config_t *config, const ice_callbacks_t *callbacks);
void turbo_ice_owner_close(turbo_ice_owner_t *owner);
/* Close, detach callbacks, settle accepted sends and join the ICE owner.
 * External lifetime owner only, after synchronous command producers join.
 * Cached observations remain valid until destroy releases the allocation. */
void turbo_ice_owner_stop(turbo_ice_owner_t *owner);
void turbo_ice_owner_destroy(turbo_ice_owner_t *owner);

int turbo_ice_owner_get_local_credentials(
    turbo_ice_owner_t *owner, char *ufrag, size_t ufrag_len,
    char *pwd, size_t pwd_len);
typedef struct {
    char ufrag[32];
    char pwd[64];
} turbo_ice_credentials_t;

/* Borrow all inputs until this owner transaction returns. Local credential
 * output, when requested, is captured on the same owner after commit. */
int turbo_ice_owner_apply_remote_ice(
    turbo_ice_owner_t *owner, const char *ufrag, const char *pwd, int restart,
    ice_admission_role_t role, const char *const *candidates,
    size_t candidate_count, int end_of_candidates,
    turbo_ice_credentials_t *local);
int turbo_ice_owner_restart(
    turbo_ice_owner_t *owner, const ice_restart_options_t *options);
int turbo_ice_owner_gather_candidates(turbo_ice_owner_t *owner);
int turbo_ice_owner_start_checks(turbo_ice_owner_t *owner);
int turbo_ice_owner_send(
    turbo_ice_owner_t *owner, const void *data, size_t len);
int turbo_ice_owner_send_async(
    turbo_ice_owner_t *owner, const void *data, size_t len);
int turbo_ice_owner_send_tracked(void *owner, const void *data, size_t len,
                                 void (*done)(void *, int), void *operation);
ice_state_t turbo_ice_owner_get_state(turbo_ice_owner_t *owner);
typedef enum {
    TURBO_ICE_PATH_MEASURED = 0,
    TURBO_ICE_PATH_UNMEASURED = -1,
    TURBO_ICE_PATH_UNAVAILABLE = -2
} turbo_ice_path_status_t;

/* One mutex-protected snapshot of path availability and RTT freshness.
 * UNMEASURED means a selected connected path without a fresh sample;
 * UNAVAILABLE means no usable path (including a path-changing command).
 * Caller retains owner lifetime. Output is written only when MEASURED. */
turbo_ice_path_status_t turbo_ice_owner_get_path_rtt(
    turbo_ice_owner_t *owner, ice_path_rtt_t *out);
ice_gathering_state_t turbo_ice_owner_get_gathering_state(
    turbo_ice_owner_t *owner);
int turbo_ice_owner_get_local_candidate_count(turbo_ice_owner_t *owner);
int turbo_ice_owner_get_local_candidate(
    turbo_ice_owner_t *owner, int index, ice_candidate_t *candidate);
int turbo_ice_owner_set_allow_loopback(turbo_ice_owner_t *owner, int allow);

#ifdef __cplusplus
}
#endif

#endif
