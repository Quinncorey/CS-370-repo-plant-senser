/* plant-analyzer.c: drying model + forecast, fed from the store's log, pushed over UDS
 *
 * Owner: Larry (claimed 2026-12-02). This is "the intelligence": all of it is ours.
 * No LLM/cloud calls, no pretrained models, no network (graded boundary in CLAUDE.md).
 *
 * In:  the store's 8 B mq doorbell (proto.h). The doorbell only says "the log grew";
 *      the records are read from the log itself (plog_iter_*) from our own cursor,
 *      the same path as the startup rebuild, so live and rebuilt views agree
 *      (ruling 3). Records already hold soil as 0.01 % of range.
 *      Plant + species profile from plants.db (plantdb_load_profiles), read-only.
 * Out: pm_status pushes on PM_UDS_PATH (proto.h): SNAPSHOT on accept, PERIODIC after
 *      each 1/min model pass, EVENT on a state change or a button press.
 *
 * One thread, one poll() loop (decided 2026-12-02, replaces the T1-T4 + mutex plan):
 *   signalfd   SIGTERM/SIGINT -> clean exit; SIGHUP -> reload plants.db
 *   timerfd    1 s tick: heartbeat + a model pass; every 60th tick also logs a MODEL
 *              line and sends the PERIODIC push
 *   mq fd      doorbell -> read new records from the log, then a model pass
 *   UDS        listener + up to PM_UDS_MAX_CLIENTS subscribers. Clients never write:
 *              readable means hung up (or broke the rule) -> closed. Sends are
 *              MSG_DONTWAIT; a client whose send fails is dropped and reconnects.
 * The heartbeat only beats from the loop, so a stuck loop stops beating and the
 * supervisor restarts us. No locks: nothing is shared between threads.
 *
 * The model pass is cheap (<= 4320 points), so it runs every second and after each
 * doorbell: a button press or a fault changes the state within ~1 s, not 1 min.
 *
 * Model (analyzer/model.[ch], a pure function), numbers ruled 2026-10-24:
 *  - slope: least squares of soil vs mono_s over the last W = 12 h, or since the fit
 *    last restarted if shorter. PS_F_SOIL_INVALID records are skipped.
 *  - forecast needs 3 h since the restart AND >= 80 % of the expected aggregates.
 *    time to threshold = (soil - species min) / -rate, only while drying.
 *  - the fit restarts (analyzer/window.[ch]) on: PM_EV_BUTTON; soil >= 10 points
 *    above its 5 min minimum (watering); PM_EV_BOOT, a new boot number, a seq jump,
 *    or mono_s going backwards.
 *  - states, first match wins: SENSOR_FAULT (store IO fault, no new record for
 *    > 30 s on our own clock, probe invalid), WATER_NOW, OVERWATERED, ENV_WARNING,
 *    NOT_READY (not enough data), WATER_SOON (forecast < N = 24 h), OK (incl. not
 *    drying). Every change logs STATE from=... to=... reason=...
 * Profile: the first active plant with a sensor channel in plants.db. If it can't be
 * loaded at startup: PROFILE_LOAD_FAILED using=default (built-in limits below).
 * Replay: rates use the records' mono_s (recording time), so replayed rates stay true;
 * data age and staleness use our clock since the last new record, never mono_s.
 * Relay: out of scope (decided 2026-12-02).
 *
 * Flags of every record used are OR'd into each push, and log lines carry
 * [SYNTH]/[REPLAY] after the first such record, so made-up data stays labeled.
 * SIGHUP: reload plants.db. Success: PROFILE_RELOADED, a model pass, and an EVENT push
 * if the state or the plant's name changed. Failure: the profile in use is kept,
 * PROFILE_LOAD_FAILED using=previous (or using=default if none ever loaded).
 * Exit codes: 0 clean (SIGTERM/SIGINT, or the supervisor is gone), 1 startup failure,
 * 2 runtime failure.
 */
#define _GNU_SOURCE  /* signalfd, timerfd */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <inttypes.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#include "heartbeat.h"
#include "model.h"
#include "plantdb.h"
#include "plantmon_uapi.h"
#include "plog.h"
#include "proto.h"
#include "window.h"

#define DEFAULT_DIR  "/var/lib/plantmon/log"
#define DEFAULT_DB   "/var/lib/plantmon/plants.db"
#define MODEL_LOG_TICKS 60  /* a MODEL line (and, from A4, a PERIODIC push) per minute */

