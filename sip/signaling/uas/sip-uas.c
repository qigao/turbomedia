#include "sip-uas.h"
#include "sip-internal.h"
#include "sip-uas-transaction.h"
#include "sip-timer.h"
#include "sip-header.h"
#include "sip-dialog.h"
#include "sip-message.h"
#include "sip-transport.h"
#include <stdio.h>

static _Thread_local struct sip_uas_transaction_t* dispatching;

sip_timer_t sip_uas_start_timer(struct sip_agent_t* sip, struct sip_uas_transaction_t* t, int timeout, sip_timer_handle handler)
{
	sip_timer_t id;

	// wait for timer done
	if (sip_uas_transaction_addref(t) < 2)
	{
		assert(0);
		return NULL;
	}

	id = sip_agent_timer_start(sip, timeout, handler, t);
	if (id == NULL)
		sip_uas_transaction_release(t);
	return id;
	//return uas->timer.start(uas->timerptr, timeout, handler, usrptr);
}

void sip_uas_stop_timer(struct sip_agent_t* sip, struct sip_uas_transaction_t* t, sip_timer_t* id)
{
	//uas->timer.stop(uas->timerptr, id);
	if (0 == sip_agent_timer_stop(sip, id))
		sip_uas_transaction_release(t);
}

int sip_uas_link_transaction(struct sip_agent_t* sip, struct sip_uas_transaction_t* t)
{
	int result;

	sip_uas_transaction_addref(t);
	t->handler = &sip->handler;
	
	assert(sip->ref > 0);
	sip_atomic_increment(&sip->ref); // ref by transaction

	/* Creation and insertion are serialized by sip_uas_input. */
	assert(!t->linked);
	result = vec_push(&sip->uas, &t);
	if (result == STL_OK)
		t->linked = 1;

	if (result != STL_OK)
	{
		sip_uas_transaction_release(t);
		sip_agent_destroy(sip);
	}
	return result == STL_OK ? SALTS_OK : SALTS_ENOMEM;
}

int sip_uas_unlink_transaction(struct sip_agent_t* sip, struct sip_uas_transaction_t* t)
{
	size_t index;
	struct sip_uas_transaction_t **candidate;

	assert(sip->ref > 0);
	sync_mutex_lock(&sip->locker);
	if (!t->linked)
	{
		sync_mutex_unlock(&sip->locker);
		return 0;
	}

	for (index = 0U; index < vec_size(&sip->uas); ++index)
	{
		candidate = (struct sip_uas_transaction_t **)vec_at(&sip->uas, index);
		if (candidate && *candidate == t)
		{
			vec_erase(&sip->uas, index, NULL);
			t->linked = 0;
			break;
		}
	}
	assert(!t->linked);

	// 12.3 Termination of a Dialog (p77)
	// Independent of the method, if a request outside of a dialog generates
	// a non-2xx final response, any early dialogs created through
	// provisional responses to that request are terminated.
	//list_for_each_safe(pos, next, &sip->dialogs)
	//{
	//	dialog = list_entry(pos, struct sip_dialog_t, link);
	//	if (sip_sv_equal(&t->reply->callid, &dialog->callid) && DIALOG_ERALY == dialog->state)
	//	{
	//		//assert(0 == sip_contact_compare(&t->req->from, &dialog->local.uri));
	//		sip_dialog_remove(sip, dialog); // TODO: release in locker
	//		break;
	//	}
	//}

	sync_mutex_unlock(&sip->locker);
	sip_uas_transaction_release(t);
	sip_agent_destroy(sip); // unref by transaction
	return 0;
}

static struct sip_uas_transaction_t* sip_uas_find_acktransaction(struct sip_agent_t* sip, const struct sip_message_t* req)
{
	size_t index;
	struct sip_uas_transaction_t **candidate;
	struct sip_uas_transaction_t* t;

