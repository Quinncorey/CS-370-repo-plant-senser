/* test_http.c: the pure parts of plant-ui's dashboard server (http.c)
 *
 * usage: test_http
 * Request parsing (complete, partial, too big, malformed), the fixed route table
 * (a URL never reaches the disk), the LAN-only peer rule with the edges of every
 * range, and the exact JSON with escaping and the worst-case size.
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>

#include "check.h"
#include "http.h"
#include "plantmon_uapi.h"

static enum http_parse_rc parse(const char *s, struct http_req *req)
{
	return http_parse(s, strlen(s), req);
}

static int test_parse(void)
{
	struct http_req req;
	char big[HTTP_REQ_MAX + 16];

	CHECK(parse("GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n", &req) == HTTP_OK);
	CHECK(strcmp(req.method, "GET") == 0 && strcmp(req.path, "/status.json") == 0);
	CHECK(parse("GET /events?x=1 HTTP/1.0\r\n\r\n", &req) == HTTP_OK);
	CHECK(strcmp(req.path, "/events") == 0);                  /* query dropped */
	CHECK(parse("GET / HTTP/1.1\r\nHost: x\r\n", &req) == HTTP_MORE);   /* no end yet */
	CHECK(parse("GET / HT", &req) == HTTP_MORE);
	CHECK(parse("", &req) == HTTP_MORE);

	/* 2 KB with no end of head: refused, not waited on */
	memset(big, 'a', sizeof(big));
	memcpy(big, "GET / HTTP/1.1\r\nX: ", 19);
	CHECK(http_parse(big, HTTP_REQ_MAX, &req) == HTTP_TOO_BIG);
	CHECK(http_parse(big, HTTP_REQ_MAX - 1, &req) == HTTP_MORE);
	memcpy(big + HTTP_REQ_MAX - 2, "\r\n\r\n", 4);           /* ends 2 B past the cap */
	CHECK(http_parse(big, HTTP_REQ_MAX + 2, &req) == HTTP_TOO_BIG);

	/* malformed */
	CHECK(parse("\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("GET\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("GET /\r\n\r\n", &req) == HTTP_BAD);         /* no version */
	CHECK(parse("GET / FTP/1.1\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("get / HTTP/1.1\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("GETTINGLONG / HTTP/1.1\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("GET status.json HTTP/1.1\r\n\r\n", &req) == HTTP_BAD);  /* no leading / */
	CHECK(parse("GET /a\x01" "b HTTP/1.1\r\n\r\n", &req) == HTTP_BAD);
	CHECK(parse("GET /a\x7f HTTP/1.1\r\n\r\n", &req) == HTTP_BAD);
	memset(big, 'a', 100);
	memcpy(big, "GET /", 5);
	memcpy(big + 70, " HTTP/1.1\r\n\r\n", 14);
	CHECK(http_parse(big, 84, &req) == HTTP_BAD);            /* 65-char path */
	return 0;
}

static int test_route(void)
{
	struct http_req req = { "GET", "/" };

	CHECK(http_route(&req) == R_INDEX);
	strcpy(req.path, "/app.js");        CHECK(http_route(&req) == R_APP_JS);
	strcpy(req.path, "/style.css");     CHECK(http_route(&req) == R_STYLE_CSS);
	strcpy(req.path, "/status.json");   CHECK(http_route(&req) == R_STATUS);
	strcpy(req.path, "/events");        CHECK(http_route(&req) == R_EVENTS);
	strcpy(req.path, "/../etc/passwd"); CHECK(http_route(&req) == R_NOT_FOUND);
	strcpy(req.path, "/index.html");    CHECK(http_route(&req) == R_NOT_FOUND);
	strcpy(req.path, "//app.js");       CHECK(http_route(&req) == R_NOT_FOUND);
	strcpy(req.path, "/app.js/");       CHECK(http_route(&req) == R_NOT_FOUND);
	strcpy(req.method, "POST");
	strcpy(req.path, "/status.json");   CHECK(http_route(&req) == R_BAD_METHOD);
	strcpy(req.method, "HEAD");         CHECK(http_route(&req) == R_BAD_METHOD);
	return 0;
}

static int peer4(const char *ip)
{
	struct sockaddr_in in = { .sin_family = AF_INET };

	if (inet_pton(AF_INET, ip, &in.sin_addr) != 1)
		return -1;
	return http_peer_ok((struct sockaddr *)&in, sizeof(in));
}

static int peer6(const char *ip)
{
	struct sockaddr_in6 in = { .sin6_family = AF_INET6 };

	if (inet_pton(AF_INET6, ip, &in.sin6_addr) != 1)
		return -1;
	return http_peer_ok((struct sockaddr *)&in, sizeof(in));
}

static int test_peer(void)
{
	static const char *const ok4[] = { "127.0.0.1", "127.255.255.255", "10.0.0.1",
		"10.255.255.255", "172.16.0.0", "172.31.255.255", "192.168.0.1",
		"192.168.255.255", "169.254.1.1" };
	static const char *const no4[] = { "8.8.8.8", "0.0.0.0", "9.255.255.255", "11.0.0.0",
		"172.15.255.255", "172.32.0.0", "192.167.255.255", "192.169.0.0",
		"169.253.255.255", "128.0.0.1", "255.255.255.255" };
	static const char *const ok6[] = { "::1", "fe80::1", "febf::1", "fc00::1", "fdff::1",
		"::ffff:192.168.1.5", "::ffff:127.0.0.1" };
	static const char *const no6[] = { "2001:4860::8888", "::", "::2", "fec0::1", "fe00::1",
		"fb00::1", "fe::1", "::ffff:8.8.8.8", "::ffff:172.32.0.1" };
	struct sockaddr_in in = { .sin_family = AF_INET };

	for (size_t i = 0; i < sizeof(ok4) / sizeof(ok4[0]); i++)
		if (peer4(ok4[i]) != 1) { fprintf(stderr, "refused %s\n", ok4[i]); CHECK(0); }
	for (size_t i = 0; i < sizeof(no4) / sizeof(no4[0]); i++)
		if (peer4(no4[i]) != 0) { fprintf(stderr, "allowed %s\n", no4[i]); CHECK(0); }
	for (size_t i = 0; i < sizeof(ok6) / sizeof(ok6[0]); i++)
		if (peer6(ok6[i]) != 1) { fprintf(stderr, "refused %s\n", ok6[i]); CHECK(0); }
	for (size_t i = 0; i < sizeof(no6) / sizeof(no6[0]); i++)
		if (peer6(no6[i]) != 0) { fprintf(stderr, "allowed %s\n", no6[i]); CHECK(0); }
	/* a short address and an unknown family are refused */
	inet_pton(AF_INET, "127.0.0.1", &in.sin_addr);
	CHECK(http_peer_ok((struct sockaddr *)&in, sizeof(in) - 1) == 0);
	in.sin_family = AF_UNIX;
	CHECK(http_peer_ok((struct sockaddr *)&in, sizeof(in)) == 0);
	return 0;
}

static int test_json(void)
{
	char out[HTTP_JSON_MAX];
	struct http_view v;

	memset(&v, 0, sizeof(v));
	v.silent = 1;
	REQUIRE(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(strcmp(out, "{\"have_data\":false,\"analyzer_silent\":true}") == 0);

	v.have = 1;
	v.silent = 0;
	v.received_age_ms = 1234;
	v.st.kind = PM_PUSH_EVENT;
	v.st.state = PM_ST_WATER_SOON;
	v.st.reason = PM_RS_TOO_DRY;
	v.st.sensors_ok = PM_SENS_SOIL | PM_SENS_BME;
	v.st.flags = PS_F_SYNTH;
	v.st.soil = 4100;
	v.st.temp = -250;
	v.st.rh = 4000;
	v.st.drying_rate = -120;
	v.st.time_to_threshold_s = 108000;
	v.st.data_age_s = 5;
	strcpy(v.st.plant_name, "Fern");
	strcpy(v.st.species, "Boston fern");
	REQUIRE(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(strcmp(out, "{\"have_data\":true,\"analyzer_silent\":false,\"received_age_ms\":1234,"
	      "\"kind\":3,\"state\":2,\"reason\":1,\"sensors_ok\":3,\"faults\":0,\"flags\":1,"
	      "\"soil\":4100,\"temp\":-250,\"rh\":4000,\"drying_rate\":-120,"
	      "\"time_to_threshold_s\":108000,\"data_age_s\":5,\"state_name\":\"WATER_SOON\","
	      "\"reason_text\":\"too dry\",\"plant_name\":\"Fern\",\"species\":\"Boston fern\"}") == 0);

	/* no forecast stays the raw sentinel; the page decides how to show it */
	v.st.time_to_threshold_s = PM_TTT_NONE;
	REQUIRE(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(strstr(out, "\"time_to_threshold_s\":4294967295,") != NULL);

	/* escaping */
	strcpy(v.st.plant_name, "a\"b\\c\nd");
	REQUIRE(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(strstr(out, "\"plant_name\":\"a\\\"b\\\\c\\u000ad\",") != NULL);

	/* NUL-less names stay inside their 64 B */
	memset(v.st.plant_name, 'P', PM_NAME_LEN);
	memset(v.st.species, 'S', PM_NAME_LEN);
	REQUIRE(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(strstr(out, "PPPP\",\"species\":\"SSSS") != NULL);
	CHECK(strstr(out, "SSSS\"}") != NULL && strspn(strstr(out, "\"species\":\"") + 11, "S") == PM_NAME_LEN);

	/* worst case (every char escaped at 6 B) fits; a short buffer is refused */
	memset(v.st.plant_name, 0x01, PM_NAME_LEN);
	memset(v.st.species, 0x1f, PM_NAME_LEN);
	CHECK(http_status_json(&v, out, sizeof(out)) > 0);
	CHECK(http_status_json(&v, out, 100) == -1);
	CHECK(http_status_json(&v, out, 0) == -1);
	return 0;
}

int main(void)
{
	test_parse();
	test_route();
	test_peer();
	test_json();
	CHECK_DONE("test_http");
}