/* Used when plants.db can't give us a plant: broad houseplant limits, not a species. */
static const struct model_profile default_profile = {
	.soil_min = 3000, .soil_max = 8000, .temp_min = 1000, .temp_max = 3200,
	.rh_min = 2000, .rh_max = 8000,
};

struct analyzer {
	const char *dir, *mq_name, *sock_path, *db_path;
	int sig_fd, tick_fd;
	mqd_t mq;
	struct window *win;
	int log_ok;           /* the log could be read at least once */
	int log_fail_logged;  /* LOG_UNREADABLE already said (once per outage) */
	uint64_t bad_segs;    /* sealed segments skipped as corrupt */
	uint64_t bad_msgs;    /* doorbells with the wrong size or version */
	uint8_t store_status; /* PM_STORE_F_* from the newest doorbell */
	uint64_t last_new_ns; /* our CLOCK_MONOTONIC when the newest aggregate arrived */
	struct model_params params;
	struct model_profile profile;
	char plant_name[PM_NAME_LEN], species[PM_NAME_LEN];
	int profile_from_db;  /* 0: running on default_profile */
	struct model_out out; /* newest model pass */
	int have_out;
	int button;           /* a PM_EV_BUTTON arrived since the last push decision */
	int listen_fd;
	int cl[PM_UDS_MAX_CLIENTS];  /* subscribers, -1 = free slot */
	unsigned ticks;
	int stop, rc;
};

static struct window window;  /* 138 KB: static, not on the stack */

/* --- logging: one whole line per write(), like the other daemons --- */

#define LOG_LINE_MAX 512
_Static_assert(LOG_LINE_MAX <= 4096, "a log line must fit in PIPE_BUF");

/* [SYNTH]/[REPLAY] on every line once the newest record carries them; lines before
 * the first record carry no data and stay unlabeled. The loop is the only thread. */
static unsigned log_label;

static const char *label_tag(void)
{
	return (log_label & PS_F_SYNTH)
		? ((log_label & PS_F_REPLAY) ? " [SYNTH] [REPLAY]" : " [SYNTH]")
		: ((log_label & PS_F_REPLAY) ? " [REPLAY]" : "");
}

static void log_write(const char *p, size_t len)
{
	while (len > 0) {
		ssize_t w = write(STDERR_FILENO, p, len);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;  /* stderr itself failed: nowhere left to report it */
		}
		p += w;
		len -= (size_t)w;
	}
}

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logmsg(const char *fmt, ...)
{
	static const char prefix[] = "plant-analyzer: ", cut[] = "...[CUT]";
	const char *tag = label_tag();
	char line[LOG_LINE_MAX];
	size_t taglen = strlen(tag);
	size_t room = sizeof(line) - taglen - 1;  /* text ends before the tag + '\n' */
	size_t len = sizeof(prefix) - 1;
	int saved = errno, n;
	va_list ap;

	memcpy(line, prefix, len);
	va_start(ap, fmt);
	n = vsnprintf(line + len, room - len, fmt, ap);
	va_end(ap);
	if (n < 0) {
		memcpy(line + len, "LOG_FORMAT_ERROR", 16);
		n = 16;
	}
	if ((size_t)n >= room - len) {  /* didn't fit: keep what did, mark the cut */
		len = room - 1;
		memcpy(line + len - (sizeof(cut) - 1), cut, sizeof(cut) - 1);
	} else {
		len += (size_t)n;
	}
	memcpy(line + len, tag, taglen);
	len += taglen;
	line[len++] = '\n';
	log_write(line, len);
	errno = saved;
}

/* --- setup --- */

/* Blocks SIGTERM/SIGINT/SIGHUP and returns a signalfd for them, or -1. */
static int signals_setup(void)
{
	sigset_t set;
	int fd;

	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
		logmsg("sigprocmask: %s", strerror(errno));
		return -1;
	}
	fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	if (fd < 0)
		logmsg("signalfd: %s", strerror(errno));
	return fd;
}

