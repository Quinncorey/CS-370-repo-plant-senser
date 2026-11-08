/* http.h: the pure parts of plant-ui's dashboard server (no sockets, no clock)
 *
 * http_parse() reads one request head from the bytes received so far; http_route()
 * maps it to one of a fixed set of routes, so no part of a URL ever becomes a disk
 * path; http_peer_ok() is the LAN-only rule; http_status_json() writes the state.
 * Decided 2026-11-05 (Quinn): bind to -l AND check every peer; at most
 * HTTP_MAX_CLIENTS clients, a HTTP_REQ_MAX request head, HTTP_REQ_TIMEOUT_MS to send
 * it; JSON carries the raw pm_status fields (the page converts units), plus
 * state_name/reason_text from status_text.c so the page keeps no second copy of
 * those tables.
 */
#ifndef PLANTMON_HTTP_H
#define PLANTMON_HTTP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include "proto.h"

#define HTTP_MAX_CLIENTS     8
#define HTTP_REQ_MAX         2048
#define HTTP_REQ_TIMEOUT_MS  5000
#define HTTP_JSON_MAX        1536   /* two 64 B names escaped at 6 B/char (768) + fields */

enum http_parse_rc {
	HTTP_MORE,      /* no end of head yet, still under HTTP_REQ_MAX */
	HTTP_OK,
	HTTP_TOO_BIG,   /* 431 */
	HTTP_BAD,       /* 400 */
};

struct http_req {
	char method[8];
	char path[64];   /* query string dropped */
};

enum http_parse_rc http_parse(const char *buf, size_t len, struct http_req *req);

enum http_route {
	R_NOT_FOUND,     /* 404 */
	R_BAD_METHOD,    /* 405 */
	R_INDEX,         /* GET /            -> index.html */
	R_APP_JS,        /* GET /app.js */
	R_STYLE_CSS,     /* GET /style.css */
	R_STATUS,        /* GET /status.json */
	R_EVENTS,        /* GET /events      -> SSE stream */
};

enum http_route http_route(const struct http_req *req);

/* 1: loopback, private or link-local (IPv4, IPv6, IPv4-mapped). 0: anything else. */
int http_peer_ok(const struct sockaddr *sa, socklen_t len);

/* What plant-ui serves: a copy of the shared state, taken under its lock. */
struct http_view {
	struct pm_status st;   /* only meaningful when have is set */
	int have, silent;
	uint64_t received_age_ms;
};

/* One JSON object into out. Length, or -1 if it doesn't fit. */
int http_status_json(const struct http_view *v, char *out, size_t cap);

#endif /* PLANTMON_HTTP_H */
