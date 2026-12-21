#ifndef TURBO_SIP_GATEWAY_H
#define TURBO_SIP_GATEWAY_H

#include <core/vstr.h>
#include <stdint.h>

typedef struct sip_gateway sip_gateway;

enum { GATEWAY_MAX_CALLS = 4 };

typedef enum gateway_event_type {
    GATEWAY_INCOMING,
    GATEWAY_ANSWER,
    GATEWAY_RINGING,
    GATEWAY_CONNECTED,
    GATEWAY_DTMF,
    GATEWAY_ENDED
} gateway_event_type;

typedef enum gateway_trunk_codec {
    GATEWAY_TRUNK_PCMU,
    GATEWAY_TRUNK_PCMA
} gateway_trunk_codec;

typedef struct gateway_event {
    gateway_event_type type;
    uint64_t browser_id;
    uint64_t call_id;
    int sip_code;
    vstr sdp;
    char digit;
    vstr caller_number;
    vstr caller_name;
    int caller_restricted;
} gateway_event;

typedef struct gateway_trunk_tls_config {
    const char *cert;
    const char *key;
    const char *ca;
    const char *peer_name;
    const char *peer_sha256;
    const char *version;
} gateway_trunk_tls_config;

/* Zero initialization selects direct browser routing. Desk ingress requires
 * one distinct, pre-signed room.call.control identity per media slot.
 * caller_lookup=1 requires room.call.sip on each token and the RoomService
 * customer directory. Withheld or unsupported caller IDs stay anonymous.
 * Borrowed for the gateway lifetime, like the other configuration strings. */
typedef struct gateway_desk_config {
    const char *control_url;
    const char *sfu_url;
    const char *room;
    const char *participant[GATEWAY_MAX_CALLS];
    const char *token[GATEWAY_MAX_CALLS];
    int caller_lookup;
} gateway_desk_config;

typedef struct gateway_config {
    const char *sip_host;
    uint16_t sip_port;
    const char *trunk_host;
    uint16_t trunk_port;
    uint16_t rtp_port;
    unsigned call_capacity;
    gateway_trunk_codec trunk_codec;
    int enable_video;
    int require_sdes;
    gateway_trunk_tls_config trunk_tls;
    const char *did;
    const char *dial_number;
    const char *stun_server;
    const char *turn_server;
    void (*event)(void *user, const gateway_event *event);
    void *user;
    gateway_desk_config desk;
} gateway_config;

/* The config strings and callback context are borrowed until destroy.
 * All functions run on one external owner. Events borrow their data and
 * may not re-enter the gateway. */
sip_gateway *gateway_create(const gateway_config *config);
uint16_t gateway_sip_port(const sip_gateway *gateway);
int gateway_poll(sip_gateway *gateway);
int gateway_set_session(sip_gateway *gateway, uint64_t browser_id, int available);
int gateway_dial(sip_gateway *gateway, uint64_t browser_id, vstr number, vstr offer, uint64_t *call_id);
int gateway_accept(sip_gateway *gateway, uint64_t browser_id, uint64_t id, vstr offer);
int gateway_hangup(sip_gateway *gateway, uint64_t browser_id, uint64_t id);
int gateway_dtmf(sip_gateway *gateway, uint64_t browser_id, uint64_t id, char digit);
void gateway_shutdown(sip_gateway *gateway);
int gateway_idle(const sip_gateway *gateway);
int gateway_destroy(sip_gateway *gateway);

#endif
