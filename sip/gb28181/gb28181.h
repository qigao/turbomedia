#ifndef TURBO_MEDIA_GB28181_H
#define TURBO_MEDIA_GB28181_H

#include <core/tstr.h>
#include "sip-uac.h"
#include <stdint.h>

enum {
    GB28181_ID_LENGTH = 20,
    GB28181_CATALOG_PAGE_ITEMS = 16,
    GB28181_CHANNEL_NAME_BYTES = 128,
    GB28181_BODY_BYTES = 3072
};

typedef enum gb28181_command {
    GB28181_KEEPALIVE,
    GB28181_CATALOG_QUERY,
    GB28181_CATALOG_RESPONSE
} gb28181_command_t;

typedef struct gb28181_channel {
    char id[GB28181_ID_LENGTH + 1];
    char name[GB28181_CHANNEL_NAME_BYTES]; /* UTF-8 */
    int online;
} gb28181_channel_t;

typedef struct gb28181_manscdp {
    gb28181_command_t command;
    uint32_t serial;
    char device_id[GB28181_ID_LENGTH + 1];
    uint32_t total;
    unsigned count;
    gb28181_channel_t channels[GB28181_CATALOG_PAGE_ITEMS];
} gb28181_manscdp_t;

/* Both decoders commit the output only on success. Encoders return a tstr
 * owned by the caller. Errors are negative errno values. */
int gb28181_manscdp_parse(vstr body, gb28181_manscdp_t* message);
int gb28181_manscdp_write(const gb28181_manscdp_t* message, tstr* body);

typedef struct gb28181_live_sdp {
    char device_id[GB28181_ID_LENGTH + 1];
    char address[16];
    uint16_t port;
    uint8_t payload_type;
    uint32_t ssrc;
    int send_only;
} gb28181_live_sdp_t;

typedef struct gb28181_live_subject {
    char channel_id[GB28181_ID_LENGTH + 1];
    char receiver_id[GB28181_ID_LENGTH + 1];
    uint32_t sender_stream;
    uint32_t receiver_stream;
} gb28181_live_subject_t;

int gb28181_live_sdp_parse(vstr body, gb28181_live_sdp_t* sdp);
/* Parse a unicast IPv4 address and nonzero port in address:port form. */
int gb28181_live_endpoint_parse(vstr text, uint8_t address[4], uint16_t* port);
int gb28181_live_sdp_write(const gb28181_live_sdp_t* sdp, tstr* body);

/* These functions use the SIP agent's existing transaction ownership and
 * callback contract. The caller owns *transaction on success and must release
 * it. Transport context must outlive transaction callbacks. */
int gb28181_send_message(struct sip_agent_t* agent, const char* from, const char* to,
                         const gb28181_manscdp_t* message, sip_uac_onreply onreply,
                         void* context, struct sip_transport_t* transport, void* route,
                         struct sip_uac_transaction_t** transaction);
int gb28181_read_message(const struct sip_message_t* request, gb28181_manscdp_t* message);
/* Check the admitted peer and authorize subject.channel_id before answering. */
int gb28181_read_invite(const struct sip_message_t* request, gb28181_live_subject_t* subject,
                        gb28181_live_sdp_t* offer);
int gb28181_read_answer(const struct sip_message_t* reply, const gb28181_live_sdp_t* offer,
                        gb28181_live_sdp_t* answer);
int gb28181_send_invite(struct sip_agent_t* agent, const char* from, const char* to,
                        const char* channel_id, const gb28181_live_sdp_t* offer,
                        sip_uac_oninvite onreply, void* context, struct sip_transport_t* transport,
                        void* route, struct sip_uac_transaction_t** transaction);
int gb28181_reply_invite(struct sip_uas_transaction_t* transaction,
                         const gb28181_live_sdp_t* offer, const gb28181_live_sdp_t* answer,
                         void* context);

#endif
