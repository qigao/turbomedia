
#include "sip-message.h"
#include "sip-header.h"
#include "sip-dialog.h"
#include "sip-internal.h"
#include "core/uuid.h"
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static int sip_message_copy_checked(struct sip_message_t* msg, vstr* str, const char* s, size_t len)
{
	if ((size_t)(msg->ptr.end - msg->ptr.ptr) <= len)
		return -E2BIG;
	msg->ptr.ptr = sip_string_view_clone(msg->ptr.ptr, msg->ptr.end, str, s ? s : "", len);
	return 0;
}

static void sip_message_copy(struct sip_message_t* msg, vstr* str, const char* s)
{
	msg->ptr.ptr = sip_string_view_clone(msg->ptr.ptr, msg->ptr.end, str, s ? s : "", s ? strlen(s) : 0);
}
static void sip_message_copy2(struct sip_message_t* msg, vstr* str, const vstr* src)
{
	msg->ptr.ptr = sip_string_view_clone(msg->ptr.ptr, msg->ptr.end, str, src->data, src->len);
}
static int sip_message_add_param(struct sip_params_t* params, const char* name, const vstr* value)
{
	struct sip_param_t param;
	param.name.data = name;
	param.name.len = strlen(name);
	param.value.data = value->data;
	param.value.len = value->len;
	return sip_params_push(params, &param);
}

struct sip_message_t* sip_message_create(int mode)
{
	struct sip_message_t* msg;
	msg = (struct sip_message_t*)malloc(sizeof(*msg) + 2 * 1024);
	if (NULL == msg)
		return NULL;

	memset(msg, 0, sizeof(*msg));
	msg->mode = mode;
	msg->ptr.ptr = (char*)(msg + 1);
	msg->ptr.end = msg->ptr.ptr + 2 * 1024;

	sip_vias_init(&msg->vias);
	sip_uris_init(&msg->routers);
	sip_uris_init(&msg->record_routers);
	sip_contacts_init(&msg->contacts);
	sip_params_init(&msg->headers);

#if !defined(DEBUG) && !defined(_DEBUG)
	sip_message_add_header(msg, "User-Agent", SIP_HEADER_USER_AGENT);
#endif
	sip_atomic_increment(&s_gc.message);
	return msg;
}

int sip_message_destroy(struct sip_message_t* msg)
{
	if (msg)
	{
		if (SIP_MESSAGE_REQUEST == msg->mode)
			sip_uri_free(&msg->u.c.uri);
		sip_contact_free(&msg->to);
		sip_contact_free(&msg->from);
		sip_vias_free(&msg->vias);
		sip_contacts_free(&msg->contacts);
		sip_uris_free(&msg->routers);
		sip_uris_free(&msg->record_routers);
		sip_contact_free(&msg->referto);
		sip_substate_free(&msg->substate);
		sip_event_free(&msg->event);
		sip_params_free(&msg->headers);
		free(msg);
		sip_atomic_decrement(&s_gc.message);
	}
	return 0;
}