	for (index = 0U; index < vec_size(&sip->uas); ++index)
	{
		candidate = (struct sip_uas_transaction_t **)vec_at(&sip->uas, index);
		if (!candidate || !*candidate)
			continue;
		t = *candidate;
		if (sip_message_isinvite(t->reply) && t->reply->cseq.id == req->cseq.id &&
			sip_sv_equal(&t->reply->callid, &req->callid) &&
			sip_sv_equal(&t->reply->from.tag, &req->from.tag) && sip_sv_equal(&t->reply->to.tag, &req->to.tag))
		{
			sip_uas_transaction_addref(t);
			return t;
		}
	}

	return NULL;
}

// RFC3261 17.2.3 Matching Requests to Server Transactions (p138)
struct sip_uas_transaction_t* sip_uas_find_transaction(struct sip_agent_t* sip, const struct sip_message_t* req, int matchmethod)
{
	size_t index;
	struct sip_uas_transaction_t **candidate;
	struct sip_uas_transaction_t* t;
	const struct sip_via_t *via, *via2;

	via = sip_vias_get(&req->vias, 0);
	if (!via) return NULL; // invalid sip message
	//assert(sip_sv_starts_with(&via->branch, SIP_BRANCH_PREFIX));

	for (index = 0U; index < vec_size(&sip->uas); ++index)
	{
		candidate = (struct sip_uas_transaction_t **)vec_at(&sip->uas, index);
		if (!candidate || !*candidate)
			continue;
		t = *candidate;
		via2 = sip_vias_get(&t->reply->vias, 0);
		assert(via2);

		// 1. via branch parameter
		if (!sip_sv_equal(&via->branch, &via2->branch))
			continue;
		//assert(sip_sv_starts_with(&via2->branch, SIP_BRANCH_PREFIX));

		// 2. via send-by value
		// The sent-by value is used as part of the matching process because
		// there could be accidental or malicious duplication of branch
		// parameters from different clients.
		if(!sip_sv_equal(&via->host, &via2->host) || !sip_sv_equal(&req->callid, &t->reply->callid))
			continue;

		// 3. cseq method parameter
		// the method of the request matches the one that created the
		// transaction, except for ACK, where the method of the request
		// that created the transaction is INVITE
		if (req->cseq.id != t->reply->cseq.id)
			continue;
		if (matchmethod && sip_sv_equal(&req->cseq.method, &t->reply->cseq.method))
		{
			assert(req->cseq.id == t->reply->cseq.id);
			sip_uas_transaction_addref(t);
			return t;
		}

		// ACK/CANCEL find origin request transaction
		if (!matchmethod && sip_message_isinvite(t->reply))
		{
			assert(req->cseq.id == t->reply->cseq.id);
			sip_uas_transaction_addref(t);
			return t;
		}
	}

	// The ACK for a 2xx response to an INVITE request is a separate transaction
	return sip_message_isack(req) ? sip_uas_find_acktransaction(sip, req) : NULL;
}

