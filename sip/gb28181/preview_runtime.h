#ifndef TURBO_MEDIA_GB28181_PREVIEW_RUNTIME_H
#define TURBO_MEDIA_GB28181_PREVIEW_RUNTIME_H

#include "preview_udp.h"
#include <turbo_media_server.h>

typedef struct gb28181_preview_runtime_player gb28181_preview_runtime_player_t;
typedef struct gb28181_preview_runtime_rtp_publisher gb28181_preview_runtime_rtp_publisher_t;

/* Non-colliding transport/send errors returned by gb28181_preview_runtime_send
 * alongside TURBO_MEDIA_OK (0), GB28181_PREVIEW_UDP_BACKPRESSURE (1), and
 * TURBO_MEDIA_ERR_* (-1..-7). */
enum {
    GB28181_PREVIEW_RUNTIME_ERR_FRAME_TOO_LARGE = -1001,
    GB28181_PREVIEW_RUNTIME_ERR_TRANSPORT = -1002
};

/* Publish an Annex B H.264 / 90000 track through ServerRuntime. Use the
 * ordinary protocol session close after stopping the UDP receive callback. */
int gb28181_preview_runtime_open_publisher(turbo_media_server_runtime_t* runtime,
                                           const turbo_media_source_key_t* key,
                                           turbo_media_protocol_session_t** publisher);

/* Use as the UDP receive callback with the publisher as context. The frame
 * is consumed synchronously via ServerRuntime, on the non-runtime owner. */
int gb28181_preview_runtime_publish(void* publisher, const gb28181_preview_frame_t* frame);

/* Open a Runtime source of complete H.264 RTP packets for StreamGraph's
 * media.runtime_source. The caller supplies the output RTP identity. */
int gb28181_preview_runtime_open_rtp_publisher(turbo_media_server_runtime_t* runtime,
    const turbo_media_source_key_t* key, uint32_t ssrc, uint16_t initial_sequence,
    gb28181_preview_runtime_rtp_publisher_t** out);

/* UDP receive callback. Synchronously packetizes one Annex B access unit,
 * using the low 32 bits of its 90 kHz PTS. Returns TURBO_MEDIA_OK or a
 * TURBO_MEDIA_ERR_* error. A failure terminates the receive leg and can leave
 * a packet prefix published. Close after the UDP leg is quiescent. */
int gb28181_preview_runtime_publish_rtp(void* context, const gb28181_preview_frame_t* frame);
void gb28181_preview_runtime_close_rtp_publisher(gb28181_preview_runtime_rtp_publisher_t* publisher);

/* Subscribe to an explicitly selected Annex B H.264 / 90000 track. The
 * source owner fills one preallocated frame slot per subscription. A full
 * slot retires that subscription with TURBO_MEDIA_ERR_FULL. No RTP packet
 * input or codec-private-data conversion is inferred from track metadata. */
int gb28181_preview_runtime_open_player(turbo_media_server_runtime_t* runtime,
                                        const turbo_media_source_key_t* key, int track_id,
                                        size_t max_au_bytes, gb28181_preview_runtime_player_t** out);

/* Call from the UDP owner after progressing the leg. An AU stays pending
 * only on GB28181_PREVIEW_UDP_BACKPRESSURE. The leg is borrowed.
 * Returns:
 * - TURBO_MEDIA_OK (0): no frame pending, frame sent, or pre-IDR delta skipped.
 * - GB28181_PREVIEW_UDP_BACKPRESSURE (1): retry after polling the UDP leg.
 * - TURBO_MEDIA_ERR_SOURCE_ENDED (-7): clean source EOF after draining any
 *   buffered final frame.
 * - Other TURBO_MEDIA_ERR_* (-1..-6): invalid arguments, allocation failure, or
 *   subscription terminal failure (such as TURBO_MEDIA_ERR_FULL).
 * - GB28181_PREVIEW_RUNTIME_ERR_FRAME_TOO_LARGE (-1001): AU exceeds UDP leg
 *   capacity (-E2BIG).
 * - GB28181_PREVIEW_RUNTIME_ERR_TRANSPORT (-1002): other UDP send/leg error. */
int gb28181_preview_runtime_send(gb28181_preview_runtime_player_t* player,
                                 gb28181_preview_udp_t* leg);
void gb28181_preview_runtime_close_player(gb28181_preview_runtime_player_t* player);

#endif