/* A 1 s periodic CLOCK_MONOTONIC timerfd, or -1. */
static int tick_setup(void)
{
	struct itimerspec its = { .it_interval = { HB_PERIOD_S, 0 }, .it_value = { HB_PERIOD_S, 0 } };
	int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

	if (fd < 0) {
		logmsg("timerfd_create: %s", strerror(errno));
		return -1;
	}
	if (timerfd_settime(fd, 0, &its, NULL) != 0) {
		logmsg("timerfd_settime: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Opens (creating if needed) the doorbell queue; refuses attrs that don't match proto.h. */
static mqd_t mq_setup(const char *name)
{
	struct mq_attr want = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = PM_MQ_MSGSIZE }, got;
	mqd_t q = mq_open(name, O_RDONLY | O_CREAT | O_NONBLOCK | O_CLOEXEC, 0660, &want);

	if (q == (mqd_t)-1) {
		logmsg("mq_open %s: %s", name, strerror(errno));
		return q;
	}
	if (mq_getattr(q, &got) != 0) {
		logmsg("mq_getattr %s: %s", name, strerror(errno));
		goto bad;
	}
	if (got.mq_maxmsg != PM_MQ_DEPTH || got.mq_msgsize != (long)PM_MQ_MSGSIZE) {
		logmsg("mq %s: depth %ld msgsize %ld, want %d/%zu",
		       name, got.mq_maxmsg, got.mq_msgsize, PM_MQ_DEPTH, PM_MQ_MSGSIZE);
		goto bad;
	}
	return q;
bad:
	if (mq_close(q) != 0)
		logmsg("mq_close: %s", strerror(errno));
	return (mqd_t)-1;
}

/*
 * Reads every record after our cursor (from seq 0 on the first call) into the
 * window. live = 0 for the startup rebuild: fit restarts are counted, not logged
 * one by one. 0, or -1: the log can't be opened (we stay up; the store owns it).
 */
static int read_log(struct analyzer *a, int live)
{
	struct window *w = a->win;
	uint64_t aggs_before = w->aggs;
	struct plog_iter *it;
	struct plog_rec r;
	int n;

	it = plog_iter_open(a->dir, w->have_seq ? w->next_seq : 0);
	if (!it) {
		if (!a->log_fail_logged)
			logmsg("LOG_UNREADABLE dir=%s: %s", a->dir, strerror(errno));
		a->log_fail_logged = 1;
		return -1;
	}
	if (a->log_fail_logged)
		logmsg("LOG_READABLE dir=%s", a->dir);
	a->log_fail_logged = 0;
	a->log_ok = 1;

	while ((n = plog_iter_next(it, &r)) != 0) {
		enum win_reset why;

		if (n < 0) {  /* corrupt record in a sealed segment: the iterator moved on */
			a->bad_segs++;
			logmsg("LOG_CORRUPT_SEGMENT skipped (total %" PRIu64 ")", a->bad_segs);
			continue;
		}
		why = win_add(w, &r);
		log_label = w->newest_flags & (PS_F_SYNTH | PS_F_REPLAY);
		if (live && why != WIN_RS_NONE)
			logmsg("FIT_RESET reason=%s seq=%" PRIu64, win_reset_name(why), r.seq);
		if (live && why == WIN_RS_BUTTON)
			a->button = 1;
	}
	plog_iter_close(it);
	if (w->aggs != aggs_before)
		a->last_new_ns = now_ns();
	return 0;
}

/* Record units from plantdb's doubles (percent, C), clamped to the field's range. */
static uint16_t to_u16(double v)
{
	v = round(v * 100.0);
	return v < 0 ? 0 : v > 65535 ? 65535 : (uint16_t)v;
}

static int16_t to_s16(double v)
{
	v = round(v * 100.0);
	return v < -32768 ? -32768 : v > 32767 ? 32767 : (int16_t)v;
}

/*
 * Loads the first active plant with a sensor channel (one pot per device).
 * 0: a->profile/plant_name/species set. -1: logged; a->* untouched.
 */
static int profile_load(struct analyzer *a)
{
	struct plant_profile *pp = NULL, *pick = NULL;
	sqlite3 *db;
	size_t n = 0;

	db = plantdb_open(a->db_path, 1);
	if (!db) {
		logmsg("plants.db %s: cannot open", a->db_path);
		return -1;
	}
	if (plantdb_load_profiles(db, &pp, &n) != 0) {
		logmsg("plants.db %s: cannot load profiles", a->db_path);
		plantdb_close(db);
		return -1;
	}
	plantdb_close(db);
	for (size_t i = 0; i < n && !pick; i++)
		if (pp[i].channel >= 0)
			pick = &pp[i];
	if (!pick) {
		logmsg("plants.db %s: no active plant with a sensor channel (%zu plant(s))",
		       a->db_path, n);
		free(pp);
		return -1;
	}
	a->profile.soil_min = to_u16(pick->moisture_min_pct);
	a->profile.soil_max = to_u16(pick->moisture_max_pct);
	a->profile.temp_min = to_s16(pick->temp_min_c);
	a->profile.temp_max = to_s16(pick->temp_max_c);
	a->profile.rh_min = to_u16(pick->humidity_min_pct);
	a->profile.rh_max = to_u16(pick->humidity_max_pct);
	snprintf(a->plant_name, sizeof(a->plant_name), "%s", pick->name);
	snprintf(a->species, sizeof(a->species), "%s", pick->species);
	logmsg("PROFILE plant=\"%s\" species=%s soil=%u..%u temp=%d..%d rh=%u..%u",
	       a->plant_name, a->species, a->profile.soil_min, a->profile.soil_max,
	       a->profile.temp_min, a->profile.temp_max, a->profile.rh_min, a->profile.rh_max);
	free(pp);
	return 0;
}

static uint32_t data_age_s(const struct analyzer *a)
{
	uint64_t d;

	if (a->last_new_ns == 0)
		return 0;  /* nothing ever arrived: the window is empty, NOT_READY anyway */
	d = (now_ns() - a->last_new_ns) / 1000000000u;
	return d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
}

static void log_model(const struct analyzer *a, const char *what)
{
	const struct model_out *o = &a->out;
	char ttt[24];

	if (o->time_to_threshold_s == PM_TTT_NONE)
		snprintf(ttt, sizeof(ttt), "none");
	else
		snprintf(ttt, sizeof(ttt), "%u", o->time_to_threshold_s);
	logmsg("%s state=%s reason=%s soil=%u rate_h=%d ttt_s=%s points=%u span_s=%u age_s=%u",
	       what, model_state_name(o->state), model_reason_name(o->reason), o->soil,
	       o->drying_rate, ttt, o->fit_points, o->fit_span_s, data_age_s(a));
}

/* Runs the model; logs STATE on a change. Returns 1 if the state changed. */
static int model_pass(struct analyzer *a)
{
	struct model_out o;
	uint8_t from;
	int first = !a->have_out;

	model_run(a->win, &a->profile, &a->params, data_age_s(a), a->store_status, &o);
	from = a->out.state;
	if (!first && o.state == a->out.state && o.reason == a->out.reason) {
		a->out = o;
		return 0;
	}
	a->out = o;
	a->have_out = 1;
	logmsg("STATE from=%s to=%s reason=%s soil=%u ttt_s=%d",
	       first ? "START" : model_state_name(from), model_state_name(o.state),
	       model_reason_name(o.reason), o.soil,
	       o.time_to_threshold_s == PM_TTT_NONE ? -1 : (int)o.time_to_threshold_s);
	return 1;
}

/* --- status push (proto.h) --- */

static void status_fill(const struct analyzer *a, uint8_t kind, struct pm_status *st)
{
	const struct model_out *o = &a->out;

	memset(st, 0, sizeof(*st));
	st->magic = PM_STATUS_MAGIC;
	st->version = PM_STATUS_VERSION;
	st->kind = kind;
	st->state = o->state;
	st->reason = o->reason;
	st->sensors_ok = o->sensors_ok;
	st->faults = o->faults;
	st->flags = o->flags;
	st->soil = o->soil;
	st->temp = o->temp;
	st->rh = o->rh;
	st->drying_rate = o->drying_rate;
	st->time_to_threshold_s = o->time_to_threshold_s;
	st->data_age_s = data_age_s(a);
	snprintf(st->plant_name, sizeof(st->plant_name), "%s", a->plant_name);
	snprintf(st->species, sizeof(st->species), "%s", a->species);
}

static void client_close(struct analyzer *a, int i, const char *why)
{
	logmsg("CLIENT_GONE slot=%d reason=%s", i, why);
	if (close(a->cl[i]) != 0)
		logmsg("close client: %s", strerror(errno));
	a->cl[i] = -1;
}

/* One push to one client; a failed send drops it (proto.h: never block on a client). */
static void send_one(struct analyzer *a, int i, uint8_t kind)
{
	struct pm_status st;
	ssize_t n;

	status_fill(a, kind, &st);
	n = send(a->cl[i], &st, sizeof(st), MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n == (ssize_t)sizeof(st))
		return;
	client_close(a, i, n < 0 ? strerror(errno) : "short send");
}

static void push_all(struct analyzer *a, uint8_t kind)
{
	for (int i = 0; i < PM_UDS_MAX_CLIENTS; i++)
		if (a->cl[i] >= 0)
			send_one(a, i, kind);
}

/* Listening SOCK_SEQPACKET socket at a->sock_path (a stale file is replaced), or -1. */
static int listen_setup(const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		logmsg("socket path too long (max %zu bytes): %s", sizeof(addr.sun_path) - 1, path);
		return -1;
	}
	strcpy(addr.sun_path, path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		logmsg("socket: %s", strerror(errno));
		return -1;
	}
	if (unlink(path) != 0 && errno != ENOENT) {
		logmsg("unlink %s: %s", path, strerror(errno));
		goto bad;
	}
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		logmsg("bind %s: %s", path, strerror(errno));
		goto bad;
	}
	if (listen(fd, PM_UDS_MAX_CLIENTS) != 0) {
		logmsg("listen %s: %s", path, strerror(errno));
		if (unlink(path) != 0)
			logmsg("unlink %s: %s", path, strerror(errno));
		goto bad;
	}
	return fd;
bad:
	if (close(fd) != 0)
		logmsg("close socket: %s", strerror(errno));
	return -1;
}