int sip_message_clone(struct sip_message_t* msg, const struct sip_message_t* clone)
{
	int i;
	struct sip_via_t via;
	struct sip_uri_t uri;
	struct sip_contact_t contact;
	struct sip_param_t header, *p;

	if (!msg || !clone)
		return -EINVAL;

	msg->mode = clone->mode;

	// 1. request uri
	if (clone->mode == SIP_MESSAGE_REQUEST)
	{
		if (sip_message_copy_checked(msg, &msg->u.c.method, clone->u.c.method.data, clone->u.c.method.len) != 0)
			return -E2BIG;
		msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &msg->u.c.uri, &clone->u.c.uri);
		if (msg->ptr.ptr >= msg->ptr.end)
			return -E2BIG;
	}
	else
	{
		msg->u.s.code = clone->u.s.code;
		msg->u.s.verminor = clone->u.s.verminor;
		msg->u.s.vermajor = clone->u.s.vermajor;
		memmove(msg->u.s.protocol, clone->u.s.protocol, sizeof(msg->u.s.protocol));
		if (sip_message_copy_checked(msg, &msg->u.s.reason, clone->u.s.reason.data, clone->u.s.reason.len) != 0)
			return -E2BIG;
	}

	// 2. base headers
	msg->cseq.id = clone->cseq.id;
	msg->maxforwards = clone->maxforwards;
	if (sip_message_copy_checked(msg, &msg->cseq.method, clone->cseq.method.data, clone->cseq.method.len) != 0 ||
		sip_message_copy_checked(msg, &msg->callid, clone->callid.data, clone->callid.len) != 0)
		return -E2BIG;
	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->to, &clone->to);
	if (msg->ptr.ptr >= msg->ptr.end)
		return -E2BIG;
	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->from, &clone->from);
	if (msg->ptr.ptr >= msg->ptr.end)
		return -E2BIG;
	
	for (i = 0; i < sip_vias_count(&clone->vias); i++)
	{
		msg->ptr.ptr = sip_via_clone(msg->ptr.ptr, msg->ptr.end, &via, sip_vias_get(&clone->vias, i));
		if (msg->ptr.ptr >= msg->ptr.end || sip_vias_push(&msg->vias, &via) != 0)
		{
			sip_via_free(&via);
			return msg->ptr.ptr >= msg->ptr.end ? -E2BIG : -ENOMEM;
		}
	}

	for (i = 0; i < sip_contacts_count(&clone->contacts); i++)
	{
		msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &contact, sip_contacts_get(&clone->contacts, i));
		if (msg->ptr.ptr >= msg->ptr.end || sip_contacts_push(&msg->contacts, &contact) != 0)
		{
			sip_contact_free(&contact);
			return msg->ptr.ptr >= msg->ptr.end ? -E2BIG : -ENOMEM;
		}
	}

	for (i = 0; i < sip_uris_count(&clone->routers); i++)
	{
		msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &uri, sip_uris_get(&clone->routers, i));
		if (msg->ptr.ptr >= msg->ptr.end || sip_uris_push(&msg->routers, &uri) != 0)
		{
			sip_uri_free(&uri);
			return msg->ptr.ptr >= msg->ptr.end ? -E2BIG : -ENOMEM;
		}
	}

	for (i = 0; i < sip_uris_count(&clone->record_routers); i++)
	{
		msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &uri, sip_uris_get(&clone->record_routers, i));
		if (msg->ptr.ptr >= msg->ptr.end || sip_uris_push(&msg->record_routers, &uri) != 0)
		{
			sip_uri_free(&uri);
			return msg->ptr.ptr >= msg->ptr.end ? -E2BIG : -ENOMEM;
		}
	}

	// 3. other headers
	for (i = 0; i < sip_params_count(&clone->headers); i++)
	{
		p = sip_params_get(&clone->headers, i);
		if (sip_message_copy_checked(msg, &header.name, p->name.data, p->name.len) != 0 ||
			sip_message_copy_checked(msg, &header.value, p->value.data, p->value.len) != 0)
			return -E2BIG;
		if (sip_params_push(&msg->headers, &header) != 0)
			return -ENOMEM;
	}

	return 0;
}

// Fill From/To/Call-Id/Max-Forwards/CSeq
// Add Via by transport ???
int sip_message_init(struct sip_message_t* msg, const char* method, const char* uri, const char* from, const char* to)
{
	char tag[16];
	char callid[SALTS_UUID_STRING_SIZE];
	uuid_t callid_uuid;
	uint32_t tag_value;
	vstr u, f, t;
	struct sip_contact_t contact;

	if (uuid_v4_generate(callid_uuid) != SALTS_OK ||
		uuid_format(callid_uuid, callid, sizeof(callid)) != SALTS_OK)
		return -1;
	sip_message_copy(msg, &u, uri);
	sip_message_copy(msg, &t, to);
	sip_message_copy(msg, &f, from);
	sip_message_copy(msg, &msg->callid, callid);
	sip_message_copy(msg, &msg->cseq.method, method);
	if (0 != sip_header_contact(u.data, u.data + u.len, &contact)
		|| 0 != sip_header_contact(f.data, f.data + f.len, &msg->from)
		|| 0 != sip_header_contact(t.data, t.data + t.len, &msg->to))
		return -1;

	if (!sip_sv_valid(&msg->from.tag))
	{
		if (0 != sip_random_u32(&tag_value))
			return -1;
		snprintf(tag, sizeof(tag), "%08x", (unsigned int)tag_value);
		sip_message_copy(msg, &msg->from.tag, tag);
		sip_message_add_param(&msg->from.params, "tag", &msg->from.tag);
	}

	// initialize remote target
	memmove(&msg->u.c.method, &msg->cseq.method, sizeof(vstr));
	//memmove(&msg->u.c.uri, &contact.uri, sizeof(struct sip_uri_t));
	msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &msg->u.c.uri, &contact.uri);

	// TODO: Via

	// For non-REGISTER requests outside of a dialog, the sequence number 
	// value is arbitrary. The sequence number value MUST be expressible 
	// as a 32-bit unsigned integer and MUST be less than 2**31
	if (0 != sip_random_u31(&msg->cseq.id))
		return -1;
	msg->maxforwards = SIP_MAX_FORWARDS;

	sip_contact_free(&contact);
	return 0;
}

