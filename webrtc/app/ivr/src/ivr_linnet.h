#ifndef TURBO_MEDIA_IVR_LINNET_H
#define TURBO_MEDIA_IVR_LINNET_H

#include <stdint.h>
#include <stddef.h>

typedef struct ivr_linnet ivr_linnet_t;
typedef struct ivr_linnet_stream ivr_linnet_stream_t;

/* Owned by the Worker until all playback threads have joined. */
ivr_linnet_t *ivr_linnet_create(const char *weights, const char *tokenizer, const char *voice);
void ivr_linnet_destroy(ivr_linnet_t *engine);

/* Each playback thread creates, steps and frees its own inference session.
   The model is borrowed; text is consumed synchronously by open. */
ivr_linnet_stream_t *ivr_linnet_open(ivr_linnet_t *engine, const char *text, uint32_t rate);
void ivr_linnet_close(ivr_linnet_stream_t *stream);
/* Pull one mono S16 frame. Returns 1 for a full frame, 0 at EOS, -1 on error. */
int ivr_linnet_read(ivr_linnet_stream_t *stream, int16_t *frame, size_t samples);

#endif