//static int sip_uas_check_uri(struct sip_uas_t* uas, struct sip_uas_transaction_t* t, const struct sip_message_t* msg)
//{
//	// 8.2.2.1 To and Request-URI
//	// if the To header field does not address a known or current user of this UAS
//	if (0 != sip_sv_compare_cstr_ci(&msg->to.uri.host, ""))
//		return sip_uas_reply(t, 403/*Forbidden*/, NULL, 0);
//	// If the Request-URI uses a scheme not supported by the UAS
//	if (0 != sip_sv_compare_cstr_ci(&msg->u.c.uri.scheme, "sip") && 0 != sip_sv_compare_cstr_ci(&msg->u.c.uri.scheme, "sips"))
//		return sip_uas_reply(t, 416/*Unsupported URI Scheme*/, NULL, 0);
//	// If the Request-URI does not identify an address that the UAS is willing to accept requests for
//	if (0 != sip_sv_compare_cstr_ci(&msg->u.c.uri.host, ""))
//		return sip_uas_reply(t, 404/*Not Found*/, NULL, 0);
//	return 0;
//}
//// 8.2.2.3 Require (p47)
//static int sip_uas_check_require(struct sip_uas_t* uas, struct sip_uas_transaction_t* t, const struct sip_message_t* msg)
//{
//	const vstr* header;
//
//	header = sip_message_get_header_by_name(msg, "Require");
//	sip_uas_add_header(t, "Unsupported", );
//	return sip_uas_reply(t, 420/*Bad Extension*/, NULL, 0);
//}
//// 8.2.3 Content Processing (p47)
//static int sip_uas_check_media_type(struct sip_uas_t* uas, struct sip_uas_transaction_t* t, const struct sip_message_t* msg)
//{
//	const vstr* content_type;
//	const vstr* content_language;
//	const vstr* content_encoding;
//
//	content_type = sip_message_get_header_by_name(msg, "Content-Type");
//	content_language = sip_message_get_header_by_name(msg, "Content-Language");
//	content_encoding = sip_message_get_header_by_name(msg, "Content-Encoding");
//	sip_uas_add_header(t, "Accept", );
//	sip_uas_add_header(t, "Accept-Encoding", );
//	sip_uas_add_header(t, "Accept-Language", );
//	return sip_uas_reply(t, 415/*Unsupported Media Type*/, NULL, 0);
//}

static int sip_uas_check_request(struct sip_agent_t* sip, struct sip_uas_transaction_t* t, const struct sip_message_t* msg, void* param)
{
	//int r;
	
	// 8.1.1.6 Max-Forwards
	// If the Max-Forwards value reaches 0 before the request reaches its 
	// destination, it will be rejected with a 483(Too Many Hops) error response.
	// RFC 3261 17.2.1 / 8.2.6: Responses MUST NOT be sent to ACK requests.
	if (msg->maxforwards <= 0 && !sip_message_isack(msg))
		return sip_uas_reply(t, 483/*Too Many Hops*/, NULL, 0, param);

	//r = sip_uas_check_uri(uas, t, msg);
	//if (0 == r)
	//	r = sip_uas_check_require(uas, t, msg);
	//if (0 == r)
	//	r = sip_uas_check_media_type(uas, t, msg);

	return 0;
}

static int sip_uas_input_with_transaction(struct sip_agent_t* sip, const struct sip_message_t* msg, struct sip_uas_transaction_t* t, void* param)
{
	int r;
	r = sip_uas_check_request(sip, t, msg, param);
	if (0 != r)
		return r;

	sync_mutex_lock(&t->locker);
	if (t->status == SIP_UAS_TRANSACTION_INIT && !t->timerh)
	{
		r = sip_uas_transaction_timeout(t, TIMER_H);
		if (r != 0)
		{
			sync_mutex_unlock(&t->locker);
			return r;
		}
	}

	// 4. handle
	struct sip_uas_transaction_t* previous = dispatching;
	dispatching = t;
	if (sip_message_isinvite(msg) || sip_message_isack(msg))
		r = sip_uas_transaction_invite_input(t, msg, param);
	else
		r = sip_uas_transaction_noninvite_input(t, msg, param);
	dispatching = previous;

	// TODO:
	// 1. A stateless UAS MUST NOT send provisional (1xx) responses.
	// 2. A stateless UAS MUST NOT retransmit responses.
	// 3. A stateless UAS MUST ignore ACK requests.
	// 4. A stateless UAS MUST ignore CANCEL requests.

	sync_mutex_unlock(&t->locker);
	return r;
}