/* Accepts every pending connection: a free slot gets a SNAPSHOT, a full house is refused. */
static void on_accept(struct analyzer *a)
{
	for (;;) {
		int fd = accept4(a->listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i;

		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			if (errno != EAGAIN)
				logmsg("accept: %s", strerror(errno));  /* e.g. EMFILE: stay up */
			return;
		}
		for (i = 0; i < PM_UDS_MAX_CLIENTS && a->cl[i] >= 0; i++)
			;
		if (i == PM_UDS_MAX_CLIENTS) {
			logmsg("CLIENT_REFUSED: already %d subscribers", PM_UDS_MAX_CLIENTS);
			if (close(fd) != 0)
				logmsg("close refused client: %s", strerror(errno));
			continue;
		}
		a->cl[i] = fd;
		logmsg("CLIENT_NEW slot=%d", i);
		send_one(a, i, PM_PUSH_SNAPSHOT);
	}
}

/* Clients never write, so readable means hung up or broke the protocol: close it. */
static void on_client(struct analyzer *a, int i)
{
	char c;
	ssize_t n = recv(a->cl[i], &c, 1, MSG_DONTWAIT);

	if (n == 0)
		client_close(a, i, "hung up");
	else if (n > 0)
		client_close(a, i, "client wrote (proto.h: subscribers never write)");
	else if (errno != EAGAIN && errno != EINTR)
		client_close(a, i, strerror(errno));
}

