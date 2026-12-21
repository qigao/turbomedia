// RFC3216 20.42 Via (p179)
// Via: SIP/2.0/UDP erlang.bell-telephone.com:5060;branch=z9hG4bK87asdks7
// Via: SIP/2.0/UDP 192.0.2.1:5060;received=192.0.2.207;branch=z9hG4bK77asjd
// Via: SIP/2.0/UDP first.example.com:4000;ttl=16;maddr=224.2.0.1;branch=z9hG4bKa7c6a8dlze.1

// (p232)
/*
Via = ( "Via" / "v" ) HCOLON via-parm *(COMMA via-parm)
via-parm = sent-protocol LWS sent-by *( SEMI via-params )
via-params = via-ttl / via-maddr / via-received / via-branch / via-extension
via-ttl = "ttl" EQUAL ttl
via-maddr = "maddr" EQUAL host
via-received = "received" EQUAL (IPv4address / IPv6address)
via-branch = "branch" EQUAL token
via-extension = generic-param
sent-protocol = protocol-name SLASH protocol-version SLASH transport
protocol-name = "SIP" / token
protocol-version = token
transport = "UDP" / "TCP" / "TLS" / "SCTP" / other-transport
sent-by = host [ COLON port ]
ttl = 1*3DIGIT ; 0 to 255
*/

#include "sip-header.h"

void sip_via_free(struct sip_via_t* via)
{
	sip_params_free(&via->params);
}

static const char* sip_via_skip_ws(const char* p, const char* end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	return p;
}

static const char* sip_via_scan_token(const char* p, const char* end, vstr* out, const char* stop)
{
	const char* start = p;
	while (p < end && !strchr(stop, *p))
		++p;
	out->data = start;
	out->len = (size_t)(p - start);
	return p;
}

int sip_header_via(const char* s, const char* end, struct sip_via_t* via)
{
	int i, r;
	const char* p;
	const struct sip_param_t* param;
	if (!via)
		return -EINVAL;
	memset(via, 0, sizeof(*via));
	via->rport = -1;

	if (!s || s >= end)
		return -EINVAL;

	// SIP/2.0/UDP erlang.bell-telephone.com:5060;branch=z9hG4bK87asdks7
	p = sip_via_skip_ws(s, end);
	p = sip_via_scan_token(p, end, &via->protocol, "/,; \t\r\n");
	if (0 == via->protocol.len)
		return -EINVAL;

	p = sip_via_skip_ws(p, end);
	if (p >= end || '/' != *p)
		return -EINVAL;
	p = sip_via_skip_ws(p + 1, end);
	p = sip_via_scan_token(p, end, &via->version, "/,; \t\r\n");
	if (0 == via->version.len)
		return -EINVAL;

	p = sip_via_skip_ws(p, end);
	if (p >= end || '/' != *p)
		return -EINVAL;
	p = sip_via_skip_ws(p + 1, end);
	p = sip_via_scan_token(p, end, &via->transport, "/,; \t\r\n");
	if (0 == via->transport.len)
		return -EINVAL;

	if (p >= end || (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n'))
		return -EINVAL;
	p = sip_via_skip_ws(p, end);
	p = sip_via_scan_token(p, end, &via->host, ";, \t\r\n");
	if (0 == via->host.len)
		return -EINVAL;

	p = sip_via_skip_ws(p, end);
	if (p < end && ';' != *p)
		return -EINVAL;

	sip_params_init(&via->params);
	r = 0;
	if (p < end && ';' == *p)
	{
		r = sip_header_params(';', p + 1, end, &via->params);
		if (0 != r)
		{
			sip_via_free(via);
			return r;
		}

		for (i = 0; i < sip_params_count(&via->params); i++)
		{
			param = sip_params_get(&via->params, i);

			if (0 == sip_sv_compare_cstr(&param->name, "branch"))
			{
				via->branch.data = param->value.data;
				via->branch.len = param->value.len;
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "maddr"))
			{
				via->maddr.data = param->value.data;
				via->maddr.len = param->value.len;
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "received"))
			{
				via->received.data = param->value.data;
				via->received.len = param->value.len;
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "ttl"))
			{
				via->ttl = (int)sip_sv_to_long(&param->value, NULL, 10);
			}
			else if (0 == sip_sv_compare_cstr(&param->name, "rport"))
			{
				via->rport = sip_sv_valid(&param->value) ? (int)sip_sv_to_long(&param->value, NULL, 10) : -1;
			}
		}
	}

	return r;
}

int sip_header_vias(const char* s, const char* end, struct sip_vias_t* vias)
{
	int r;
	const char* p;
	struct sip_via_t v;

	for (r = 0; 0 == r && s && s < end; s = p + 1)
	{
		// filter ","
		p = strpbrk(s, ",\"");
		while (p && p < end && '"' == *p)
		{
			p = strchr(p + 1, '"');
			if (p && p < end)
				p = strpbrk(p + 1, ",\"");
		}
		if (!p || p >= end)
			p = end;

		r = sip_header_via(s, p, &v);
		if (0 == r)
			r = sip_vias_push(vias, &v);
		if (r != 0)
			sip_via_free(&v);
	}

	return r;
}