int sip_uas_input(struct sip_agent_t* sip, const struct sip_message_t* msg, void* param,
                  uint64_t reply_route)
{
	int r;
	struct sip_uas_transaction_t* t;

	if (!sip_sv_valid(&msg->from.tag))
		return SALTS_EINVAL;
	// find transaction
	sync_mutex_lock(&sip->locker);
	t = sip_uas_find_transaction(sip, msg, 1);
	if (!t)
	{
		if (sip_message_isack(msg))
		{
			sync_mutex_unlock(&sip->locker);
			return 0; // invalid ack, discard, TODO: add log here
		}
		if (sip->owner_timers && vec_size(&sip->uas) >= SIP_OWNER_MAX_TRANSACTIONS)
		{
			sync_mutex_unlock(&sip->locker);
			return SALTS_EBUSY;
		}

		t = sip_uas_transaction_create(sip, msg, NULL, param);
		if (!t)
		{
			sync_mutex_unlock(&sip->locker);
			return -1;
		}
		assert(t->ref == 2); // owner of the receive and the agent list
		t->reply_route = reply_route;
	}
	sync_mutex_unlock(&sip->locker);

    r = sip_uas_input_with_transaction(sip, msg, t, param);
	sip_uas_transaction_release(t);
	return r;
}

int sip_uas_reply(struct sip_uas_transaction_t* t, int code, const void* data, int bytes, void* param)
{
    int r;
    if (!t || code < 100 || code >= 700 || bytes < 0 || (bytes && !data))
        return SALTS_EINVAL;
    int lock = dispatching != t;
    if (lock)
        sync_mutex_lock(&t->locker);
    if (t->status >= SIP_UAS_TRANSACTION_COMPLETED)
    {
        if (lock)
            sync_mutex_unlock(&t->locker);
        return -EALREADY;
    }
    
    // Contact: <sip:bob@192.0.2.4>
    if (200 <= code && code < 300 && 0 == sip_contacts_count(&t->reply->contacts) &&
        (sip_message_isinvite(t->reply) || sip_message_isregister(t->reply) || sip_message_issubscribe(t->reply)))
    {
		// 12.1.1 UAS behavior (p70)
		// The UAS MUST add a Contact header field to the response. The Contact 
		// header field contains an address where the UAS would like to be 
		// contacted for subsequent requests in the dialog (which includes the 
		// ACK for a 2xx response in the case of an INVITE). Generally, the host 
		// portion of this URI is the IP address or FQDN of the host. 
		// The URI provided in the Contact header field MUST be a SIP or SIPS URI.

        sip_message_set_reply_default_contact(t->reply);
    }
    
	// get transport reliable from via protocol
	t->reliable = 1;
	if (sip_vias_count(&t->reply->vias) > 0 &&
		!sip_transport_isreliable(&(sip_vias_get(&t->reply->vias, 0)->transport)))
	{
		t->reliable = 0;
	}

	if (sip_message_isinvite(t->reply))
	{
		r = sip_uas_transaction_invite_reply(t, code, data, bytes, param);
	}
	else
	{
		r = sip_uas_transaction_noninvite_reply(t, code, data, bytes, param);
	}
    if (lock)
        sync_mutex_unlock(&t->locker);
    return r;
}

//int sip_uas_discard(struct sip_uas_transaction_t* t)
//{
//	sync_mutex_lock(&t->locker);
//	assert(t->ref > 0);
//	if(SIP_UAS_TRANSACTION_TERMINATED != t->status)
//		sip_uas_transaction_terminated();
//	sync_mutex_unlock(&t->locker);
//	
//	return sip_uas_transaction_release(t);
//}

int sip_uas_add_header(struct sip_uas_transaction_t* t, const char* name, const char* value)
{
	return sip_message_add_header(t->reply, name, value);
}

int sip_uas_add_header_int(struct sip_uas_transaction_t* t, const char* name, int value)
{
	return sip_message_add_header_int(t->reply, name, value);
}

int sip_uas_transaction_ondestroy(struct sip_uas_transaction_t* t, sip_transaction_ondestroy ondestroy, void* param)
{
    t->ondestroy = ondestroy;
    t->ondestroyparam = param;
    return 0;
}