/* After a model pass: EVENT on a state change or a button press. */
static void after_pass(struct analyzer *a, int changed)
{
	if (changed || a->button)
		push_all(a, PM_PUSH_EVENT);
	a->button = 0;
}

/* --- loop handlers --- */

/* SIGHUP: reload plants.db; keep what we have on failure. */
static void on_reload(struct analyzer *a)
{
	char old_name[PM_NAME_LEN], old_species[PM_NAME_LEN];
	int renamed;

	logmsg("SIGHUP: reloading %s", a->db_path);
	memcpy(old_name, a->plant_name, sizeof(old_name));
	memcpy(old_species, a->species, sizeof(old_species));
	if (profile_load(a) != 0) {
		logmsg("PROFILE_LOAD_FAILED using=%s", a->profile_from_db ? "previous" : "default");
		return;
	}
	a->profile_from_db = 1;
	logmsg("PROFILE_RELOADED");
	renamed = strcmp(old_name, a->plant_name) != 0 || strcmp(old_species, a->species) != 0;
	after_pass(a, model_pass(a) || renamed);
}

static void on_signal(struct analyzer *a)
{
	struct signalfd_siginfo si;
	ssize_t n;

	while ((n = read(a->sig_fd, &si, sizeof(si))) == (ssize_t)sizeof(si)) {
		if (si.ssi_signo == SIGHUP) {
			on_reload(a);
		} else {
			logmsg("signal %u: shutting down", si.ssi_signo);
			a->stop = 1;
		}
	}
	if (n < 0 && errno != EAGAIN && errno != EINTR) {
		logmsg("read signalfd: %s", strerror(errno));
		a->stop = 1;
		a->rc = 2;
	}
}

