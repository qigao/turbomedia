#include "registry.h"
#include "wire.h"
#include "sip-message.h"
#include "sip-uas.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>

struct directory {
    unsigned count;
    gb28181_channel_t channels[GB28181_MAX_CHANNELS];
};

struct device {
    char id[GB28181_ID_LENGTH + 1];
    uint64_t route;
    uint64_t expires_at;
    uint64_t keepalive_at;
    uint64_t catalog_deadline;
    uint32_t catalog_serial;
    uint32_t catalog_total;
    int catalog_issued;
    struct directory published;
    struct directory pending;
};

struct gb28181_registry {
    uint64_t now;
    uint32_t keepalive_timeout;
    struct device devices[GB28181_MAX_DEVICES];
};

gb28181_registry_t* gb28181_registry_create(uint32_t keepalive_timeout_ms)
{
    if (!keepalive_timeout_ms) return NULL;
    gb28181_registry_t* registry = calloc(1, sizeof(*registry));
    if (registry) registry->keepalive_timeout = keepalive_timeout_ms;
    return registry;
}

void gb28181_registry_destroy(gb28181_registry_t* registry)
{
    free(registry);
}

static int advance(gb28181_registry_t* registry, uint64_t now)
{
    if (!registry || now < registry->now) return -EINVAL;
    registry->now = now;
    for (unsigned i = 0; i < GB28181_MAX_DEVICES; ++i) {
        struct device* device = &registry->devices[i];
        if (device->route && (now >= device->expires_at || now >= device->keepalive_at))
            *device = (struct device){0};
        else if (device->catalog_deadline && now >= device->catalog_deadline) {
            device->catalog_deadline = 0;
            device->pending.count = 0;
        }
    }
    return 0;
}

static struct device* find(gb28181_registry_t* registry, const char* id)
{
    for (unsigned i = 0; i < GB28181_MAX_DEVICES; ++i)
        if (registry->devices[i].route && !strcmp(registry->devices[i].id, id))
            return &registry->devices[i];
    return NULL;
}

int gb28181_registry_register(gb28181_registry_t* registry, const char* id, uint64_t route,
                              unsigned expires_seconds, uint64_t now)
{
    if (!gb28181_fixed_id(id) || !route || !registry) return -EINVAL;
    uint64_t duration = (uint64_t)expires_seconds * 1000u;
    if (duration > UINT64_MAX - now || registry->keepalive_timeout > UINT64_MAX - now)
        return -EOVERFLOW;
    int result = advance(registry, now);
    if (result) return result;
    struct device* device = find(registry, id);
    if (!expires_seconds) {
        if (device && device->route != route) return -EACCES;
        if (device) *device = (struct device){0};
        return 0;
    }
    if (!device) {
        for (unsigned i = 0; i < GB28181_MAX_DEVICES; ++i) {
            if (!registry->devices[i].route) {
                device = &registry->devices[i];
                break;
            }
        }
        if (!device) return -ENOSPC;
    }
    /* Authenticated rebinding invalidates outstanding work from the old route. */
    if (device->route != route) {
        *device = (struct device){0};
        memcpy(device->id, id, sizeof(device->id));
        device->route = route;
    }
    device->expires_at = now + duration;
    device->keepalive_at = now + registry->keepalive_timeout;
    return 0;
}