// Copy From/To/Call-Id/Max-Forwards/CSeq
// Add Via by transport ???
int sip_message_init2(struct sip_message_t* msg, const char* method, const struct sip_dialog_t* dialog)
{
	int i;
	struct sip_uri_t uri;
	//vstr f, t;
	//struct sip_contact_t contact;

	//f.data = msg->ptr.ptr;
	//f.len = sip_uri_write(&dialog->local.uri, msg->ptr.ptr, msg->ptr.end);
	//msg->ptr.ptr += f.len;
	//t.data = msg->ptr.ptr;
	//t.len = sip_uri_write(&dialog->remote.uri, msg->ptr.ptr, msg->ptr.end);
	//msg->ptr.ptr += t.len;

	//if (0 != sip_header_contact(f.data, f.data + f.len, &msg->from)
	//	|| 0 != sip_header_contact(t.data, t.data + t.len, &msg->to))
	//	return -1;

	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->from, &dialog->local.uri);
	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->to, &dialog->remote.uri);
	sip_message_copy(msg, &msg->cseq.method, method);
	sip_message_copy2(msg, &msg->callid, &dialog->callid);
	//sip_message_copy(msg, &msg->to.tag, dialog->remote.tag);
	//sip_message_copy(msg, &msg->from.tag, dialog->local.tag);

	// default contact from dialog
	//if (sip_sv_valid(&dialog->local.target.host))
	//{
	//	memset(&contact, 0, sizeof(contact));
	//	msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &contact.uri, &dialog->local.target);
	//	sip_contacts_push(&msg->contacts, &contact);
	//}

	// initialize routers
	for (i = 0; i < sip_uris_count(&dialog->routers); i++)
	{
		msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &uri, sip_uris_get(&dialog->routers, i));
		sip_uris_push(&msg->routers, &uri);
	}

	// initialize remote target
	memmove(&msg->u.c.method, &msg->cseq.method, sizeof(vstr));
	//memmove(&msg->u.c.uri, &dialog->remote.target, sizeof(struct sip_uri_t));
#if defined(SIP_KEEP_DIALOG_REQUET_URI)
	// same as invite request uri
	msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &msg->u.c.uri, &dialog->remote.uri.uri);
#else
	// replace URI with dialog peer contact
	msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &msg->u.c.uri, &dialog->remote.target);
#endif

	// TODO: Via

	msg->cseq.id = dialog->local.id;
	msg->maxforwards = SIP_MAX_FORWARDS;
	return 0;
}

// Copy From/To/Call-Id/Max-Forwards/CSeq
// Add Via by transport ???
int sip_message_init3(struct sip_message_t* msg, const struct sip_message_t* req, const struct sip_dialog_t* dialog)
{
	int i;
	char tag[16];
	uint32_t tag_value;
	struct sip_uri_t uri;
	struct sip_via_t via;
	//struct sip_contact_t contact;

	// 8.2.6 Generating the Response
	// 8.2.6.2 Headers and Tags
	// 1. The From field of the response MUST equal the From header field of the request
	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->from, &req->from);

	// 2. The Call-ID header field of the response MUST equal the Call-ID header field of the request.
	sip_message_copy2(msg, &msg->callid, &req->callid);

	// 3. The CSeq header field of the response MUST equal the CSeq field of the request.
	sip_message_copy2(msg, &msg->cseq.method, &req->cseq.method);
	msg->cseq.id = req->cseq.id;

	// 4. The Via header field values in the response MUST equal the Via header field values 
	//	  in the request and MUST maintain the same ordering
	for (i = 0; i < sip_vias_count(&req->vias); i++)
	{
		msg->ptr.ptr = sip_via_clone(msg->ptr.ptr, msg->ptr.end, &via, sip_vias_get(&req->vias, i));
		sip_vias_push(&msg->vias, &via);
	}

	// 5. If a request contained a To tag in the request, the To header field
	//	  in the response MUST equal that of the request. However, if the To
	//	  header field in the request did not contain a tag, the URI in the To
	//	  header field in the response MUST equal the URI in the To header field; 
	//	  additionally, the UAS MUST add a tag to the To header field in the response 
	//	  (with the exception of the 100 (Trying) response, in which a tag MAY be present)
	//	  The same tag MUST be used for all responses to that request, both final
	//	  and provisional (again excepting the 100 (Trying)).
	msg->ptr.ptr = sip_contact_clone(msg->ptr.ptr, msg->ptr.end, &msg->to, &req->to);
	if (!sip_sv_valid(&msg->to.tag))
	{
		if (0 != sip_random_u32(&tag_value))
			return -1;
		snprintf(tag, sizeof(tag), "%08x", (unsigned int)tag_value);
		sip_message_copy(msg, &msg->to.tag, tag);
		sip_message_add_param(&msg->to.params, "tag", &msg->to.tag);
	}

	// 6. Max-Forwards
	msg->maxforwards = SIP_MAX_FORWARDS;

	// 12.1.1 UAS behavior (p70)
	// When a UAS responds to a request with a response that establishes a
	// dialog (such as a 2xx to INVITE), the UAS MUST copy all Record-Route
	// header field values from the request into the response (including the
	// URIs, URI parameters, and any Record-Route header field parameters,
	// whether they are known or unknown to the UAS) and MUST maintain the
	// order of those values.
	for (i = 0; i < sip_uris_count(&req->record_routers); i++)
	{
		msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &uri, sip_uris_get(&req->record_routers, i));
		sip_uris_push(&msg->record_routers, &uri);
	}

	// 12.1.1 UAS behavior (p70)
	// The UAS MUST add a Contact header field to the response.


	// initialize routers
	//for (i = 0; i < sip_uris_count(&req->routers); i++)
	//{
	//	msg->ptr.ptr = sip_via_clone(msg->ptr.ptr, msg->ptr.end, &uri, sip_uris_get(&req->routers, i));
	//	sip_uris_push(&msg->routers, &via);
	//}

	// default contact from dialog
	//if (dialog && sip_sv_valid(&dialog->local.target.host))
	//{
	//	memset(&contact, 0, sizeof(contact));
	//	msg->ptr.ptr = sip_uri_clone(msg->ptr.ptr, msg->ptr.end, &contact.uri, &dialog->local.target);
	//	sip_contacts_push(&msg->contacts, &contact);
	//}

	return 0;
}

