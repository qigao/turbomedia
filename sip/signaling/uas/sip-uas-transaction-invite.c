/*
									  |INVITE
									  |pass INV to TU
				   INVITE             V send 100 if TU won't in 200 ms
				   send response+------------+
					   +--------|            |--------+ 101-199 from TU
					   |        |            |        | send response
					   +------->|            |<-------+
								| Proceeding |
								|            |--------+ Transport Err.
								|            |        | Inform TU
								|            |<-------+
								+------------+
				   300-699 from TU |    |2xx from TU
				   send response   |    |send response
					+--------------+    +------------+
					|                                |
   INVITE           V          Timer G fires         |
   send response +-----------+ send response         |
		+--------|           |--------+              |
		|        |           |        |              |
		+------->| Completed |<-------+      INVITE  |  Transport Err.
				 |           |               -       |  Inform TU
		+--------|           |----+          +-----+ |  +---+
		|        +-----------+    | ACK      |     | v  |   v
		|          ^   |          | -        |  +------------+
		|          |   |          |          |  |            |---+ ACK
		+----------+   |          |          +->|  Accepted  |   | to TU
		Transport Err. |          |             |            |<--+
		Inform TU      |          V             +------------+
					   |      +-----------+        |  ^     |
					   |      |           |        |  |     |
					   |      | Confirmed |        |  +-----+
					   |      |           |        |  2xx from TU
		 Timer H fires |      +-----------+        |  send response
		 -             |          |                |
					   |          | Timer I fires  |
					   |          | -              | Timer L fires
					   |          V                | -
					   |        +------------+     |
					   |        |            |<----+
					   +------->| Terminated |
								|            |
								+------------+

					Figure 7: INVITE server transaction
*/

#include "sip-uas-transaction.h"
#include "sip-internal.h"

static void sip_uas_transaction_onretransmission(void* usrptr);

static struct sip_dialog_t* sip_uas_create_dialog(const struct sip_message_t* req, const struct sip_message_t* reply)
{
    struct sip_dialog_t* dialog;
    dialog = sip_dialog_create();
    if(!dialog)
        return NULL; // memory error
    
    if(0 != sip_dialog_init_uas(dialog, req))
    {
        assert(0);
        sip_dialog_release(dialog);
        return NULL;
    }

	// update dialog remote tag
	if (!sip_sv_valid(&dialog->local.uri.tag) && sip_sv_valid(&reply->to.tag))
		sip_dialog_setlocaltag(dialog, &reply->to.tag);
    
    return dialog;
}

// Figure 7: INVITE server transaction (p136)
static int sip_uas_transaction_inivte_change_state(struct sip_uas_transaction_t* t, const struct sip_message_t* req)
{
	switch (t->status)
	{
	case SIP_UAS_TRANSACTION_ACCEPTED:
	case SIP_UAS_TRANSACTION_COMPLETED:
		if (sip_message_isack(req))
			t->status = SIP_UAS_TRANSACTION_CONFIRMED;
		break;
	}

	return t->status;
}

int sip_uas_transaction_invite_input(struct sip_uas_transaction_t* t, const struct sip_message_t* req, void* param)
{
	char ptr[256];
	vstr id;
	int r, status, oldstatus;

	r = 0;
	oldstatus = t->status;
	status = sip_uas_transaction_inivte_change_state(t, req);

	switch (status)
	{
	case SIP_UAS_TRANSACTION_INIT:
        t->dialog = sip_uas_create_dialog(req, t->reply);
        if(!t->dialog) return 0;
		if (t->dialog->state == DIALOG_ERALY && req->to.tag.len > 0)
			t->dialog->state = DIALOG_CONFIRMED; // re-invite
		sip_dialog_id(&id, t->dialog, ptr, sizeof(ptr)); // always has dialog id

		//assert(t->param == t->initparam);
        
		// notify user
		t->status = SIP_UAS_TRANSACTION_TRYING;
		// re-invite: 488 (Not Acceptable Here)
		r = t->handler->oninvite
			? t->handler->oninvite(param, req, t, t->dialog->state == DIALOG_CONFIRMED ? t->dialog : NULL, &id, req->payload, req->size)
			: sip_uas_reply(t, 501, NULL, 0, param);
		// TODO: add timer here, send 100 trying
		if (0 != r && SIP_UAS_TRANSACTION_TRYING == t->status)
		{
			// user ignore/discard
			sip_uas_transaction_terminated(t);
		}
		break;

	case SIP_UAS_TRANSACTION_TRYING:
		// duplication message
		// discard and reply trying

		// When a 100 (Trying) response is generated, any Timestamp header field
		// present in the request MUST be copied into this 100 (Trying) response.
		// If there is a delay in generating the response, the UAS
		// SHOULD add a delay value into the Timestamp value in the response.
		//sip_uas_transaction_invite_reply(t, 100, NULL, 0);

		// goto proceeding on user rely
		//t->status = SIP_UAS_TRANSACTION_PROCEEDING;
		break;

	case SIP_UAS_TRANSACTION_PROCEEDING:
		// send last 1xx reply
		r = sip_uas_transaction_dosend(t, param);
		// ignore transport error(client will retransmission request)
		break;

	case SIP_UAS_TRANSACTION_COMPLETED:
		// do nothing
		// internal timer will send completed reply repeat
		// until recv ack
		
		// send last 3xx-6xx reply
		r = sip_uas_transaction_dosend(t, param);
		break;

	case SIP_UAS_TRANSACTION_ACCEPTED:
		// While in the "Accepted" state, any retransmissions of the INVITE
		// received will match this transaction state machine and will be
		// absorbed by the machine without changing its state. These
		// retransmissions are not passed onto the TU.

		// send last 2xx reply
		r = sip_uas_transaction_dosend(t, param);
		break;

	case SIP_UAS_TRANSACTION_CONFIRMED:
		if (oldstatus == SIP_UAS_TRANSACTION_ACCEPTED)
		{
            // update dialog target
            sip_dialog_target_refresh(t->dialog, req);
            
			if(t->dialog->state == DIALOG_ERALY) // re-invite
                t->dialog->state = DIALOG_CONFIRMED;

			sip_dialog_id(&id, t->dialog, ptr, sizeof(ptr));
			if (t->handler->onack)
				r = t->handler->onack(param, req, t, t->dialog, &id, 200, req->payload, req->size);

			// start timer I, wait for all inflight ACK
			sip_uas_transaction_timewait(t, t->reliable ? 1 : TIMER_I);
		}
		else if (oldstatus == SIP_UAS_TRANSACTION_COMPLETED)
		{
			// start timer I, wait for all inflight ACK
			sip_uas_transaction_timewait(t, t->reliable ? 1 : TIMER_I);
		}
		else
		{
			assert(oldstatus == SIP_UAS_TRANSACTION_CONFIRMED);
		}

        break;

	case SIP_UAS_TRANSACTION_TERMINATED:
		// do nothing, wait for timer-I
		break;

	default:
		assert(0);
	}

	return r;
}

