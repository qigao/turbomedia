#include "wire.h"

#include <errno.h>
#include <libxml/chvalid.h>
#include <libxml/parser.h>
#include <libxml/xmlwriter.h>

static int named(const xmlNode* node, const char* name)
{
    return node->type == XML_ELEMENT_NODE && !node->ns &&
           xmlStrEqual(node->name, BAD_CAST name);
}

/* A duplicate field is as invalid as a missing required field. */
static const xmlNode* field(const xmlNode* parent, const char* name)
{
    const xmlNode* found = NULL;
    for (const xmlNode* node = parent->children; node; node = node->next) {
        if (!named(node, name)) continue;
        if (found) return NULL;
        found = node;
    }
    return found;
}

static vstr value(const xmlNode* node)
{
    const xmlNode* text = node ? node->children : NULL;
    if (!text || text->next || text->type != XML_TEXT_NODE || !text->content)
        return (vstr){0};
    return vstr_from_cstr((const char*)text->content);
}

static int equal(vstr text, const char* expected)
{
    return vstr_eq(text, vstr_from_cstr(expected));
}

static int read_id(const xmlNode* node, char* out)
{
    vstr id = value(field(node, "DeviceID"));
    if (!gb28181_id(id)) return 0;
    memcpy(out, id.data, id.len);
    out[id.len] = 0;
    return 1;
}

static int read_catalog(const xmlNode* root, gb28181_manscdp_t* message)
{
    const xmlNode* list = field(root, "DeviceList");
    const xmlAttr* num = list ? list->properties : NULL;
    uint32_t count;
    if (!gb28181_decimal(value(field(root, "SumNum")), UINT32_MAX, &message->total) ||
        !num || num->next || num->ns || !xmlStrEqual(num->name, BAD_CAST "Num") ||
        !num->children || num->children->next || num->children->type != XML_TEXT_NODE ||
        !num->children->content ||
        !gb28181_decimal(vstr_from_cstr((const char*)num->children->content),
                         UINT32_MAX, &count) || count > message->total ||
        (!count && message->total))
        return -EINVAL;
    if (count > GB28181_CATALOG_PAGE_ITEMS) return -E2BIG;
    for (const xmlNode* item = list->children; item; item = item->next) {
        if (item->type == XML_COMMENT_NODE || xmlIsBlankNode(item)) continue;
        if (!named(item, "Item") || message->count == count) return -EINVAL;
        gb28181_channel_t* channel = &message->channels[message->count];
        vstr name = value(field(item, "Name"));
        vstr status = value(field(item, "Status"));
        if (!read_id(item, channel->id) || !name.len ||
            (!equal(status, "ON") && !equal(status, "OFF"))) return -EINVAL;
        if (name.len >= sizeof(channel->name)) return -E2BIG;
        for (unsigned i = 0; i < message->count; ++i)
            if (!strcmp(channel->id, message->channels[i].id)) return -EINVAL;
        memcpy(channel->name, name.data, name.len);
        channel->online = equal(status, "ON");
        ++message->count;
    }
    return message->count == count ? 0 : -EINVAL;
}

int gb28181_manscdp_parse(vstr body, gb28181_manscdp_t* out)
{
    gb28181_manscdp_t message = {0};
    if (!out || !body.data || !body.len) return -EINVAL;
    if (body.len > GB28181_BODY_BYTES) return -E2BIG;
    /* SIP bodies in this profile use UTF-8 or an ASCII-compatible Chinese
     * encoding. Do not let the XML parser ignore bytes after a NUL. */
    if (memchr(body.data, 0, body.len)) return -EINVAL;
    xmlDoc* doc = xmlReadMemory(body.data, (int)body.len, NULL, NULL,
                               XML_PARSE_NONET | XML_PARSE_NO_XXE |
                               XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) return -EINVAL;
    const xmlNode* root = xmlDocGetRootElement(doc);
    int result = -EINVAL;
    if (root && !doc->intSubset && !doc->extSubset &&
        gb28181_decimal(value(field(root, "SN")), UINT32_MAX, &message.serial) &&
        read_id(root, message.device_id)) {
        vstr command = value(field(root, "CmdType"));
        if (named(root, "Notify") && equal(command, "Keepalive") &&
            equal(value(field(root, "Status")), "OK")) {
            message.command = GB28181_KEEPALIVE;
            result = 0;
        } else if (named(root, "Query") && equal(command, "Catalog")) {
            message.command = GB28181_CATALOG_QUERY;
            result = 0;
        } else if (named(root, "Response") && equal(command, "Catalog")) {
            message.command = GB28181_CATALOG_RESPONSE;
            result = read_catalog(root, &message);
        }
    }
    xmlFreeDoc(doc);
    if (!result) *out = message;
    return result;
}