int sip_message_initack(struct sip_message_t* ack, const struct sip_message_t* origin)
{
	struct sip_via_t via;
	struct sip_uri_t route;
	assert(SIP_MESSAGE_REQUEST == ack->mode);

	// 1. request uri
	sip_message_copy2(ack, &ack->u.c.method, &origin->u.c.method);
	ack->ptr.ptr = sip_uri_clone(ack->ptr.ptr, ack->ptr.end, &ack->u.c.uri, &origin->u.c.uri);

	// 2. base headers
	ack->cseq.id = origin->cseq.id;
	ack->maxforwards = origin->maxforwards;
	sip_message_copy2(ack, &ack->cseq.method, &origin->cseq.method);
	sip_message_copy2(ack, &ack->callid, &origin->callid);
	ack->ptr.ptr = sip_contact_clone(ack->ptr.ptr, ack->ptr.end, &ack->to, &origin->to);
	ack->ptr.ptr = sip_contact_clone(ack->ptr.ptr, ack->ptr.end, &ack->from, &origin->from);

	// 3. via
	if (sip_vias_count(&origin->vias) > 0)
	{
		ack->ptr.ptr = sip_via_clone(ack->ptr.ptr, ack->ptr.end, &via, sip_vias_get(&origin->vias, 0));
		sip_vias_push(&ack->vias, &via);
	}

	for (int i = 0; i < sip_uris_count(&origin->routers); ++i)
	{
		ack->ptr.ptr = sip_uri_clone(ack->ptr.ptr, ack->ptr.end, &route, sip_uris_get(&origin->routers, i));
		if (ack->ptr.ptr == ack->ptr.end || sip_uris_push(&ack->routers, &route) != 0)
		{
			sip_uri_free(&route);
			return -1;
		}
	}
	return ack->ptr.ptr < ack->ptr.end ? 0 : -1;
}

int sip_message_isinvite(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_INVITE) ? 1 : 0;
}

int sip_message_isregister(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_REGISTER) ? 1 : 0;
}

int sip_message_isack(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_ACK) ? 1 : 0;
}

int sip_message_isbye(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_BYE) ? 1 : 0;
}

int sip_message_iscancel(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_CANCEL) ? 1 : 0;
}

int sip_message_isrefer(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_REFER) ? 1 : 0;
}

int sip_message_isnotify(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_NOTIFY) ? 1 : 0;
}

int sip_message_issubscribe(const struct sip_message_t* msg)
{
	return 0 == sip_sv_compare_cstr_ci(&msg->cseq.method, SIP_METHOD_SUBSCRIBE) ? 1 : 0;
}

int sip_message_set_uri(struct sip_message_t* msg, const char* host)
{
	vstr uri;
	sip_message_copy(msg, &uri, host);
	return sip_header_uri(uri.data, uri.data + uri.len, &msg->u.c.uri);
}

const struct sip_uri_t* sip_message_get_next_hop(const struct sip_message_t* msg)
{
	const struct sip_uri_t *router;

	// 8.1.2 Sending the Request (p41)
	// 1. If the first element in the route set indicated a strict router (resulting
	//    in forming the request as described in Section 12.2.1.1), the procedures 
	//    MUST be applied to the Request-URI of the request.
	// 2. Otherwise, the procedures are applied to the first Route header field
	//	  value in the request (if one exists), or to the request's Request-URI
	//    if there is no Route header field present.

	// 18.1.1 Sending Requests (p142)
	// 1. A client that sends a request to a multicast address MUST add the
	// 	  "maddr" parameter to its Via header field value containing the
	// 	  destination multicast address, and for IPv4, SHOULD add the "ttl"
	// 	  parameter with a value of 1. Usage of IPv6 multicast is not defined
	// 	  in this specification
	// 2. Before a request is sent, the client transport MUST insert a value of
	// 	  the "sent-by" field into the Via header field.

	router = sip_uris_get(&msg->routers, 0);
	if (!router || router->lr)
		router = &msg->u.c.uri;
	return router;
}

static char* sip_message_appendf(char* p, const char* end, const char* format, ...)
{
	va_list args;
	int n;
	if (!p || p >= end)
		return NULL;
	va_start(args, format);
	n = vsnprintf(p, (size_t)(end - p), format, args);
	va_end(args);
	if (n < 0 || n >= end - p)
		return NULL;
	return p + n;
}

static char* sip_message_advance(char* p, const char* end, int n)
{
	if (!p || n < 0 || n >= end - p)
		return NULL;
	return p + n;
}

