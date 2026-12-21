#ifndef TURBO_MEDIA_ROOM_SERVICE_CALL_MEDIA_H
#define TURBO_MEDIA_ROOM_SERVICE_CALL_MEDIA_H

#include "room_service/server.h"
#include "room_service/http_api.h"
#include "ivr_control_adapter.h"

#define ROOM_SERVICE_SFU_CONTROL_URL_MAX 512

enum { ROOM_SERVICE_CALL_MEDIA_REJECTED = -2 };

/* Resolve the assigned node once and retain this exact route for revocation. */
int room_service_resolve_call_media_route(room_service_app_server_t *server,
                                          const char *room_id,
                                          char url[ROOM_SERVICE_SFU_CONTROL_URL_MAX]);

int room_service_switch_call_media(room_service_app_server_t *server, const char *url,
                                   const char *receiver, const char *subject);

int room_service_update_call_media_grant(room_service_app_server_t *server,
                                        const char *url, const char *room_id,
                                        const char *participant_id,
                                        const char *subject, int bind,
                                        const char *prompt_grant_id);

ivr_control_media_observer_ops_t room_service_prompt_observer(room_service_http_api_t *api);

#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
bool room_test_prompt_response(const ivr_media_command_t *command,
                               ivr_control_media_observer_ops_t observer, ivr_status_t *status);
#endif

/* Returns 1 when an active, non-ending CCXML prompt leg owns this IVR dialog,
   0 otherwise. Safe to call from the IVR control inventory callback. */
int room_service_http_api_owns_ivr_dialog(
    room_service_http_api_t *api, const char *room_id, const char *call_id,
    uint64_t call_generation, const char *provider_session_id,
    const char *dialog_id);

int room_service_app_server_get_ivr_worker_snapshot(
    room_service_app_server_t *server, const char *worker_id,
    ivr_control_worker_snapshot_t *out);

#endif
