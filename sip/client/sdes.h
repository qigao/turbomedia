#ifndef TURBO_SIP_SDES_H
#define TURBO_SIP_SDES_H

#include "turbo_sip_client.h"

#define SIP_SDES_PROFILE "RTP/SAVP"

enum { SIP_SDES_MAX_ATTRIBUTES = 16 };

typedef struct sip_sdes_key {
    unsigned tag;
    uint8_t bytes[TURBO_SIP_SDES_KEY_BYTES];
} sip_sdes_key;

typedef struct sip_sdes_offer {
    sip_sdes_key selected;
    unsigned tags[SIP_SDES_MAX_ATTRIBUTES];
    unsigned count;
} sip_sdes_offer;

int sip_sdes_read(void *context, int media, const char *value, size_t size);
int sip_sdes_write(void *context, int media, char *buffer, size_t size);

#endif
