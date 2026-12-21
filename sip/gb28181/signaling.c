#include "wire.h"

#include "sip-message.h"
#include "sip-uas.h"
#include <core/fmt.h>
#include <errno.h>

static const char manscdp_type[] = "Application/MANSCDP+xml";
static const char sdp_type[] = "application/sdp";

static int single_header(const struct sip_message_t* message, const char* name, const char* abbr,
                         const vstr** out)
{
    const vstr* found = NULL;
    for (int i = 0; i < sip_params_count(&message->headers); ++i) {
        const struct sip_param_t* field = sip_params_get(&message->headers, i);
        if (sip_sv_compare_cstr_ci(&field->name, name) &&
            (!abbr || sip_sv_compare_cstr_ci(&field->name, abbr))) continue;
        if (found) return -EINVAL;
        found = &field->value;
    }
    *out = found;
    return 0;
}

static int content_type(const struct sip_message_t* message, const char* type)
{
    const vstr* header = NULL;
    if (single_header(message, "Content-Type", SIP_HEADER_ABBR_CONTENT_TYPE, &header))
        return -EINVAL;
    if (!header) return -ENOTSUP;
    size_t end = vstr_find_char(*header, ';');
    vstr media = vstr_trim(vstr_sub(*header, 0, end), " \t");
    return vstr_ieq(media, vstr_from_cstr(type)) ? 0 : -ENOTSUP;
}

static int send_body(struct sip_uac_transaction_t* tx, const char* type, tstr body,
                     int result, struct sip_transport_t* transport, void* route,
                     struct sip_uac_transaction_t** out)
{
    if (!result) result = sip_uac_add_header(tx, "Content-Type", type);
    if (!result) result = sip_uac_send(tx, body, (int)tstr_len(body), transport, route);
    /* SIP serializes the body before admission and retransmits that wire image. */
    tstr_free(body);
    if (result) sip_uac_transaction_release(tx);
    else *out = tx;
    return result > 0 ? -EIO : result;
}

int gb28181_send_message(struct sip_agent_t* agent, const char* from, const char* to,
                         const gb28181_manscdp_t* message, sip_uac_onreply onreply,
                         void* context, struct sip_transport_t* transport, void* route,
                         struct sip_uac_transaction_t** out)
{
    if (!agent || !from || !to || !transport || !onreply || !out) return -EINVAL;
    tstr body;
    int result = gb28181_manscdp_write(message, &body);
    if (result) return result;
    struct sip_uac_transaction_t* tx = sip_uac_message(agent, from, to, onreply, context);
    if (!tx) {
        tstr_free(body);
        return -EINVAL;
    }
    return send_body(tx, manscdp_type, body, 0, transport, route, out);
}

int gb28181_read_message(const struct sip_message_t* request, gb28181_manscdp_t* message)
{
    if (!request || request->mode != SIP_MESSAGE_REQUEST ||
        sip_sv_compare_cstr_ci(&request->u.c.method, SIP_METHOD_MESSAGE) ||
        request->size <= 0) return -EINVAL;
    int result = content_type(request, manscdp_type);
    if (result) return result;
    return gb28181_manscdp_parse(vstr_from_buf(request->payload, (size_t)request->size), message);
}

static int read_sdp(const struct sip_message_t* message, gb28181_live_sdp_t* sdp)
{
    if (message->size <= 0) return -EINVAL;
    int result = content_type(message, sdp_type);
    if (result) return result;
    return gb28181_live_sdp_parse(vstr_from_buf(message->payload, (size_t)message->size), sdp);
}

static int subject_end(vstr part, char* id, uint32_t* stream)
{
    part = vstr_trim(part, " \t");
    size_t colon = vstr_find_char(part, ':');
    if (colon != GB28181_ID_LENGTH || !gb28181_id(vstr_sub(part, 0, colon)) ||
        !gb28181_decimal(vstr_sub(part, colon + 1, SIZE_MAX), UINT32_MAX, stream)) return -EINVAL;
    memcpy(id, part.data, colon);
    id[colon] = 0;
    return 0;
}