static void on_tick(struct analyzer *a)
{
	uint64_t expirations;

	if (read(a->tick_fd, &expirations, sizeof(expirations)) < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return;
		logmsg("read timerfd: %s", strerror(errno));
		a->stop = 1;
		a->rc = 2;
		return;
	}
	if (hb_beat() != 0) {
		if (errno == EPIPE) {
			logmsg("supervisor gone (heartbeat EPIPE): shutting down");
		} else {
			logmsg("heartbeat: %s", strerror(errno));
			a->rc = 2;
		}
		a->stop = 1;
		return;
	}
	after_pass(a, model_pass(a));
	if (++a->ticks % MODEL_LOG_TICKS == 0) {
		log_model(a, "MODEL");
		push_all(a, PM_PUSH_PERIODIC);  /* only here, right after a model pass */
	}
}

/* Drains every queued doorbell, then reads what the log gained. */
static void on_doorbell(struct analyzer *a)
{
	struct pm_mq_summary m;
	ssize_t n;
	int rang = 0;

	while ((n = mq_receive(a->mq, (char *)&m, sizeof(m), NULL)) >= 0 || errno == EINTR) {
		if (n < 0)
			continue;
		if (n != (ssize_t)sizeof(m) || m.version != PM_MQ_VERSION) {
			if (a->bad_msgs++ == 0)
				logmsg("MQ_BAD len=%zd version=%u (further ones counted, not logged)",
				       n, n >= (ssize_t)sizeof(m) ? m.version : 0u);
			continue;
		}
		if ((m.store_status ^ a->store_status) & PM_STORE_F_IO_FAULT)
			logmsg("STORE_FAULT %s", (m.store_status & PM_STORE_F_IO_FAULT) ? "on" : "off");
		a->store_status = m.store_status;
		rang = 1;
	}
	if (errno != EAGAIN) {
		logmsg("mq_receive: %s", strerror(errno));
		a->stop = 1;
		a->rc = 2;
		return;
	}
	if (rang && read_log(a, 1) == 0)
		after_pass(a, model_pass(a));
}

static int run(struct analyzer *a)
{
	enum { P_SIG, P_TICK, P_MQ, P_LISTEN, P_CL, P_N = P_CL + PM_UDS_MAX_CLIENTS };
	struct pollfd pfd[P_N] = {
		[P_SIG]    = { .fd = a->sig_fd,    .events = POLLIN },
		[P_TICK]   = { .fd = a->tick_fd,   .events = POLLIN },
		[P_MQ]     = { .fd = (int)a->mq,   .events = POLLIN },  /* an mqd_t is an fd on Linux */
		[P_LISTEN] = { .fd = a->listen_fd, .events = POLLIN },
	};

	while (!a->stop) {
		for (int i = 0; i < PM_UDS_MAX_CLIENTS; i++)  /* -1 = free slot, poll skips it */
			pfd[P_CL + i] = (struct pollfd){ .fd = a->cl[i], .events = POLLIN };
		if (poll(pfd, P_N, -1) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			return 2;
		}
		if (pfd[P_SIG].revents)
			on_signal(a);
		if (!a->stop && pfd[P_TICK].revents)
			on_tick(a);
		if (!a->stop && pfd[P_MQ].revents)
			on_doorbell(a);
		for (int i = 0; !a->stop && i < PM_UDS_MAX_CLIENTS; i++)
			if (pfd[P_CL + i].revents && a->cl[i] == pfd[P_CL + i].fd)
				on_client(a, i);
		if (!a->stop && pfd[P_LISTEN].revents)
			on_accept(a);
	}
	return a->rc;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: plant-analyzer [-d logdir] [-q mqname] [-s socket] [-c plants.db]\n"
		"  -d  the store's log directory (default " DEFAULT_DIR ")\n"
		"  -q  doorbell queue name (default " PM_MQ_NAME ")\n"
		"  -s  status socket path (default " PM_UDS_PATH ")\n"
		"  -c  plants.db (default " DEFAULT_DB ")\n");
	return 1;
}

