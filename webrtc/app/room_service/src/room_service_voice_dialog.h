#ifndef TURBO_MEDIA_ROOM_SERVICE_VOICE_DIALOG_H
#define TURBO_MEDIA_ROOM_SERVICE_VOICE_DIALOG_H

#include <ccxml/ccxml.h>

typedef struct room_voice_store room_voice_store_t;
typedef struct room_voice_dialog room_voice_dialog_t;

/* The HTTP action owner serializes every call below. The immutable document
   store outlives all call dialogs. Destroy a dialog after closing its CCXML. */
room_voice_store_t *room_voice_store_create(const char *path, size_t call_capacity,
                                           bool worker_prompts);
void room_voice_store_destroy(room_voice_store_t *store);

room_voice_dialog_t *room_voice_dialog_create(room_voice_store_t *store,
                                              const char *connection_id,
                                              ccxml_session_config *ccxml);
void room_voice_dialog_destroy(room_voice_dialog_t *dialog);

/* Any returned event borrows dialog storage through the next progress call. */
ccxml_status room_voice_dialog_progress(room_voice_dialog_t *dialog, ccxml_event *event,
                                        bool *progressed);
uint32_t room_voice_dialog_input_generation(const room_voice_dialog_t *dialog);
/* Borrow the normalized English label for one active menu choice.
   NULL ends iteration. An empty label denotes a keypad-only choice. */
const char *room_voice_dialog_choice(const room_voice_dialog_t *dialog, size_t index,
                                     char *digit);
vxml_status room_voice_dialog_submit_digit(room_voice_dialog_t *dialog,
                                           uint32_t generation, char digit);

/* Views are borrowed from the live dialog. The action owner submits at most
   one play command, which is retired by the matching terminal outcome. */
const char *room_voice_dialog_pending_prompt(const room_voice_dialog_t *dialog,
                                             uint64_t *generation);
vxml_status room_voice_dialog_complete_prompt(room_voice_dialog_t *dialog,
                                               uint64_t generation, bool played);

#endif