// SIP/2.0 200 OK
static char* sip_message_status_line(const struct sip_message_t* msg, char* p, const char *end)
{
	p = sip_message_appendf(p, end, "%s/2.0 %3d ", msg->u.s.protocol[0] ? msg->u.s.protocol : "SIP", msg->u.s.code);
	if (!p)
		return NULL;
	if (msg->u.s.reason.len >= (size_t)(end - p))
		return NULL;
	if (msg->u.s.reason.len > 0)
	{
		memcpy(p, msg->u.s.reason.data, msg->u.s.reason.len);
		p += msg->u.s.reason.len;
	}
	return p;
}

// INVITE sip:bob@biloxi.com SIP/2.0
int sip_message_write_target_policy(const struct sip_message_t* msg, char* p, const char* end,
                                     int named_register)
{
	struct sip_uri_t uri;
	const struct sip_uri_t* host;
	const struct sip_uri_t *router;

	// 8.1.1.1 Request-URI (p35)
	// 1. The initial Request-URI of the message SHOULD be set to the value of
	//    the URI in the To field. 
	// 2. One notable exception is the REGISTER method; behavior for setting 
	//    the Request-URI of REGISTER is given in Section 10.
	// 3. When a pre-existing route set is present, the procedures for
	//    populating the Request-URI and Route header field detailed in Section
	//    12.2.1.1 MUST be followed (even though there is no dialog), using the
	//    desired Request-URI as the remote target URI.

	// 12.2.1.1 Generating the Request (p73)
	// 1. If the route set is empty, the UAC MUST place the remote target URI into 
	//    the Request-URI. The UAC MUST NOT add a Route header field to the request.
	// 2. If the route set is not empty, and the first URI in the route set contains 
	//    the lr parameter, the UAC MUST place the remote target URI into the 
	//    Request-URI and MUST include a Route header field containing the route 
	//    set values in order, including all parameters.
	// 3. If the route set is not empty, and its first URI does not contain the
	//    lr parameter, the UAC MUST place the first URI from the route set into 
	//    the Request-URI, stripping any parameters that are not allowed in a Request-URI.
	//    The UAC MUST add a Route header field containing the remainder of the 
	//	  route set values in order, including all parameters. The UAC MUST then 
	//    place the remote target URI into the Route header field as the last value.
	//	  METHOD sip:proxy1
	//	  Route: <sip:proxy2>,<sip:proxy3;lr>,<sip:proxy4>,<sip:user@remoteua>
	// 4. A UAC SHOULD include a Contact header field in any target refresh
	//    requests within a dialog, and unless there is a need to change it,

	router = sip_uris_get(&msg->routers, 0);
	if (!router || router->lr)
		host = &msg->u.c.uri;
	else
		host = router;

#if defined(SIP_REGISTER_WITH_USERINFO)
	named_register = 1;
#endif
	if (!named_register && 0 == sip_sv_compare_cstr_ci(&msg->u.c.method, SIP_METHOD_REGISTER))
	{
		// The Request-URI names the domain of the location service for 
		// which the registration is meant (for example, "sip:chicago.com"). 
		// The "userinfo" and "@" components of the SIP URI MUST NOT be present.
		
		const char* phost = sip_sv_find_char(&host->host, '@');
		if (phost)
		{
			uri = *host;
			uri.host.len -= ++phost - uri.host.data;
			uri.host.data = phost;
			host = &uri;
		}
	}
	return sip_request_uri_write(host, p, end);
}

int sip_message_write_target(const struct sip_message_t* msg, char* p, const char* end)
{
	return sip_message_write_target_policy(msg, p, end, 0);
}

static char* sip_message_request_uri(const struct sip_message_t* msg, char* p, const char *end,
                                     int named_register)
{
	int n;
	// TODO: uri method (19.1 SIP and SIPS Uniform Resource Indicators)
	// sip:atlanta.com;method=REGISTER?to=alice%40atlanta.com
	if (!p || p >= end || !sip_sv_valid(&msg->u.c.method))
		return NULL;
	if (msg->u.c.method.len >= (size_t)(end - p))
		return NULL;
	memcpy(p, msg->u.c.method.data, msg->u.c.method.len);
	p += msg->u.c.method.len;
	if (p >= end)
		return NULL;
	*p++ = ' ';
	if (p >= end)
		return NULL;

	n = sip_message_write_target_policy(msg, p, end, named_register);
	p = sip_message_advance(p, end, n);
	if (!p)
		return NULL;

	return sip_message_appendf(p, end, " SIP/2.0");
}