// SIP/2.0/UDP pc33.atlanta.com;branch=z9hG4bK776asdhds
int sip_via_write(const struct sip_via_t* via, char* data, const char* end)
{
	int n;
	char* p;
	if (!sip_sv_valid(&via->protocol) || !sip_sv_valid(&via->version) || !sip_sv_valid(&via->transport) || !sip_sv_valid(&via->host))
		return -1;

	p = data;
	if (!data || p >= end) return 0;
	n = snprintf(p, (size_t)(end - p), "%.*s/%.*s/%.*s %.*s", (int)via->protocol.len, via->protocol.data, (int)via->version.len, via->version.data, (int)via->transport.len, via->transport.data, (int)via->host.len, via->host.data);
	if (n < 0) return n;
	if (n >= end - p) return (int)(end - data);
	p += n;

	if (sip_params_count(&via->params) > 0)
	{
		if (p >= end) return (int)(end - data);
		*p++ = ';';
		n = sip_params_write(&via->params, p, end, ';');
		if (n < 0) return n;
		p += n;
	}

	if (p < end) *p = '\0';
	return (int)(p - data);
}

const vstr* sip_vias_top_branch(const struct sip_vias_t* vias)
{
	const struct sip_via_t *via;
	via = sip_vias_get(vias, 0);
	return via ? &via->branch : NULL;
}

//const vstr* sip_via_branch(const struct sip_via_t* via)
//{
//	return sip_params_find_string(&via->params, "branch");
//}

#if defined(DEBUG) || defined(_DEBUG)
void sip_header_via_test(void)
{
	char p[1024];
	const char* s;
	const struct sip_via_t* v;
	struct sip_via_t via;
	struct sip_vias_t vias;

	s = "SIP/2.0/UDP erlang.bell-telephone.com:5060;branch=z9hG4bK87asdks7";
	assert(0 == sip_header_via(s, s + strlen(s), &via)); v = &via;
	assert(0 == sip_sv_compare_cstr(&v->protocol, "SIP") && 0 == sip_sv_compare_cstr(&v->version, "2.0") && 0 == sip_sv_compare_cstr(&v->transport, "UDP") && 0 == sip_sv_compare_cstr(&v->host, "erlang.bell-telephone.com:5060"));
	assert(1 == sip_params_count(&v->params) && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->name, "branch") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->value, "z9hG4bK87asdks7"));
	assert(0 == sip_sv_compare_cstr(&v->branch, "z9hG4bK87asdks7"));
	assert(sip_via_write(v, p, p + sizeof(p)) < sizeof(p) && 0 == strcmp(s, p));
	sip_via_free(&via);

	sip_vias_init(&vias);
	s = "SIP/2.0/UDP first.example.com:4000;ttl=16;maddr=224.2.0.1;branch=z9hG4bKa7c6a8dlze.1,SIP/2.0/UDP erlang.bell-telephone.com:5060;branch=z9hG4bK87asdks7";
	assert(0 == sip_header_vias(s, s + strlen(s), &vias) && 2 == sip_vias_count(&vias));
	v = sip_vias_get(&vias, 0);
	assert(0 == sip_sv_compare_cstr(&v->protocol, "SIP") && 0 == sip_sv_compare_cstr(&v->version, "2.0") && 0 == sip_sv_compare_cstr(&v->transport, "UDP") && 0 == sip_sv_compare_cstr(&v->host, "first.example.com:4000"));
	assert(3 == sip_params_count(&v->params) && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 2)->name, "branch") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 2)->value, "z9hG4bKa7c6a8dlze.1"));
	assert(0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->name, "ttl") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->value, "16"));
	assert(0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 1)->name, "maddr") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 1)->value, "224.2.0.1"));
	assert(v->ttl == 16 && 0 == sip_sv_compare_cstr(&v->maddr, "224.2.0.1") && 0 == sip_sv_compare_cstr(&v->branch, "z9hG4bKa7c6a8dlze.1"));
	v = sip_vias_get(&vias, 1);
	assert(0 == sip_sv_compare_cstr(&v->protocol, "SIP") && 0 == sip_sv_compare_cstr(&v->version, "2.0") && 0 == sip_sv_compare_cstr(&v->transport, "UDP") && 0 == sip_sv_compare_cstr(&v->host, "erlang.bell-telephone.com:5060"));
	assert(1 == sip_params_count(&v->params) && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->name, "branch") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->value, "z9hG4bK87asdks7"));
	assert(0 == sip_sv_compare_cstr(&v->branch, "z9hG4bK87asdks7"));
	sip_vias_free(&vias);

	sip_vias_init(&vias);
	s = "SIP/2.0/UDP [2001:db8::9:1];received=[2001:db8::9:255];branch=z9hG4bKas3-111";
	assert(0 == sip_header_vias(s, s + strlen(s), &vias) && 1 == sip_vias_count(&vias));
	v = sip_vias_get(&vias, 0);
	assert(0 == sip_sv_compare_cstr(&v->protocol, "SIP") && 0 == sip_sv_compare_cstr(&v->version, "2.0") && 0 == sip_sv_compare_cstr(&v->transport, "UDP") && 0 == sip_sv_compare_cstr(&v->host, "[2001:db8::9:1]"));
	assert(2 == sip_params_count(&v->params));
	assert(0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->name, "received") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 0)->value, "[2001:db8::9:255]"));
	assert(0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 1)->name, "branch") && 0 == sip_sv_compare_cstr(&sip_params_get(&v->params, 1)->value, "z9hG4bKas3-111"));
	assert(0 == sip_sv_compare_cstr(&v->received, "[2001:db8::9:255]") && 0 == sip_sv_compare_cstr(&v->branch, "z9hG4bKas3-111"));
	sip_vias_free(&vias);
}
#endif
