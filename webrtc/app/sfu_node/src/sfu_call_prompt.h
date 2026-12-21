#ifndef TURBO_MEDIA_SFU_CALL_PROMPT_H
#define TURBO_MEDIA_SFU_CALL_PROMPT_H

#include "turbo_sfu.h"
#include "turbo_sfu_node.h"

typedef struct sfu_node_app_server_s sfu_node_app_server_t;

enum { SFU_NODE_PROMPT_PUBLISHER_UNAVAILABLE = -5 };

/* Applied before installing the receiver's packet callback. The core
   checks the actual sender identity as well as the packet's SSRC. */
int sfu_limit_receiver_source(sfu_context_t *sfu, const char *receiver_id,
                              const char *source_id);
int turbo_sfu_node_limit_receiver_source(turbo_sfu_node_t *node, const char *room_id,
                                         const char *receiver_id, const char *source_id);

/* Replace a whole audio routing matrix under the node lock. A receiver
   restricted to itself is on hold (the SFU never forwards to its sender). */
typedef struct {
    const char *receiver;
    const char *source;
} sfu_call_path_t;
int sfu_switch_call_paths(sfu_context_t *sfu, const sfu_call_path_t *paths, int count);
int turbo_sfu_node_switch_call_paths(turbo_sfu_node_t *node, const char *room_id,
                                     const sfu_call_path_t *paths, int count);
int sfu_node_app_switch_call_paths(sfu_node_app_server_t *server, const char *room_id,
                                  const sfu_call_path_t *paths, int count);

/* The HTTP grant owner resolves the authorized publisher before creating
   this WHEP session. The media command borrows these IDs until return. */
int sfu_node_app_create_prompt_receiver(sfu_node_app_server_t *server, const char *room_id,
                                        const char *receiver_id, const char *session_id,
                                        const char *publisher_id);

#endif
