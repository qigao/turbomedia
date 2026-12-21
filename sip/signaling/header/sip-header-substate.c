#include "sip-header.h"
#include <stdio.h>

void sip_substate_free(struct sip_substate_t* substate)
{
	sip_params_free(&substate->params);
}

/*
Subscription-State = "Subscription-State" HCOLON substate-value *( SEMI subexp-params )
substate-value = "active" / "pending" / "terminated" / extension-substate
extension-substate = token
subexp-params = ("reason" EQUAL event-reason-value) / ("expires" EQUAL delta-seconds) / ("retry-after" EQUAL delta-seconds) / generic-param
event-reason-value = "deactivated" / "probation" / "rejected" / "timeout" / "giveup" / "noresource" / "invariant"/ event-reason-extension
event-reason-extension = token
*/
int sip_header_substate(const char* s, const char* end, struct sip_substate_t* substate)
{
	int r, i;
	const char* p;
	const struct sip_param_t* param;
	if (!substate)
		return -1;
	memset(substate, 0, sizeof(*substate));

	if (!s || s >= end)
		return -1;
	p = s;
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	substate->state.data = p;
	while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != ';')
		++p;
	substate->state.len = (size_t)(p - substate->state.data);
	if (0 == substate->state.len)
		return -1;

	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	if (p < end && ';' != *p)
		return -1;

	sip_params_init(&substate->params);

	// params
	r = 0;
	if (p < end && ';' == *p)
	{
		r = sip_header_params(';', p + 1, end, &substate->params);
		if (0 != r)
		{
			sip_substate_free(substate);
			return r;
		}

		for (i = 0; i < sip_params_count(&substate->params); i++)
		{
			param = sip_params_get(&substate->params, i);

			if (0 == sip_sv_compare_cstr(&param->name, "reason"))
			{
				substate->reason.data = param->value.data;
				substate->reason.len = param->value.len;
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "expires"))
			{
				substate->expires = (uint32_t)sip_sv_to_long(&param->value, NULL, 10);
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "retry-after"))
			{
				substate->retry = (uint32_t)sip_sv_to_long(&param->value, NULL, 10);
			}
		}
	}
	return r;
}

int sip_substate_write(const struct sip_substate_t* substate, char* data, const char* end)
{
	int n;
	char *p;
	if (!substate || !sip_sv_valid(&substate->state))
		return -1;

	p = data;
	if (!data || p >= end)
		return 0;
	n = snprintf(p, (size_t)(end - p), "%.*s", (int)substate->state.len, substate->state.data);
	if (n < 0) return n;
	if (n >= end - p) return (int)(end - data);
	p += n;

	if (sip_params_count(&substate->params) > 0)
	{
		if (p >= end) return (int)(end - data);
		*p++ = ';';
		n = sip_params_write(&substate->params, p, end, ';');
		if (n < 0) return n;
		p += n;
	}

	if (p < end) *p = '\0';
	return (int)(p - data);
}

#if defined(DEBUG) || defined(_DEBUG)
void sip_header_substate_test(void)
{
	char buf[64];
	const char* s;
	struct sip_substate_t substate;

	s = "active;expires=600000";
	assert(0 == sip_header_substate(s, s + strlen(s), &substate));
	assert(0 == sip_sv_compare_cstr(&substate.state, "active") && substate.expires == 600000);
	assert((int)strlen(s) == sip_substate_write(&substate, buf, buf + sizeof(buf)));
	assert(0 == strcmp(s, buf));
	sip_substate_free(&substate);
}
#endif