int gb28181_read_invite(const struct sip_message_t* request, gb28181_live_subject_t* subject,
                        gb28181_live_sdp_t* offer)
{
    if (!request || !subject || !offer || request->mode != SIP_MESSAGE_REQUEST ||
        !sip_message_isinvite(request))
        return -EINVAL;
    const vstr* header = NULL;
    if (single_header(request, "Subject", SIP_HEADER_ABBR_SUBJECT, &header) || !header)
        return -EINVAL;
    size_t comma = vstr_find_char(*header, ',');
    gb28181_live_subject_t targets = {0};
    if (comma == VSTR_NPOS ||
        subject_end(vstr_sub(*header, 0, comma), targets.channel_id, &targets.sender_stream) ||
        subject_end(vstr_sub(*header, comma + 1, SIZE_MAX), targets.receiver_id, &targets.receiver_stream))
        return -EINVAL;
    gb28181_live_sdp_t parsed;
    int result = read_sdp(request, &parsed);
    if (result) return result;
    if (parsed.send_only) return -ENOTSUP;
    *subject = targets;
    *offer = parsed;
    return 0;
}

static int matching_answer(const gb28181_live_sdp_t* offer, const gb28181_live_sdp_t* answer)
{
    return offer && answer && !offer->send_only && answer->send_only == 1 &&
           offer->payload_type == answer->payload_type && offer->ssrc == answer->ssrc;
}

int gb28181_read_answer(const struct sip_message_t* reply, const gb28181_live_sdp_t* offer,
                        gb28181_live_sdp_t* answer)
{
    if (!reply || !offer || !answer || reply->mode != SIP_MESSAGE_REPLY ||
        reply->u.s.code < 200 || reply->u.s.code >= 300 ||
        sip_sv_compare_cstr_ci(&reply->cseq.method, SIP_METHOD_INVITE)) return -EINVAL;
    gb28181_live_sdp_t parsed;
    int result = read_sdp(reply, &parsed);
    if (result) return result;
    if (!matching_answer(offer, &parsed)) return -ENOTSUP;
    *answer = parsed;
    return 0;
}

int gb28181_send_invite(struct sip_agent_t* agent, const char* from, const char* to,
                        const char* channel_id, const gb28181_live_sdp_t* offer,
                        sip_uac_oninvite onreply, void* context, struct sip_transport_t* transport,
                        void* route, struct sip_uac_transaction_t** out)
{
    if (!agent || !from || !to || !transport || !onreply || !out || !offer || offer->send_only ||
        !gb28181_fixed_id(channel_id)) return -EINVAL;
    tstr body;
    int result = gb28181_live_sdp_write(offer, &body);
    if (result) return result;
    struct sip_uac_transaction_t* tx = sip_uac_invite(agent, from, to, onreply, context);
    if (!tx) {
        tstr_free(body);
        return -EINVAL;
    }
    char subject[2 * GB28181_ID_LENGTH + 32];
    int length = fmt(subject, sizeof(subject), "{}:{:010d},{}:0",
                     channel_id, (unsigned)offer->ssrc, offer->device_id);
    result = length > 0 && (size_t)length < sizeof(subject)
                 ? sip_uac_add_header(tx, "Subject", subject) : -EIO;
    return send_body(tx, sdp_type, body, result, transport, route, out);
}

int gb28181_reply_invite(struct sip_uas_transaction_t* tx,
                         const gb28181_live_sdp_t* offer, const gb28181_live_sdp_t* answer,
                         void* context)
{
    if (!tx || !matching_answer(offer, answer)) return -EINVAL;
    tstr body;
    int result = gb28181_live_sdp_write(answer, &body);
    if (result) return result;
    result = sip_uas_add_header(tx, "Content-Type", sdp_type);
    if (!result) result = sip_uas_reply(tx, 200, body, (int)tstr_len(body), context);
    tstr_free(body);
    return result;
}
