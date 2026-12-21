#include "device.h"
#include "registry.h"
#include "sip-message.h"
#include "sip-uas.h"
#include "wire.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>

/* Three names at six XML bytes per input byte fit the body with room for
 * all element tags and numeric fields, even if every name needs escaping. */
enum { DEVICE_PAGE_ITEMS = 3, DEVICE_URI_BYTES = 255 };

struct gb28181_device {
    sip_registration_t* registration;
    struct sip_agent_t* agent;
    struct sip_transport_t transport;
    void* route;
    tstr address;
    tstr upstream;
    char id[GB28181_ID_LENGTH + 1];
    char upstream_id[GB28181_ID_LENGTH + 1];
    gb28181_channel_t channels[GB28181_MAX_CHANNELS];
    unsigned count;
    struct sip_uac_transaction_t* active;
    gb28181_command_t active_command;
    _Atomic int final_code;
    gb28181_device_status_t status;
    uint32_t heartbeat_interval;
    uint32_t heartbeat_serial;
    uint64_t next_heartbeat;
    uint32_t catalog_serial;
    unsigned catalog_offset;
    unsigned catalog_sent;
    int catalog_pending;
};

static int uri_id(const struct sip_uri_t* uri, char out[GB28181_ID_LENGTH + 1])
{
    vstr user;
    if (sip_uri_username(uri, &user) || !gb28181_id(user)) return 0;
    memcpy(out, user.data, user.len);
    out[user.len] = 0;
    return 1;
}

static int read_identities(gb28181_device_t* device, const sip_registration_config_t* registration)
{
    struct sip_message_t* request = sip_message_create(SIP_MESSAGE_REQUEST);
    if (!request) return 0;
    int valid = !sip_message_init(request, SIP_METHOD_REGISTER, registration->registrar,
                                  registration->address_of_record, registration->address_of_record) &&
                uri_id(&request->from.uri, device->id) &&
                uri_id(&request->u.c.uri, device->upstream_id);
    sip_message_destroy(request);
    return valid;
}

gb28181_device_t* gb28181_device_create(const gb28181_device_config_t* config)
{
    if (!config || !config->heartbeat_interval_ms || config->channel_count > GB28181_MAX_CHANNELS ||
        (config->channel_count && !config->channels) || !config->registration.address_of_record ||
        !config->registration.registrar || strlen(config->registration.address_of_record) > DEVICE_URI_BYTES ||
        strlen(config->registration.registrar) > DEVICE_URI_BYTES) return NULL;
    for (size_t i = 0; i < config->channel_count; ++i) {
        if (!gb28181_channel_valid(&config->channels[i])) return NULL;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(config->channels[i].id, config->channels[j].id)) return NULL;
    }

    gb28181_device_t* device = calloc(1, sizeof(*device));
    if (!device) return NULL;
    atomic_init(&device->final_code, 0);
    device->registration = sip_registration_create_named(&config->registration);
    if (!device->registration || !read_identities(device, &config->registration)) {
        gb28181_device_destroy(device);
        return NULL;
    }
    device->address = tstr_from_v(vstr_from_cstr(config->registration.address_of_record));
    device->upstream = tstr_from_v(vstr_from_cstr(config->registration.registrar));
    if (!device->address || !device->upstream) {
        gb28181_device_destroy(device);
        return NULL;
    }
    device->agent = config->registration.agent;
    device->transport = *config->registration.transport;
    device->route = config->registration.transport_context;
    device->heartbeat_interval = config->heartbeat_interval_ms;
    device->count = (unsigned)config->channel_count;
    if (device->count)
        memcpy(device->channels, config->channels, device->count * sizeof(device->channels[0]));
    return device;
}

static void abort_message(gb28181_device_t* device)
{
    if (device->active) {
        sip_uac_transaction_abort(device->active);
        sip_uac_transaction_release(device->active);
        device->active = NULL;
    }
}

void gb28181_device_destroy(gb28181_device_t* device)
{
    if (!device) return;
    abort_message(device);
    sip_registration_destroy(device->registration);
    tstr_free(device->address);
    tstr_free(device->upstream);
    free(device);
}

static int on_result(void* context, const struct sip_message_t* reply,
                     struct sip_uac_transaction_t* tx, int code)
{
    (void)reply;
    (void)tx;
    gb28181_device_t* device = context;
    if (code >= 200) atomic_store_explicit(&device->final_code, code, memory_order_release);
    return 0;
}