static char* sip_message_routers(const struct sip_message_t* msg, char* p, const char *end)
{
	int i, strict_router;
	const struct sip_uri_t *router;

	if (!p)
		return NULL;
	router = sip_uris_get(&msg->routers, 0);
	strict_router = (!router || router->lr) ? 0 : 1;

	// METHOD sip:proxy1
	// Route: <sip:proxy2>,<sip:proxy3;lr>,<sip:proxy4>,<sip:user@remoteua>
	for (i = strict_router; i < sip_uris_count((struct sip_uris_t*)&msg->routers); i++)
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_ROUTE);
		if (!p) return NULL;
		p = sip_message_advance(p, end, sip_route_write(sip_uris_get((struct sip_uris_t*)&msg->routers, i), p, end));
		if (!p) return NULL;
	}

	// place the remote target URI into the Route header field as the last value
	if (strict_router)
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_ROUTE);
		if (!p) return NULL;
		p = sip_message_advance(p, end, sip_route_write(&msg->u.c.uri, p, end));
		if (!p) return NULL;
	}

	return p;
}

static inline int sip_message_skip_header(const vstr* name);
int sip_message_write_policy(const struct sip_message_t* msg, uint8_t* data, int bytes,
                             int named_register)
{
	int i;
	int content_length;
	char* p, *end;
	const struct sip_param_t* param;

	if (!msg || !data || bytes < 0 || msg->size < 0 || (msg->size > 0 && !msg->payload))
		return -EINVAL;
	if (bytes == 0)
		return -E2BIG;
	
	// check overwrite
	assert(data + bytes <= (uint8_t*)msg || data >= (uint8_t*)msg->ptr.end);

	p = (char*)data;
	end = p + bytes;
	content_length = 0;

	// Request-Line
	if(SIP_MESSAGE_REQUEST == msg->mode)
		p = sip_message_request_uri(msg, p, end, named_register);
	else
		p = sip_message_status_line(msg, p, end);
	if (!p) return -E2BIG;

	// 6-base headers
	p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_TO);
	if (!p) return -E2BIG;
	p = sip_message_advance(p, end, sip_contact_write(&msg->to, p, end));
	if (!p) return -E2BIG;

	p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_FROM);
	if (!p) return -E2BIG;
	p = sip_message_advance(p, end, sip_contact_write(&msg->from, p, end));
	if (!p) return -E2BIG;

	p = sip_message_appendf(p, end, "\r\n%s: %.*s", SIP_HEADER_CALLID, (int)msg->callid.len, msg->callid.data ? msg->callid.data : "");
	if (!p) return -E2BIG;

	p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_CSEQ);
	if (!p) return -E2BIG;
	p = sip_message_advance(p, end, sip_cseq_write(&msg->cseq, p, end));
	if (!p) return -E2BIG;

	p = sip_message_appendf(p, end, "\r\n%s: %d", SIP_HEADER_MAX_FORWARDS, msg->maxforwards);
	if (!p) return -E2BIG;

	for (i = 0; i < sip_vias_count((struct sip_vias_t*)&msg->vias); i++)
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_VIA);
		if (!p) return -E2BIG;
		p = sip_message_advance(p, end, sip_via_write(sip_vias_get((struct sip_vias_t*)&msg->vias, i), p, end));
		if (!p) return -E2BIG;
	}

	// contacts
	for (i = 0; i < sip_contacts_count((struct sip_contacts_t*)&msg->contacts); i++)
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_CONTACT);
		if (!p) return -E2BIG;
		p = sip_message_advance(p, end, sip_contact_write(sip_contacts_get((struct sip_contacts_t*)&msg->contacts, i), p, end));
		if (!p) return -E2BIG;
	}

	// routers
	p = sip_message_routers(msg, p, end);
	if (!p) return -E2BIG;

	// record-routers
	for (i = 0; i < sip_uris_count((struct sip_uris_t*)&msg->record_routers); i++)
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_RECORD_ROUTE);
		if (!p) return -E2BIG;
		p = sip_message_advance(p, end, sip_route_write(sip_uris_get((struct sip_uris_t*)&msg->record_routers, i), p, end));
		if (!p) return -E2BIG;
	}

	// PRACK
	if (0 != msg->rseq)
	{
		p = sip_message_appendf(p, end, "\r\n%s: %u", SIP_HEADER_RSEQ, (unsigned int)msg->rseq);
		if (!p) return -E2BIG;
	}

	// INFO: recv-info/info-package
	if (sip_sv_valid(&msg->recv_info))
	{
		p = sip_message_appendf(p, end, "\r\n%s: %.*s", SIP_HEADER_RECV_INFO, (int)msg->recv_info.len, msg->recv_info.data);
		if (!p) return -E2BIG;
	}
	if (sip_sv_valid(&msg->info_package))
	{
		p = sip_message_appendf(p, end, "\r\n%s: %.*s", SIP_HEADER_INFO_PACKAGE, (int)msg->info_package.len, msg->info_package.data);
		if (!p) return -E2BIG;
	}

	// Subscribe/Notify
	if (sip_sv_valid(&msg->event.event))
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_EVENT);
		if (!p) return -E2BIG;
		p = sip_message_advance(p, end, sip_event_write(&msg->event, p, end));
		if (!p) return -E2BIG;
	}
	if (sip_sv_valid(&msg->allow_events))
	{
		p = sip_message_appendf(p, end, "\r\n%s: %.*s", SIP_HEADER_ALLOW_EVENTS, (int)msg->allow_events.len, msg->allow_events.data);
		if (!p) return -E2BIG;
	}
	if (sip_sv_valid(&msg->substate.state))
	{
		p = sip_message_appendf(p, end, "\r\n%s: ", SIP_HEADER_SUBSCRIBE_STATE);
		if (!p) return -E2BIG;
		p = sip_message_advance(p, end, sip_substate_write(&msg->substate, p, end));
		if (!p) return -E2BIG;
	}

	// other headers
	for (i = 0; i < sip_params_count((struct sip_params_t*)&msg->headers); i++)
	{
		param = sip_params_get((struct sip_params_t*)&msg->headers, i);
		if (!sip_sv_valid(&param->name) || !sip_sv_valid(&param->value))
			continue;

		if(sip_message_skip_header(&param->name))
			continue;

		if (0 == sip_sv_compare_cstr_ci(&param->name, "Content-Length") || 0 == sip_sv_compare_cstr_ci(&param->name, SIP_HEADER_ABBR_CONTENT_LENGTH))
		{
			assert(msg->size == (int)sip_sv_to_long(&param->value, NULL, 10));
			content_length = 1; // has content length
		}

		p = sip_message_appendf(p, end, "\r\n%.*s: %.*s", (int)param->name.len, param->name.data, (int)param->value.len, param->value.data);
		if (!p) return -E2BIG;
	}

	// add Content-Length header
	if (0 == content_length)
	{
		p = sip_message_appendf(p, end, "\r\nContent-Length: %d", msg->size);
		if (!p) return -E2BIG;
	}

	// header end
	p = sip_message_appendf(p, end, "\r\n\r\n");
	if (!p) return -E2BIG;

	// payload
	if (msg->size > 0)
	{
		if (msg->size > end - p)
			return -E2BIG;
		memmove(p, msg->payload, (size_t)msg->size);
		p += msg->size;
	}
	
	return (int)((uint8_t*)p - data);
}