static int valid_name(const gb28181_channel_t* channel)
{
    if (!channel->name[0] || !memchr(channel->name, 0, sizeof(channel->name)) ||
        !xmlCheckUTF8(BAD_CAST channel->name)) return 0;
    const xmlChar* cursor = BAD_CAST channel->name;
    while (*cursor) {
        int bytes = 4;
        int code = xmlGetUTF8Char(cursor, &bytes);
        if (code < 0 || !xmlIsCharQ((unsigned)code)) return 0;
        cursor += bytes;
    }
    return 1;
}

int gb28181_channel_valid(const gb28181_channel_t* channel)
{
    return gb28181_fixed_id(channel->id) && valid_name(channel) &&
           (channel->online == 0 || channel->online == 1);
}

static int write_catalog(xmlTextWriter* writer, const gb28181_manscdp_t* message)
{
    if (xmlTextWriterWriteFormatElement(writer, BAD_CAST "SumNum", "%u", (unsigned)message->total) < 0 ||
        xmlTextWriterStartElement(writer, BAD_CAST "DeviceList") < 0 ||
        xmlTextWriterWriteFormatAttribute(writer, BAD_CAST "Num", "%u", message->count) < 0)
        return -EIO;
    for (unsigned i = 0; i < message->count; ++i) {
        const gb28181_channel_t* channel = &message->channels[i];
        if (xmlTextWriterStartElement(writer, BAD_CAST "Item") < 0 ||
            xmlTextWriterWriteElement(writer, BAD_CAST "DeviceID", BAD_CAST channel->id) < 0 ||
            xmlTextWriterWriteElement(writer, BAD_CAST "Name", BAD_CAST channel->name) < 0 ||
            xmlTextWriterWriteElement(writer, BAD_CAST "Status", BAD_CAST (channel->online ? "ON" : "OFF")) < 0 ||
            xmlTextWriterEndElement(writer) < 0) return -EIO;
    }
    return xmlTextWriterEndElement(writer) < 0 ? -EIO : 0;
}

int gb28181_manscdp_write(const gb28181_manscdp_t* message, tstr* body)
{
    if (!body || !message || !gb28181_fixed_id(message->device_id)) return -EINVAL;
    const char* root;
    switch (message->command) {
    case GB28181_KEEPALIVE: root = "Notify"; break;
    case GB28181_CATALOG_QUERY: root = "Query"; break;
    case GB28181_CATALOG_RESPONSE: root = "Response"; break;
    default: return -EINVAL;
    }
    if (message->count > GB28181_CATALOG_PAGE_ITEMS) return -E2BIG;
    if (message->count > message->total || (!message->count && message->total) ||
        (message->command != GB28181_CATALOG_RESPONSE && (message->count || message->total)))
        return -EINVAL;
    for (unsigned i = 0; i < message->count; ++i) {
        const gb28181_channel_t* channel = &message->channels[i];
        if (!gb28181_channel_valid(channel)) return -EINVAL;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(channel->id, message->channels[j].id)) return -EINVAL;
    }

    xmlBuffer* buffer = xmlBufferCreate();
    if (!buffer) return -ENOMEM;
    xmlTextWriter* writer = xmlNewTextWriterMemory(buffer, 0);
    int result = -ENOMEM;
    if (writer) {
        result = -EIO;
        if (xmlTextWriterStartDocument(writer, NULL, "UTF-8", NULL) >= 0 &&
            xmlTextWriterStartElement(writer, BAD_CAST root) >= 0 &&
            xmlTextWriterWriteElement(writer, BAD_CAST "CmdType",
                BAD_CAST (message->command == GB28181_KEEPALIVE ? "Keepalive" : "Catalog")) >= 0 &&
            xmlTextWriterWriteFormatElement(writer, BAD_CAST "SN", "%u", (unsigned)message->serial) >= 0 &&
            xmlTextWriterWriteElement(writer, BAD_CAST "DeviceID", BAD_CAST message->device_id) >= 0 &&
            (message->command != GB28181_KEEPALIVE ||
             xmlTextWriterWriteElement(writer, BAD_CAST "Status", BAD_CAST "OK") >= 0) &&
            (message->command != GB28181_CATALOG_RESPONSE || !write_catalog(writer, message)) &&
            xmlTextWriterEndDocument(writer) >= 0) {
            size_t size = (size_t)xmlBufferLength(buffer);
            result = -E2BIG;
            if (size <= GB28181_BODY_BYTES) {
                tstr encoded = tstr_from_v(vstr_from_buf((const char*)xmlBufferContent(buffer), size));
                if (encoded) *body = encoded;
                result = encoded ? 0 : -ENOMEM;
            }
        }
        xmlFreeTextWriter(writer);
    }
    xmlBufferFree(buffer);
    return result;
}
