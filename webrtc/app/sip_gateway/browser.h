#ifndef TURBO_SIP_GATEWAY_BROWSER_H
#define TURBO_SIP_GATEWAY_BROWSER_H

#include "gateway.h"
#include <cnet/cnet.h>

typedef struct gateway_browser gateway_browser;

typedef struct gateway_browser_config {
    const char *host;
    uint16_t port;
    const char *origin;
    const char *token;
    const char *cert;
    const char *key;
    cnet_tls_security_profile tls_profile;
} gateway_browser_config;

gateway_browser *gateway_browser_start(const gateway_browser_config *config);
uint16_t gateway_browser_port(gateway_browser *browser);
int gateway_browser_poll(gateway_browser *browser, sip_gateway *gateway);
void gateway_browser_event(void *user, const gateway_event *event);
int gateway_browser_close(gateway_browser *browser);

#endif