int sip_message_write(const struct sip_message_t* msg, uint8_t* data, int bytes)
{
	return sip_message_write_policy(msg, data, bytes, 0);
}

static inline int sip_message_skip_header(const vstr* name)
{
	int i;
	const char* s_headers[] = {
		SIP_HEADER_FROM, SIP_HEADER_TO, SIP_HEADER_CALLID, SIP_HEADER_CSEQ, SIP_HEADER_MAX_FORWARDS, SIP_HEADER_VIA,
		SIP_HEADER_CONTACT, SIP_HEADER_ROUTE, SIP_HEADER_RECORD_ROUTE, SIP_HEADER_RSEQ, SIP_HEADER_RECV_INFO,
		SIP_HEADER_INFO_PACKAGE, SIP_HEADER_EVENT, SIP_HEADER_ALLOW_EVENTS, SIP_HEADER_SUBSCRIBE_STATE, //SIP_HEADER_REFER_TO,
		SIP_HEADER_ABBR_FROM, SIP_HEADER_ABBR_TO, SIP_HEADER_ABBR_CALLID, SIP_HEADER_ABBR_VIA, SIP_HEADER_ABBR_CONTACT, //SIP_HEADER_ABBR_REFER_TO,
	};

	for (i = 0; i < sizeof(s_headers) / sizeof(s_headers[0]); i++)
	{
		if (0 == sip_sv_compare_cstr_ci(name, s_headers[i]))
			return 1;
	}
	return 0;
}