int gb28181_registry_reply_register_status(gb28181_registry_t* registry,
                                           const struct sip_message_t* request,
                                           struct sip_uas_transaction_t* tx,
                                           const char* authenticated_id, uint64_t route,
                                           uint64_t now, void* context, int* sip_code)
{
    if (sip_code) *sip_code = 0;
    if (!registry || !tx || !request || request->mode != SIP_MESSAGE_REQUEST ||
        !sip_message_isregister(request) || now < registry->now) return -EINVAL;
    vstr from = {0};
    vstr to = {0};
    if (!gb28181_fixed_id(authenticated_id) || !route ||
        sip_uri_username(&request->from.uri, &from) || sip_uri_username(&request->to.uri, &to) ||
        !vstr_eq(from, vstr_from_cstr(authenticated_id)) || !vstr_eq(to, from)) {
        if (sip_code) *sip_code = 403;
        return sip_uas_reply(tx, 403, NULL, 0, context);
    }

    const struct sip_contact_t* contact = sip_contacts_get(&request->contacts, 0);
    if (!contact || sip_contacts_count(&request->contacts) != 1) {
        if (sip_code) *sip_code = 400;
        return sip_uas_reply(tx, 400, NULL, 0, context);
    }
    const vstr* expires = sip_message_get_header_by_name(request, "Expires");
    for (int i = 0; i < sip_params_count(&contact->params); ++i) {
        const struct sip_param_t* param = sip_params_get(&contact->params, i);
        if (vstr_ieq(param->name, vstr_from_cstr("expires"))) {
            expires = &param->value;
            break;
        }
    }
    uint32_t seconds = 60;
    if ((expires && !gb28181_decimal(vstr_trim(*expires, " \t"), INT_MAX, &seconds)) ||
        (seconds && sip_contacts_match_any(&request->contacts))) {
        if (sip_code) *sip_code = 400;
        return sip_uas_reply(tx, 400, NULL, 0, context);
    }

    char binding[512];
    int has_contact = !sip_contacts_match_any(&request->contacts);
    if (has_contact) {
        binding[0] = '<';
        int length = sip_uri_write(&contact->uri, binding + 1, binding + sizeof(binding) - 2);
        if (length <= 0 || (size_t)length >= sizeof(binding) - 3) {
            if (sip_code) *sip_code = 400;
            return sip_uas_reply(tx, 400, NULL, 0, context);
        }
        binding[1 + length] = '>';
        binding[2 + length] = 0;
    }

    int result = gb28181_registry_register(registry, authenticated_id, route, seconds, now);
    if (result) {
        int code = result == -EACCES ? 403 : result == -ENOSPC ? 503 : 500;
        if (sip_code) *sip_code = code;
        return sip_uas_reply(tx, code, NULL, 0, context);
    }

    result = sip_uas_add_header_int(tx, "Expires", (int)seconds);
    if (!result && has_contact)
        result = sip_uas_add_header(tx, "Contact", binding);
    if (result) {
        if (sip_code) *sip_code = 500;
        return sip_uas_reply(tx, 500, NULL, 0, context);
    }
    if (sip_code) *sip_code = 200;
    return sip_uas_reply(tx, 200, NULL, 0, context);
}

int gb28181_registry_reply_register(gb28181_registry_t* registry,
                                    const struct sip_message_t* request,
                                    struct sip_uas_transaction_t* tx,
                                    const char* authenticated_id, uint64_t route,
                                    uint64_t now, void* context)
{
    return gb28181_registry_reply_register_status(registry, request, tx, authenticated_id,
                                                  route, now, context, NULL);
}

int gb28181_registry_keepalive(gb28181_registry_t* registry, uint64_t route,
                               const gb28181_manscdp_t* message, uint64_t now)
{
    if (!registry || !route || !message || message->command != GB28181_KEEPALIVE ||
        !gb28181_fixed_id(message->device_id)) return -EINVAL;
    if (registry->keepalive_timeout > UINT64_MAX - now) return -EOVERFLOW;
    int result = advance(registry, now);
    if (result) return result;
    struct device* device = find(registry, message->device_id);
    if (!device || device->route != route) return -EACCES;
    device->keepalive_at = now + registry->keepalive_timeout;
    return 0;
}

int gb28181_registry_query(gb28181_registry_t* registry, const char* id, uint32_t serial,
                           uint32_t timeout_ms, uint64_t now)
{
    if (!gb28181_fixed_id(id) || !timeout_ms) return -EINVAL;
    if (timeout_ms > UINT64_MAX - now) return -EOVERFLOW;
    int result = advance(registry, now);
    if (result) return result;
    struct device* device = find(registry, id);
    if (!device) return -ENOENT;
    if (device->catalog_issued) {
        uint32_t distance = serial - device->catalog_serial;
        if (!distance || distance > UINT32_MAX / 2u) return -EALREADY;
    }
    device->catalog_issued = 1;
    device->catalog_serial = serial;
    device->catalog_deadline = now + timeout_ms;
    device->pending.count = 0;
    return 0;
}

