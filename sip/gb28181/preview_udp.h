#ifndef TURBO_MEDIA_GB28181_PREVIEW_UDP_H
#define TURBO_MEDIA_GB28181_PREVIEW_UDP_H

#include "preview_media.h"
#include <cnet/cnet.h>

typedef struct gb28181_preview_udp gb28181_preview_udp_t;

enum { GB28181_PREVIEW_UDP_BACKPRESSURE = 1 };

typedef struct gb28181_preview_udp_config {
    native_io_backend_kind backend;
    const char* address;
    uint16_t port;             /* An even local RTP port, or zero to select a pair. */
    size_t max_au_bytes;
    size_t mtu;                /* Maximum outbound RTP datagram bytes, including headers. */
    unsigned send_capacity;    /* Maximum outstanding RTP sends, from 1 to 4096. */
    uint16_t first_sequence;
    uint32_t receiver_ssrc;    /* Local RTCP SSRC on a receive leg. */
    gb28181_preview_frame_cb receive;
    void* context;
} gb28181_preview_udp_config_t;

/* Bind before generating SDP. A single non-overlapping owner drives an entire
 * leg including callbacks. Native transport errors are returned unchanged.
 * In the event of an incomplete rollback, out contains a leg to close. */
int gb28181_preview_udp_bind(const gb28181_preview_udp_config_t* config,
                             gb28181_preview_udp_t** out, uint16_t* port);

/* Match the bound local address/port and the admitted remote IPv4 endpoint.
 * Directions, payload type and SSRC must agree. A start failure after receive
 * admission puts the leg into closing state. Send only after SIP confirms the
 * dialog; the host stops the leg on BYE, rejection or cancellation. */
int gb28181_preview_udp_start(gb28181_preview_udp_t* leg, const gb28181_live_sdp_t* local,
                              const gb28181_live_sdp_t* remote);
/* A full send-slot reservation returns GB28181_PREVIEW_UDP_BACKPRESSURE
 * before emitting any packet. The caller may poll and retry that unit.
 * Other nonzero results must not cause a retry of a partially sent unit. */
int gb28181_preview_udp_send(gb28181_preview_udp_t* leg, const gb28181_preview_frame_t* frame);
int gb28181_preview_udp_poll(gb28181_preview_udp_t* leg, uint64_t now_ms);

/* Stop both sockets and drain admitted datagrams before releasing callbacks.
 * If *leg stays non-NULL, retry close. Never call from an observer callback. */
int gb28181_preview_udp_close(gb28181_preview_udp_t** leg, uint32_t timeout_ms);

#endif
