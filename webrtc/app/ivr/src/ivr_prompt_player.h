#ifndef TURBO_MEDIA_IVR_PROMPT_PLAYER_H
#define TURBO_MEDIA_IVR_PROMPT_PLAYER_H

#include "ivr_whip_transport.h"

typedef struct ivr_prompt_player ivr_prompt_player_t;
struct ivr_linnet;
enum { IVR_PROMPT_MAX_SECONDS = 15 };

typedef enum {
    IVR_PROMPT_FINISHED,
    IVR_PROMPT_CANCELLED,
    IVR_PROMPT_TRANSPORT_FAILED,
    IVR_PROMPT_SYNTHESIS_FAILED
} ivr_prompt_outcome_t;

typedef struct {
    const char *asset_directory;
    uint32_t sample_rate;
    ivr_media_transport_t transport;
    ivr_call_ref_t call;
    void (*on_complete)(void *context, const ivr_call_ref_t *call, uint64_t operation_generation,
                        ivr_prompt_outcome_t outcome, size_t frames_sent);
    void *context;
    struct ivr_linnet *tts; /* Optional, borrowed until the player joins. */
} ivr_prompt_player_config_t;

int ivr_prompt_sample_rate_valid(uint32_t sample_rate);

/* The asset directory, call views, transport and callback context outlive
   the player. Callbacks run on the playback thread and must not reenter it. */
ivr_status_t ivr_prompt_player_create(const ivr_prompt_player_config_t *config,
                                      ivr_prompt_player_t **out);
/* Admit a bounded "prompt:<id>" WAV or "text:<English>" request. On success
   the player owns the decoded PCM or a copy of the text until completion. */
ivr_status_t ivr_prompt_player_start(ivr_prompt_player_t *player, uint64_t operation_generation,
                                     uint64_t deadline_ms, const ivr_bytes_view_t *resource);
/* Disable admission, cancel playback and join before the transport restarts. */
void ivr_prompt_player_suspend(ivr_prompt_player_t *player);
void ivr_prompt_player_resume(ivr_prompt_player_t *player);
void ivr_prompt_player_destroy(ivr_prompt_player_t *player);

#endif
