#ifndef TURBO_MEDIA_GB28181_DEVICE_H
#define TURBO_MEDIA_GB28181_DEVICE_H

#include "gb28181.h"
#include "sip-registration.h"

typedef struct gb28181_device gb28181_device_t;

typedef struct gb28181_device_config {
    sip_registration_config_t registration;
    uint32_t heartbeat_interval_ms;
    const gb28181_channel_t* channels;
    size_t channel_count;
} gb28181_device_config_t;

typedef struct gb28181_device_status {
    sip_registration_status_t registration;
    int heartbeat_code; /* Latest final SIP code, or 0 before a reply. */
    int heartbeat_error; /* Negative local send error, or 0. */
    int catalog_code;
    int catalog_error;
} gb28181_device_status_t;

/* Copies configuration, including the catalog. The address of record and the
 * registrar are SIP URIs with 20-digit GB device and platform IDs respectively.
 * Serialize calls on the SIP receive owner. The agent and admitted upstream
 * transport context must outlive destroy. No transport callback may reenter
 * the agent. See sip_registration_config_t for credentials and Contact. */
gb28181_device_t* gb28181_device_create(const gb28181_device_config_t* config);
int gb28181_device_poll(gb28181_device_t* device, uint64_t now_ms, gb28181_device_status_t* status);

/* Call on an already admitted upstream SIP peer inside its MESSAGE callback.
 * Accepts one Catalog query at a time. Pages are sent from poll, after the
 * callback returns. Incoming request data is borrowed only during the call. */
int gb28181_device_reply_message(gb28181_device_t* device, const struct sip_message_t* request,
                                 struct sip_uas_transaction_t* transaction, void* context);

/* Continue polling after unregister until its SIP result. Destroy drains
 * local UAC transactions and is safe before the independently owned agent. */
int gb28181_device_unregister(gb28181_device_t* device);
void gb28181_device_destroy(gb28181_device_t* device);

#endif