int sip_message_add_header(struct sip_message_t* msg, const char* name, const char* value)
{
	int r;
	//struct sip_uri_t uri;
	struct sip_param_t header;

	if (!name || !*name)
		return -1; // EINVAL
	size_t available = (size_t)(msg->ptr.end - msg->ptr.ptr);
	size_t name_len = strlen(name);
	size_t value_len = value ? strlen(value) : 0;
	if (name_len >= available || value_len >= available - name_len - 1)
		return -E2BIG;

	sip_message_copy(msg, &header.name, name);
	sip_message_copy(msg, &header.value, value ? value : "");
	r = sip_params_push(&msg->headers, &header);
	if (0 != r)
		return r;

	if (0 == sip_cstr_casecmp(SIP_HEADER_FROM, name) || 0 == sip_cstr_casecmp(SIP_HEADER_ABBR_FROM, name))
	{
		sip_contact_free(&msg->from);
		r = sip_header_contact(header.value.data, header.value.data + header.value.len, &msg->from);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_TO, name) || 0 == sip_cstr_casecmp(SIP_HEADER_ABBR_TO, name))
	{
		sip_contact_free(&msg->to);
		r = sip_header_contact(header.value.data, header.value.data + header.value.len, &msg->to);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_CALLID, name) || 0 == sip_cstr_casecmp(SIP_HEADER_ABBR_CALLID, name))
	{
		msg->callid.data = header.value.data;
		msg->callid.len = header.value.len;
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_CSEQ, name))
	{
		r = sip_header_cseq(header.value.data, header.value.data + header.value.len, &msg->cseq);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_MAX_FORWARDS, name))
	{
		msg->maxforwards = (int)strtoul(value ? value : "", NULL, 10);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_VIA, name) || 0 == sip_cstr_casecmp(SIP_HEADER_ABBR_VIA, name))
	{
		r = sip_header_vias(header.value.data, header.value.data + header.value.len, &msg->vias);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_CONTACT, name) || 0 == sip_cstr_casecmp(SIP_HEADER_ABBR_CONTACT, name))
	{
		r = sip_header_contacts(header.value.data, header.value.data + header.value.len, &msg->contacts);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_ROUTE, name))
	{
		r = sip_header_routes(header.value.data, header.value.data + header.value.len, &msg->routers);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_RECORD_ROUTE, name))
	{
		r = sip_header_routes(header.value.data, header.value.data + header.value.len, &msg->record_routers);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_RECV_INFO, name))
	{
		msg->recv_info.data = header.value.data;
		msg->recv_info.len = header.value.len;
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_INFO_PACKAGE, name))
	{
		msg->info_package.data = header.value.data;
		msg->info_package.len = header.value.len;
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_EVENT, name))
	{
		sip_event_free(&msg->event);
		r = sip_header_event(header.value.data, header.value.data + header.value.len, &msg->event);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_ALLOW_EVENTS, name))
	{
		msg->allow_events.data = header.value.data;
		msg->allow_events.len = header.value.len;
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_SUBSCRIBE_STATE, name))
	{
		sip_substate_free(&msg->substate);
		r = sip_header_substate(header.value.data, header.value.data + header.value.len, &msg->substate);
	}
	else if (0 == sip_cstr_casecmp(SIP_HEADER_RSEQ, name))
	{
		msg->rseq = (uint32_t)sip_sv_to_long(&header.value, NULL, 10);
	}
	else
	{
		// do nothing
	}

	return r;
}

int sip_message_add_header_int(struct sip_message_t* msg, const char* name, int value)
{
	char v[32];
	snprintf(v, sizeof(v), "%d", value);
	return sip_message_add_header(msg, name, v);
}

int sip_message_get_header_count(const struct sip_message_t* msg)
{
	return sip_params_count(&msg->headers);
}

int sip_message_get_header(const struct sip_message_t* msg, int i, vstr* const name, vstr* const value)
{
	const struct sip_param_t* param;
	param = sip_params_get(&msg->headers, i);
	if (!param) return -1;
	memmove(name, &param->name, sizeof(vstr));
	memmove(value, &param->value, sizeof(vstr));
	return 0;
}

const vstr* sip_message_get_header_by_name(const struct sip_message_t* msg, const char* name)
{
	for (int i = 0; i < sip_params_count(&msg->headers); ++i)
	{
		const struct sip_param_t* header = sip_params_get(&msg->headers, i);
		if (!sip_sv_compare_cstr_ci(&header->name, name) ||
			(!sip_cstr_casecmp(name, "Content-Type") &&
			 !sip_sv_compare_cstr_ci(&header->name, SIP_HEADER_ABBR_CONTENT_TYPE)))
			return &header->value;
	}
	return NULL;
}

int sip_message_set_reply_default_contact(struct sip_message_t* reply)
{
//    struct sip_via_t* via;
    struct sip_contact_t contact;
    
    assert(SIP_MESSAGE_REPLY == reply->mode);
    memset(&contact, 0, sizeof(contact));
    
    // copy from TO
    reply->ptr.ptr = sip_contact_clone(reply->ptr.ptr, reply->ptr.end, &contact, &reply->to);
    contact.tag.data = NULL; contact.tag.len = 0; // clear TO tag
    
    // update contact host by via.received
//    via = sip_vias_get(&reply->vias, 0);
//    if (via && sip_sv_valid(&via->received))
//        sip_message_copy2(reply, &contact.uri.host, &via->received);
    
    return sip_contacts_push(&reply->contacts, &contact);
}

int sip_message_set_rport(struct sip_message_t* request, const char* addr, int port)
{
	char v[32];
	vstr rport;
	struct sip_via_t* via;

	if (!request)
		return -EINVAL;
	if (SIP_MESSAGE_REQUEST != request->mode)
		return 0; // ignore

	via = sip_vias_get(&request->vias, 0);
	if (!via || sip_sv_valid(&via->received) /*|| via->rport != 0*/ )
		return -1;

	if (port > 0)
	{
		int n = snprintf(v, sizeof(v), "%d", port);
		if (n <= 0 || (size_t)n >= sizeof(v))
			return -EINVAL;
		if (sip_message_copy_checked(request, &rport, v, (size_t)n) != 0)
			return -E2BIG;
		if (sip_params_add_or_update(&via->params, "rport", 5, &rport) != 0)
			return -ENOMEM;
		via->rport = port;
	}

	if (addr && *addr)
	{
		vstr received;
		if (sip_message_copy_checked(request, &received, addr, strlen(addr)) != 0)
			return -E2BIG;
		if (sip_params_add_or_update(&via->params, "received", 8, &received) != 0)
			return -ENOMEM;
		via->received = received;
	}

	return 0;
}