int gb28181_registry_catalog(gb28181_registry_t* registry, uint64_t route,
                             const gb28181_manscdp_t* message, uint64_t now)
{
    if (!route || !message || message->command != GB28181_CATALOG_RESPONSE ||
        !gb28181_fixed_id(message->device_id) || message->count > GB28181_CATALOG_PAGE_ITEMS ||
        message->count > message->total || (!message->count && message->total)) return -EINVAL;
    if (message->total > GB28181_MAX_CHANNELS) return -E2BIG;
    int result = advance(registry, now);
    if (result) return result;
    struct device* device = find(registry, message->device_id);
    if (!device || device->route != route) return -EACCES;
    if (!device->catalog_deadline || message->serial != device->catalog_serial) return -ENOENT;
    struct directory* pending = &device->pending;
    if (pending->count && message->total != device->catalog_total) return -EINVAL;
    if (pending->count + message->count > message->total) return -EINVAL;
    for (unsigned i = 0; i < message->count; ++i) {
        const gb28181_channel_t* entry = &message->channels[i];
        if (!gb28181_channel_valid(entry)) return -EINVAL;
        for (unsigned j = 0; j < pending->count; ++j)
            if (!strcmp(entry->id, pending->channels[j].id)) return -EALREADY;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(entry->id, message->channels[j].id)) return -EALREADY;
    }
    device->catalog_total = message->total;
    memcpy(pending->channels + pending->count, message->channels,
           message->count * sizeof(pending->channels[0]));
    pending->count += message->count;
    if (pending->count == device->catalog_total) {
        device->published = *pending;
        device->catalog_deadline = 0;
        pending->count = 0;
    }
    return 0;
}

int gb28181_registry_lookup(gb28181_registry_t* registry, const char* id, const char* channel_id,
                            uint64_t now, uint64_t* route)
{
    if (!route || !gb28181_fixed_id(id) || (channel_id && !gb28181_fixed_id(channel_id)))
        return -EINVAL;
    int result = advance(registry, now);
    if (result) return result;
    struct device* device = find(registry, id);
    if (!device) return -ENOENT;
    if (channel_id) {
        for (unsigned i = 0; i < device->published.count; ++i) {
            const gb28181_channel_t* entry = &device->published.channels[i];
            if (entry->online && !strcmp(channel_id, entry->id)) {
                *route = device->route;
                return 0;
            }
        }
        return -ENOENT;
    }
    *route = device->route;
    return 0;
}

int gb28181_registry_reply_message(gb28181_registry_t* registry,
                                   const struct sip_message_t* request,
                                   struct sip_uas_transaction_t* tx,
                                   uint64_t route, uint64_t now, void* context)
{
    if (!registry || !request || !tx || !route || now < registry->now) return -EINVAL;
    gb28181_manscdp_t message;
    int result = gb28181_read_message(request, &message);
    if (result) {
        int code = result == -ENOTSUP ? 415 : result == -E2BIG ? 413 : 400;
        return sip_uas_reply(tx, code, NULL, 0, context);
    }
    if (message.command == GB28181_KEEPALIVE)
        result = gb28181_registry_keepalive(registry, route, &message, now);
    else if (message.command == GB28181_CATALOG_RESPONSE)
        result = gb28181_registry_catalog(registry, route, &message, now);
    else
        return sip_uas_reply(tx, 400, NULL, 0, context);

    int code = 400;
    switch (result) {
    case 0: code = 200; break;
    case -EACCES: code = 403; break;
    case -ENOENT: code = 481; break;
    case -E2BIG: code = 413; break;
    case -EOVERFLOW: code = 500; break;
    }
    return sip_uas_reply(tx, code, NULL, 0, context);
}
