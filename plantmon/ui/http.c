/* http.c: see http.h */
#define _POSIX_C_SOURCE 200809L  /* strnlen */

#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "http.h"
#include "status_text.h"

enum http_parse_rc http_parse(const char *buf, size_t len, struct http_req *req)
{
	const char *end = NULL, *sp1, *sp2, *line_end, *q;
	size_t mlen, plen;

	for (size_t i = 0; i + 3 < len; i++)
		if (memcmp(buf + i, "\r\n\r\n", 4) == 0) {
			end = buf + i;
			break;
		}
	if (!end)
		return len >= HTTP_REQ_MAX ? HTTP_TOO_BIG : HTTP_MORE;
	if ((size_t)(end - buf) + 4 > HTTP_REQ_MAX)
		return HTTP_TOO_BIG;

	line_end = memchr(buf, '\r', (size_t)(end - buf) + 1);
	sp1 = memchr(buf, ' ', (size_t)(line_end - buf));
	if (!sp1)
		return HTTP_BAD;
	sp2 = memchr(sp1 + 1, ' ', (size_t)(line_end - sp1 - 1));
	if (!sp2)
		return HTTP_BAD;
	mlen = (size_t)(sp1 - buf);
	plen = (size_t)(sp2 - sp1 - 1);
	if (mlen == 0 || mlen >= sizeof(req->method) || plen == 0 || sp1[1] != '/')
		return HTTP_BAD;
	if ((size_t)(line_end - sp2 - 1) < 8 || memcmp(sp2 + 1, "HTTP/1.", 7) != 0)
		return HTTP_BAD;
	for (size_t i = 0; i < mlen; i++)
		if (buf[i] < 'A' || buf[i] > 'Z')
			return HTTP_BAD;
	q = memchr(sp1 + 1, '?', plen);
	if (q)
		plen = (size_t)(q - sp1 - 1);
	if (plen >= sizeof(req->path))
		return HTTP_BAD;   /* no route is that long anyway */
	for (size_t i = 0; i < plen; i++)
		if ((unsigned char)sp1[1 + i] <= ' ' || (unsigned char)sp1[1 + i] >= 0x7f)
			return HTTP_BAD;
	memcpy(req->method, buf, mlen);
	req->method[mlen] = '\0';
	memcpy(req->path, sp1 + 1, plen);
	req->path[plen] = '\0';
	return HTTP_OK;
}

enum http_route http_route(const struct http_req *req)
{
	static const struct { const char *path; enum http_route r; } routes[] = {
		{ "/", R_INDEX }, { "/app.js", R_APP_JS }, { "/style.css", R_STYLE_CSS },
		{ "/status.json", R_STATUS }, { "/events", R_EVENTS },
	};

	if (strcmp(req->method, "GET") != 0)
		return R_BAD_METHOD;
	for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++)
		if (strcmp(req->path, routes[i].path) == 0)
			return routes[i].r;
	return R_NOT_FOUND;
}

static int v4_ok(uint32_t a)   /* host byte order */
{
	return (a >> 24) == 127 ||                 /* 127/8 loopback */
	       (a >> 24) == 10 ||                  /* 10/8 */
	       (a >> 20) == ((172u << 4) | 1) ||   /* 172.16/12 */
	       (a >> 16) == ((192u << 8) | 168) || /* 192.168/16 */
	       (a >> 16) == ((169u << 8) | 254);   /* 169.254/16 link-local */
}

int http_peer_ok(const struct sockaddr *sa, socklen_t len)
{
	if (sa->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
		const struct sockaddr_in *in = (const struct sockaddr_in *)sa;

		return v4_ok(ntohl(in->sin_addr.s_addr));
	}
	if (sa->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
		const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
		static const unsigned char mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
		static const unsigned char loop[16] = { [15] = 1 };

		if (memcmp(b, mapped, 12) == 0)
			return v4_ok((uint32_t)b[12] << 24 | (uint32_t)b[13] << 16 |
			             (uint32_t)b[14] << 8 | b[15]);
		return memcmp(b, loop, 16) == 0 ||                /* ::1 */
		       (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) || /* fe80::/10 */
		       (b[0] & 0xfe) == 0xfc;                     /* fc00::/7 */
	}
	return 0;
}

struct out {
	char *p;
	size_t cap, n;
	int over;
};

static void put(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct out *o, const char *fmt, ...)
{
	va_list ap;
	int r;

	if (o->over)
		return;
	va_start(ap, fmt);
	r = vsnprintf(o->p + o->n, o->cap - o->n, fmt, ap);
	va_end(ap);
	if (r < 0 || (size_t)r >= o->cap - o->n)
		o->over = 1;
	else
		o->n += (size_t)r;
}

/* "key":"value" with JSON escaping; value is at most max bytes, maybe unterminated. */
static void put_str(struct out *o, const char *key, const char *s, size_t max)
{
	size_t len = strnlen(s, max);

	put(o, ",\"%s\":\"", key);
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c == '"' || c == '\\')
			put(o, "\\%c", c);
		else if (c < 0x20)
			put(o, "\\u%04x", c);
		else
			put(o, "%c", c);
	}
	put(o, "\"");
}

int http_status_json(const struct http_view *v, char *out, size_t cap)
{
	struct out o = { .p = out, .cap = cap, .over = cap == 0 };
	const struct pm_status *st = &v->st;

	put(&o, "{\"have_data\":%s,\"analyzer_silent\":%s", v->have ? "true" : "false",
	    v->silent ? "true" : "false");
	if (v->have) {
		put(&o, ",\"received_age_ms\":%llu,\"kind\":%u,\"state\":%u,\"reason\":%u,"
		        "\"sensors_ok\":%u,\"faults\":%u,\"flags\":%u,\"soil\":%u,\"temp\":%d,"
		        "\"rh\":%u,\"drying_rate\":%ld,\"time_to_threshold_s\":%lu,\"data_age_s\":%lu",
		    (unsigned long long)v->received_age_ms, st->kind, st->state, st->reason,
		    st->sensors_ok, st->faults, st->flags, st->soil, st->temp, st->rh,
		    (long)st->drying_rate, (unsigned long)st->time_to_threshold_s,
		    (unsigned long)st->data_age_s);
		put_str(&o, "state_name", pm_state_name(st->state), 32);
		put_str(&o, "reason_text", pm_reason_text(st->reason), 64);
		put_str(&o, "plant_name", st->plant_name, PM_NAME_LEN);
		put_str(&o, "species", st->species, PM_NAME_LEN);
	}
	put(&o, "}");
	return o.over ? -1 : (int)o.n;
}