static void settle_message(gb28181_device_t* device, int code)
{
    abort_message(device);
    if (device->active_command == GB28181_KEEPALIVE) {
        device->status.heartbeat_code = code;
    } else {
        device->status.catalog_code = code;
        if (code >= 300) device->catalog_pending = 0;
        else {
            device->catalog_offset += device->catalog_sent;
            if (device->catalog_offset == device->count) device->catalog_pending = 0;
        }
    }
}

int gb28181_device_poll(gb28181_device_t* device, uint64_t now, gb28181_device_status_t* status)
{
    if (!device || !status) return -EINVAL;
    int result = sip_registration_poll(device->registration, now, &device->status.registration);
    if (result) return result;
    if (device->status.registration.state != SIP_REGISTRATION_ACTIVE) {
        abort_message(device);
        device->next_heartbeat = 0;
        device->catalog_pending = 0;
        *status = device->status;
        return 0;
    }

    if (device->active) {
        int code = atomic_load_explicit(&device->final_code, memory_order_acquire);
        if (code < 200) {
            *status = device->status;
            return 0;
        }
        settle_message(device, code);
    }
    gb28181_manscdp_t message = {0};
    if (now >= device->next_heartbeat) {
        if (device->heartbeat_interval > UINT64_MAX - now) {
            *status = device->status;
            return -EOVERFLOW;
        }
        device->next_heartbeat = now + device->heartbeat_interval;
        message.command = GB28181_KEEPALIVE;
        message.serial = ++device->heartbeat_serial;
    } else if (device->catalog_pending) {
        message.command = GB28181_CATALOG_RESPONSE;
        message.serial = device->catalog_serial;
        message.total = device->count;
        unsigned remaining = device->count - device->catalog_offset;
        message.count = remaining > DEVICE_PAGE_ITEMS ? DEVICE_PAGE_ITEMS : remaining;
        memcpy(message.channels, device->channels + device->catalog_offset,
               message.count * sizeof(message.channels[0]));
        device->catalog_sent = message.count;
    } else {
        *status = device->status;
        return 0;
    }

    memcpy(message.device_id, device->id, sizeof(message.device_id));
    device->active_command = message.command;
    atomic_store_explicit(&device->final_code, 0, memory_order_relaxed);
    result = gb28181_send_message(device->agent, device->address, device->upstream,
                                  &message, on_result, device, &device->transport,
                                  device->route, &device->active);
    if (message.command == GB28181_KEEPALIVE) {
        device->status.heartbeat_error = result;
        if (result) device->status.heartbeat_code = 0;
    } else {
        device->status.catalog_error = result;
        if (result) {
            device->status.catalog_code = 0;
            device->catalog_pending = 0;
        }
    }
    *status = device->status;
    return 0;
}

int gb28181_device_reply_message(gb28181_device_t* device, const struct sip_message_t* request,
                                 struct sip_uas_transaction_t* tx, void* context)
{
    if (!device || !request || !tx) return -EINVAL;
    char sender[GB28181_ID_LENGTH + 1];
    if (device->status.registration.state != SIP_REGISTRATION_ACTIVE ||
        !uri_id(&request->from.uri, sender) || strcmp(sender, device->upstream_id))
        return sip_uas_reply(tx, 403, NULL, 0, context);
    gb28181_manscdp_t query;
    int result = gb28181_read_message(request, &query);
    if (result) {
        int code = result == -ENOTSUP ? 415 : result == -E2BIG ? 413 : 400;
        return sip_uas_reply(tx, code, NULL, 0, context);
    }
    if (query.command != GB28181_CATALOG_QUERY || strcmp(query.device_id, device->id))
        return sip_uas_reply(tx, 400, NULL, 0, context);
    if (device->catalog_pending)
        return sip_uas_reply(tx, 503, NULL, 0, context);

    device->catalog_pending = 1;
    device->catalog_offset = 0;
    device->catalog_serial = query.serial;
    device->status.catalog_code = 0;
    device->status.catalog_error = 0;
    return sip_uas_reply(tx, 200, NULL, 0, context);
}

int gb28181_device_unregister(gb28181_device_t* device)
{
    if (!device) return -EINVAL;
    int result = sip_registration_unregister(device->registration);
    if (!result) {
        abort_message(device);
        device->catalog_pending = 0;
        device->status.registration.state = SIP_REGISTRATION_PENDING;
    }
    return result;
}