int sip_uas_transaction_invite_reply(struct sip_uas_transaction_t* t, int code, const void* data, int bytes, void* param)
{
	// fix timeout(triggle by timer) before reply any code
	assert(SIP_UAS_TRANSACTION_ACCEPTED != t->status && SIP_UAS_TRANSACTION_COMPLETED != t->status); // 200~700 reply once only
	if (SIP_UAS_TRANSACTION_TRYING != t->status && SIP_UAS_TRANSACTION_PROCEEDING != t->status)
		return 0; // discard

	t->reply->u.s.code = code;
	t->reply->u.s.reason.data = sip_reason_phrase(code);
	t->reply->u.s.reason.len = strlen(t->reply->u.s.reason.data);
	t->reply->payload = data;
	t->reply->size = bytes;
	t->size = sip_message_write(t->reply, t->data, sizeof(t->data));
	if (t->size < 1 || (size_t)t->size >= sizeof(t->data))
		return -E2BIG;

    // set early dialog local url tag/target
    if(sip_message_isinvite(t->reply) && t->dialog && !sip_sv_valid(&t->dialog->local.uri.tag))
    {
        assert(sip_sv_valid(&t->reply->to.tag));
        sip_dialog_setlocaltag(t->dialog, &t->reply->to.tag);
		sip_dialog_set_local_target(t->dialog, t->reply);
    }

	if (100 <= code && code < 200)
	{
		// provisional response
		t->status = SIP_UAS_TRANSACTION_PROCEEDING;
	}
	else if (200 <= code && code < 300)
	{
		// If a UAS generates a 2xx response and never receives an ACK, it
		// SHOULD generate a BYE to terminate the dialog.

		// The server transaction MUST NOT generate 2xx retransmissions on its own

		// rfc6026
		t->status = SIP_UAS_TRANSACTION_ACCEPTED;
	}
	else if (300 <= code && code < 700)
	{
		t->status = SIP_UAS_TRANSACTION_COMPLETED;
	}
	else
	{
		assert(0);
		return -1; // invalid code
	}
    
	if (SIP_UAS_TRANSACTION_COMPLETED == t->status || SIP_UAS_TRANSACTION_ACCEPTED == t->status)
	{
		// If the SIP element's TU (Transaction User) issues a 2xx response for
		// this transaction while the state machine is in the "Proceeding"
		// state, the state machine MUST transition to the "Accepted" state and
		// set Timer L to 64*T1

		t->retries = 1;
		if (!t->reliable) { // UDP
			t->timerg = sip_uas_start_timer(t->agent, t, TIMER_G, sip_uas_transaction_onretransmission);
		}
		sip_uas_transaction_timeout(t, TIMER_H);
		assert(t->timerh && (t->reliable || t->timerg));
	}
	else
	{
		// proceding timeout
		sip_uas_transaction_timeout(t, TIMER_H);
	}

    return sip_uas_transaction_dosend(t, param);
}

static void sip_uas_transaction_onretransmission(void* usrptr)
{
	int r, timeout;
	struct sip_uas_transaction_t* t;
	t = (struct sip_uas_transaction_t*)usrptr;
	sync_mutex_lock(&t->locker);
	sip_uas_stop_timer(t->agent, t, &t->timerg); // hijack free timer only, don't release transaction
	
	if (t->status < SIP_UAS_TRANSACTION_CONFIRMED)
	{
		assert(SIP_UAS_TRANSACTION_COMPLETED == t->status || SIP_UAS_TRANSACTION_ACCEPTED == t->status);
		r = sip_uas_transaction_dosend(t, t->initparam); // fixme
		if (0 != r)
		{
			// 8.1. 3.1 Transaction Layer Errors (p42)
			//r = t->handler.onack(t->initparam, t, t->session, (t->dialog && t->dialog->state == DIALOG_CONFIRMED) ? t->dialog : NULL, 503/*Service Unavailable*/, NULL, 0);
		}

		assert(!t->reliable);
		int shift = t->retries < 10 ? t->retries : 10;
		if (t->retries < 10)
			++t->retries;
		timeout = T1 * (1 << shift);
		t->timerg = sip_uas_start_timer(t->agent, t, sip_int_min(t->t2, sip_int_max(T1, timeout)), sip_uas_transaction_onretransmission);
	}

	sync_mutex_unlock(&t->locker);
	sip_uas_transaction_release(t);
}