int main(int argc, char **argv)
{
	struct analyzer a = {
		.dir = DEFAULT_DIR, .mq_name = PM_MQ_NAME, .sock_path = PM_UDS_PATH,
		.db_path = DEFAULT_DB, .sig_fd = -1, .tick_fd = -1, .mq = (mqd_t)-1,
		.win = &window, .params = MODEL_PARAMS_DEFAULT, .profile = default_profile,
		.plant_name = "unknown plant", .species = "default", .listen_fd = -1,
		.cl = { -1, -1, -1, -1 },
	};
	_Static_assert(PM_UDS_MAX_CLIENTS == 4, "update the .cl initializer");
	int opt, hb, rc;

	while ((opt = getopt(argc, argv, "d:q:s:c:")) != -1) {
		switch (opt) {
		case 'd': a.dir = optarg; break;
		case 'q': a.mq_name = optarg; break;
		case 's': a.sock_path = optarg; break;
		case 'c': a.db_path = optarg; break;
		default:  return usage();
		}
	}
	if (optind != argc)
		return usage();

	/* Signals first: blocked before anything else, so none is lost during setup. */
	a.sig_fd = signals_setup();
	if (a.sig_fd < 0)
		return 1;
	hb = hb_init();
	if (hb < 0) {
		logmsg("heartbeat fd from %s: %s", HB_ENV, strerror(errno));
		close(a.sig_fd);
		return 1;
	}
	logmsg("heartbeat %s", hb ? "enabled" : "disabled (no " HB_ENV ")");
	a.tick_fd = tick_setup();
	if (a.tick_fd < 0) {
		hb_close();
		close(a.sig_fd);
		return 1;
	}
	logmsg("started: log %s, queue %s, socket %s, db %s",
	       a.dir, a.mq_name, a.sock_path, a.db_path);

	/* Queue before the rebuild: doorbells rung meanwhile wait in it, not lost. */
	a.mq = mq_setup(a.mq_name);
	if (a.mq == (mqd_t)-1) {
		close(a.tick_fd);
		hb_close();
		close(a.sig_fd);
		return 1;
	}
	if (profile_load(&a) == 0)
		a.profile_from_db = 1;
	else
		logmsg("PROFILE_LOAD_FAILED using=default");
	win_init(a.win);
	if (read_log(&a, 0) == 0)
		logmsg("MODEL_RELOADED records=%" PRIu64 " aggs=%" PRIu64 " events=%" PRIu64
		       " gap_recs=%" PRIu64 " fit_resets=%" PRIu64 " held=%zu fit=%zu next_seq=%" PRIu64,
		       a.win->recs, a.win->aggs, a.win->events, a.win->gap_recs, a.win->resets,
		       win_len(a.win), win_fit_len(a.win), a.win->have_seq ? a.win->next_seq : 0);
	else
		logmsg("NOT_READY: no log yet, waiting for the store's doorbell");
	model_pass(&a);
	log_model(&a, "MODEL");

	/* Last: clients that connect get a SNAPSHOT of a real model pass, never a blank. */
	a.listen_fd = listen_setup(a.sock_path);
	if (a.listen_fd < 0) {
		mq_close(a.mq);
		close(a.tick_fd);
		hb_close();
		close(a.sig_fd);
		return 1;
	}
	logmsg("listening on %s", a.sock_path);

	rc = run(&a);

	for (int i = 0; i < PM_UDS_MAX_CLIENTS; i++)
		if (a.cl[i] >= 0 && close(a.cl[i]) != 0)
			logmsg("close client: %s", strerror(errno));
	if (close(a.listen_fd) != 0)
		logmsg("close socket: %s", strerror(errno));
	if (unlink(a.sock_path) != 0)
		logmsg("unlink %s: %s", a.sock_path, strerror(errno));

	if (mq_close(a.mq) != 0)  /* no unlink: the supervisor owns that */
		logmsg("mq_close: %s", strerror(errno));
	if (close(a.tick_fd) != 0)
		logmsg("close timerfd: %s", strerror(errno));
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	if (close(a.sig_fd) != 0)
		logmsg("close signalfd: %s", strerror(errno));
	logmsg("exit %d (next_seq %" PRIu64 ")", rc, a.win->have_seq ? a.win->next_seq : 0);
	return rc;
}
