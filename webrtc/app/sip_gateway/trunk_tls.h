#ifndef TURBO_SIP_GATEWAY_TRUNK_TLS_H
#define TURBO_SIP_GATEWAY_TRUNK_TLS_H

#include "gateway.h"
#include "turbo_sip_client.h"

#include <cnet/cnet.h>

typedef struct gateway_trunk_tls gateway_trunk_tls;

/* One gateway owner drives admission, framing, sends and cleanup. */
gateway_trunk_tls *gateway_trunk_tls_open(const gateway_config *config,
    const cnet_datagram_peer *peer, native_io_backend_kind backend, uint16_t *port);
int gateway_trunk_tls_poll(gateway_trunk_tls *trunk, turbo_sip_client_t *client);
int gateway_trunk_tls_ready(const gateway_trunk_tls *trunk);
int gateway_trunk_tls_send(gateway_trunk_tls *trunk, uint64_t route, const void *packet, size_t bytes);
void gateway_trunk_tls_stop_admission(gateway_trunk_tls *trunk);
int gateway_trunk_tls_close(gateway_trunk_tls *trunk);

#endif
