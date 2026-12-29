/*
 * bolide_mcu_listen: a binder client of deamonserver that receives every MCU->AP message the daemon decodes.
 *
 * deamonserver owns /dev/snshub_data and forwards each message it reads (except ids 102/501/502) to the single
 * IDataChangedListener registered for domain 100 (OPPO_OS_DOMAIN_MCU_FRAMEWORK).  On BolideOS nothing registers for
 * that domain, so those messages are dropped.  This tool registers for it and unregisters on exit.
 *
 *   bolide_mcu_listen SECONDS OUTFILE [--raw]
 *       passive capture: logs each callback, never sends anything to the MCU.
 *   bolide_mcu_listen steps [TIMEOUT_S]
 *       one read: sends the read-only id-320 request, waits for the id-335 reply and prints
 *       "steps=<n> calories=<n> distance_m=<n> updated=<epoch>" (the MCU's daily totals).  Exit 0 on success,
 *       5 when domain 100 is already registered by someone else, 6 when no reply arrived in time.
 *   bolide_mcu_listen req ID [HEXPAYLOAD [SECONDS]]
 *       sends one user frame {id, payload} and prints every callback (as below, on stdout) for SECONDS.
 *   bolide_mcu_listen hist KIND START END [-v]
 *       ranged history pull, KIND act (steps/calories/distance), hr or sleep; START/END are epoch seconds.  The MCU is
 *       asked for [START,END] the way the stock health app does (322/324, 434/436, 481/483); nothing is consumed.
 *       Prints one summary line "done KIND packages=<n> ..." (plus one "rec ..." line per record with -v).  Exit 0
 *       on success, 8 when the MCU stops answering, 5 when domain 100 is already registered by someone else.
 *
 * Each captured callback is one line:  <epoch.ms> type=<msgType> len=<n> pid=<sender> data=<hex>
 * (--raw adds the whole parcel as raw=<hex>).  A transaction that does not parse as onDataChanged is logged as
 *   <epoch.ms> unparsed code=<n> size=<n> pid=<sender> raw=<hex>
 * If domain 100 is already taken the tool says so and exits without touching the other registration.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "mcu_health.h"
#include "mcu_listen_parcel.h"

#define MAP_SIZE (128 * 1024)
#define MAX_RAW_LOG 1024
#define WAIT_STEPS 20 /* x 500 ms for one synchronous transaction */

static volatile sig_atomic_t g_stop;
static int g_fd = -1;
static FILE *g_log;
static int g_raw;
static unsigned g_callbacks;
static uint8_t g_object_binder, g_object_cookie;
static int g_steps_mode;
static int g_req_mode;
static int g_hist_mode;
static unsigned g_want_type; /* callback type a synchronous exchange waits for, 0 = none */
static uint8_t g_got[ML_MAX_DATA];
static size_t g_got_len;
static int g_got_ok;
static struct ml_activity g_activity;
static int g_activity_done;

struct reply {
	int done;
	int err;
	uint8_t data[128];
	size_t len;
	binder_size_t offsets[4];
	size_t noffsets;
};

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int bwr(const void *wbuf, size_t wlen, void *rbuf, size_t rlen, size_t *rgot)
{
	struct binder_write_read b;

	memset(&b, 0, sizeof(b));
	b.write_size = wlen;
	b.write_buffer = (binder_uintptr_t)(uintptr_t)wbuf;
	b.read_size = rlen;
	b.read_buffer = (binder_uintptr_t)(uintptr_t)rbuf;
	if (ioctl(g_fd, BINDER_WRITE_READ, &b) < 0)
		return -1;
	if (b.write_consumed != wlen) {
		errno = EIO;
		return -1;
	}
	if (rgot)
		*rgot = b.read_consumed;
	return 0;
}

static int send_cmd(uint32_t cmd, const void *arg, size_t arg_len)
{
	uint8_t buf[sizeof(uint32_t) + sizeof(struct binder_transaction_data)];

	memcpy(buf, &cmd, 4);
	if (arg_len)
		memcpy(buf + 4, arg, arg_len);
	return bwr(buf, 4 + arg_len, NULL, 0, NULL);
}

static void free_buffer(binder_uintptr_t buffer)
{
	send_cmd(BC_FREE_BUFFER, &buffer, sizeof(buffer));
}

static void log_hex(const uint8_t *d, size_t n)
{
	if (n > MAX_RAW_LOG)
		n = MAX_RAW_LOG;
	for (size_t i = 0; i < n; i++)
		fprintf(g_log, "%02x", d[i]);
}

static void log_callback(const struct binder_transaction_data *t)
{
	struct timespec ts;
	struct ml_callback cb;
	const uint8_t *buf = (const uint8_t *)(uintptr_t)t->data.ptr.buffer;

	clock_gettime(CLOCK_REALTIME, &ts);
	if (t->code == ML_LISTENER_ON_DATA && ml_parse_callback(buf, t->data_size, &cb) == 0) {
		fprintf(g_log, "%ld.%03ld type=%d len=%u pid=%d data=", (long)ts.tv_sec, ts.tv_nsec / 1000000, cb.type, cb.len,
			t->sender_pid);
		log_hex(cb.data, cb.len);
		if (g_raw) {
			fputs(" raw=", g_log);
			log_hex(buf, t->data_size);
		}
		g_callbacks++;
		if (g_steps_mode && cb.type == ML_MSG_ACTIVITY_RSP && ml_decode_activity(cb.data, cb.len, &g_activity) == 0)
			g_activity_done = 1;
		if (g_want_type && (unsigned)cb.type == g_want_type && cb.len <= sizeof(g_got)) {
			memcpy(g_got, cb.data, cb.len);
			g_got_len = cb.len;
			g_got_ok = 1;
		}
	} else {
		fprintf(g_log, "%ld.%03ld unparsed code=%u size=%u pid=%d raw=", (long)ts.tv_sec, ts.tv_nsec / 1000000, t->code,
			(unsigned)t->data_size, t->sender_pid);
		log_hex(buf, t->data_size);
	}
	fputc('\n', g_log);
	fflush(g_log);
}

static void reply_empty(const struct binder_transaction_data *t)
{
	struct binder_transaction_data r;
	uint8_t wbuf[4 + sizeof(r) + 4 + sizeof(t->data.ptr.buffer)];
	uint32_t bc_reply = BC_REPLY, bc_free = BC_FREE_BUFFER;
	uint32_t zero = 0;

	memset(&r, 0, sizeof(r));
	r.data_size = sizeof(zero);
	r.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)&zero;
	memcpy(wbuf, &bc_reply, 4);
	memcpy(wbuf + 4, &r, sizeof(r));
	memcpy(wbuf + 4 + sizeof(r), &bc_free, 4);
	memcpy(wbuf + 8 + sizeof(r), &t->data.ptr.buffer, sizeof(t->data.ptr.buffer));
	if (bwr(wbuf, sizeof(wbuf), NULL, 0, NULL) < 0)
		fprintf(g_log, "# reply failed: %s\n", strerror(errno));
}

/*
 * The kernel drops the references a reply carried when its buffer is freed, so take our own (what libbinder's
 * BpBinder does) before the buffer goes; otherwise the handle is invalid by the time it is used.
 */
static void hold_handles(const struct reply *rep)
{
	for (size_t i = 0; i < rep->noffsets; i++) {
		struct flat_binder_object obj;

		if (rep->offsets[i] + sizeof(obj) > rep->len)
			continue;
		memcpy(&obj, rep->data + rep->offsets[i], sizeof(obj));
		if (obj.hdr.type == BINDER_TYPE_HANDLE && obj.handle) {
			send_cmd(BC_INCREFS, &obj.handle, sizeof(obj.handle));
			send_cmd(BC_ACQUIRE, &obj.handle, sizeof(obj.handle));
		}
	}
}

static void process(const uint8_t *rbuf, size_t got, struct reply *rep)
{
	size_t pos = 0;

	while (pos + 4 <= got) {
		uint32_t cmd;
		size_t sz;

		memcpy(&cmd, rbuf + pos, 4);
		pos += 4;
		sz = _IOC_SIZE(cmd);
		if (pos + sz > got)
			break;
		switch (cmd) {
		case BR_TRANSACTION: {
			struct binder_transaction_data t;

			memcpy(&t, rbuf + pos, sizeof(t));
			log_callback(&t);
			if (t.flags & TF_ONE_WAY)
				free_buffer(t.data.ptr.buffer);
			else
				reply_empty(&t);
			break;
		}
		case BR_REPLY: {
			struct binder_transaction_data r;
			const uint8_t *d;

			memcpy(&r, rbuf + pos, sizeof(r));
			d = (const uint8_t *)(uintptr_t)r.data.ptr.buffer;
			if (rep) {
				size_t n = r.offsets_size / sizeof(binder_size_t);

				rep->len = r.data_size < sizeof(rep->data) ? r.data_size : sizeof(rep->data);
				memcpy(rep->data, d, rep->len);
				rep->noffsets = n < 4 ? n : 4;
				memcpy(rep->offsets, (const void *)(uintptr_t)r.data.ptr.offsets, rep->noffsets * sizeof(binder_size_t));
				if ((r.flags & TF_STATUS_CODE) && r.data_size >= 4)
					memcpy(&rep->err, d, 4);
				rep->done = 1;
				hold_handles(rep);
			}
			free_buffer(r.data.ptr.buffer);
			break;
		}
		case BR_DEAD_REPLY:
		case BR_FAILED_REPLY:
			if (rep) {
				rep->err = cmd == BR_DEAD_REPLY ? -9 : -2;
				rep->done = 1;
			}
			break;
		case BR_INCREFS:
			send_cmd(BC_INCREFS_DONE, rbuf + pos, sizeof(struct binder_ptr_cookie));
			break;
		case BR_ACQUIRE:
			send_cmd(BC_ACQUIRE_DONE, rbuf + pos, sizeof(struct binder_ptr_cookie));
			break;
		default:
			break;
		}
		pos += sz;
	}
}

static void pump(struct reply *rep, int timeout_ms)
{
	uint8_t rbuf[1024];
	size_t got = 0;
	struct pollfd pfd = { .fd = g_fd, .events = POLLIN };

	if (poll(&pfd, 1, timeout_ms) <= 0)
		return;
	if (bwr(NULL, 0, rbuf, sizeof(rbuf), &got) < 0) {
		if (errno != EINTR)
			g_stop = 1;
		return;
	}
	process(rbuf, got, rep);
}

static int transact(uint32_t handle, uint32_t code, const struct ml_parcel *p, const binder_size_t *offsets, size_t noffsets,
		    struct reply *rep)
{
	struct binder_transaction_data tr;
	uint8_t wbuf[4 + sizeof(tr)];
	uint32_t cmd = BC_TRANSACTION;

	memset(rep, 0, sizeof(*rep));
	memset(&tr, 0, sizeof(tr));
	tr.target.handle = handle;
	tr.code = code;
	tr.flags = TF_ACCEPT_FDS;
	tr.data_size = p->len;
	tr.offsets_size = noffsets * sizeof(binder_size_t);
	tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)p->bytes;
	tr.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)offsets;
	memcpy(wbuf, &cmd, 4);
	memcpy(wbuf + 4, &tr, sizeof(tr));
	if (bwr(wbuf, sizeof(wbuf), NULL, 0, NULL) < 0)
		return -1;
	for (int i = 0; i < WAIT_STEPS && !rep->done; i++)
		pump(rep, 500);
	return rep->done ? rep->err : -3;
}

static int lookup_service(uint32_t *handle)
{
	struct ml_parcel p;
	struct reply rep;
	struct flat_binder_object obj;
	int st;

	if (ml_build_check_service(&p) < 0)
		return -1;
	st = transact(0, ML_SM_CHECK_SERVICE, &p, NULL, 0, &rep);
	if (st != 0)
		return st;
	if (rep.noffsets < 1 || rep.offsets[0] + sizeof(obj) > rep.len)
		return -4; /* not registered */
	memcpy(&obj, rep.data + rep.offsets[0], sizeof(obj));
	if (obj.hdr.type != BINDER_TYPE_HANDLE)
		return -5;
	*handle = obj.handle;
	return 0;
}

/* returns the daemon's result (1 = registered, 0 = refused), or a negative error */
static int listener_call(uint32_t handle, uint32_t code)
{
	struct ml_parcel p;
	struct reply rep;
	struct flat_binder_object obj;
	binder_size_t offset;
	int st;
	int32_t exception, result;

	if (ml_build_listener_call_prefix(&p, ML_DOMAIN_MCU_FRAMEWORK) < 0 || p.len + sizeof(obj) > sizeof(p.bytes))
		return -1;
	offset = p.len;
	memset(&obj, 0, sizeof(obj));
	obj.hdr.type = BINDER_TYPE_BINDER;
	obj.flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS;
	obj.binder = (binder_uintptr_t)(uintptr_t)&g_object_binder;
	obj.cookie = (binder_uintptr_t)(uintptr_t)&g_object_cookie;
	memcpy(p.bytes + p.len, &obj, sizeof(obj));
	p.len += sizeof(obj);

	st = transact(handle, code, &p, &offset, 1, &rep);
	if (st != 0)
		return st < 0 ? st : -6;
	if (rep.len < 8)
		return -7;
	memcpy(&exception, rep.data, 4);
	memcpy(&result, rep.data + 4, 4);
	if (exception != 0)
		return -8;
	return result;
}

/* one AP->MCU user frame: {u16 id; u16 size} + payload, in a single write() to the node */
static int send_frame(unsigned id, const uint8_t *payload, size_t len)
{
	uint8_t frame[4 + 256];
	int fd;
	ssize_t n;

	if (len > 256)
		return -1;
	frame[0] = id & 0xff;
	frame[1] = id >> 8;
	frame[2] = len & 0xff;
	frame[3] = len >> 8;
	memcpy(frame + 4, payload, len);
	fd = open("/dev/snshub_data", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = write(fd, frame, 4 + len);
	close(fd);
	return n == (ssize_t)(4 + len) ? 0 : -1;
}

static int parse_hex(const char *s, uint8_t *out, size_t max, size_t *len)
{
	size_t n = strlen(s);

	if (n % 2 || n / 2 > max)
		return -1;
	for (size_t i = 0; i < n / 2; i++) {
		unsigned v;

		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		out[i] = (uint8_t)v;
	}
	*len = n / 2;
	return 0;
}

/* send one frame and wait for the reply of type rsp; the wanted type is set first so a fast reply is not missed */
static int exchange(unsigned id, const uint8_t *payload, size_t len, unsigned rsp, int timeout_s)
{
	time_t deadline = time(NULL) + timeout_s;

	g_want_type = rsp;
	g_got_ok = 0;
	if (send_frame(id, payload, len) < 0)
		return -1;
	while (!g_stop && !g_got_ok && time(NULL) < deadline)
		pump(NULL, 500);
	g_want_type = 0;
	return g_got_ok ? 0 : -1;
}

/* every history request is a read, so a lost frame is safe to ask again */
static int exchange_retry(unsigned id, const uint8_t *payload, size_t len, unsigned rsp, int timeout_s, int tries)
{
	for (int i = 0; i < tries && !g_stop; i++)
		if (exchange(id, payload, len, rsp, timeout_s) == 0)
			return 0;
	return -1;
}

#define SESSION_TRIES 4
#define SESSION_PROBE_S 3

/*
 * The daemon sometimes accepts a listener and never calls it back (it logs "attemptIncStrongHandle: Not supported"
 * right after the registration). A live session answers the 320 total within milliseconds; otherwise the caller
 * unregisters and registers again, which gets a fresh listener.
 */
static int session_alive(int timeout_s)
{
	return exchange(ML_MSG_ACTIVITY_REQ, NULL, 0, ML_MSG_ACTIVITY_RSP, timeout_s);
}

struct hist_kind {
	const char *name;
	unsigned sync, first, data, rsp;
	int hr, sleep;
};

static const struct hist_kind HIST_KINDS[] = {
	{ "act", MH_ACTIVITY_HIS_SYNC, MH_ACTIVITY_HIS_FIRST, MH_ACTIVITY_HIS_DATA, MH_ACTIVITY_HIS_DATA_RSP, 0, 0 },
	{ "hr", MH_HR_HIS_SYNC, MH_HR_HIS_FIRST, MH_HR_HIS_DATA, MH_HR_HIS_DATA_RSP, 1, 0 },
	{ "sleep", MH_SLEEP_HIS_SYNC, MH_SLEEP_HIS_FIRST, MH_SLEEP_HIS_DATA, MH_SLEEP_HIS_DATA_RSP, 0, 1 },
};

struct hist_acc {
	const struct hist_kind *kind;
	uint32_t start, end;
	int verbose;
	unsigned records, steps, calories, distance, hr_samples, hr_min, hr_max;
	uint64_t hr_sum;
	unsigned sleep_minutes, sleep_states[4];
};

static void hist_record(void *ctx, const struct mh_rec *r, const struct mh_pkg *pkg)
{
	struct hist_acc *a = ctx;
	uint32_t minute = pkg->start_time + r->offset * 60;

	if (minute < a->start || minute >= a->end)
		return;
	a->records++;
	if (a->kind->hr) {
		if (r->value) {
			a->hr_min = a->hr_samples && a->hr_min < r->value ? a->hr_min : r->value;
			a->hr_max = a->hr_max > r->value ? a->hr_max : r->value;
			a->hr_sum += r->value;
			a->hr_samples++;
		}
		if (a->verbose)
			printf("rec hr %u %u %u\n", minute, r->value, r->accuracy);
	} else {
		a->steps += r->steps;
		a->calories += r->calories;
		a->distance += r->distance;
		if (a->verbose)
			printf("rec act %u steps=%u cal=%u dist=%u height=%u sport=%u exercise=%u\n", minute, r->steps, r->calories,
			       r->distance, r->height, r->sport_type, r->exercise);
	}
}

#define HIST_TIMEOUT_S 4

/*
 * Returns 0 with the summary printed, 8 when the MCU stopped answering (what was gathered is still printed) and 9
 * when the first request went unanswered with nothing printed yet. The MCU answers a range that holds no data with
 * a zero total within milliseconds (24 of 24 probes), so silence is a lost request and never an empty range.
 */
static int hist_run(const struct hist_kind *k, uint32_t start, uint32_t end, int verbose)
{
	struct hist_acc a;
	struct mh_first first;
	uint8_t body[24];
	uint32_t cur;
	unsigned index, packages = 0, got = 0;
	int rc = 0;

	memset(&a, 0, sizeof(a));
	a.kind = k;
	a.start = start;
	a.end = end;
	a.verbose = verbose;
	if (exchange_retry(k->sync, body, mh_encode_range(body, start, end), k->first, HIST_TIMEOUT_S, 2) < 0)
		return 9;
	if (mh_decode_first(g_got, g_got_len, &first) < 0) {
		printf("error %s stage=first\n", k->name);
		return 8;
	}
	packages = first.package_total;
	cur = first.start_time ? first.start_time : start;
	for (index = 1; index <= packages && !g_stop; index++) {
		struct mh_pkg pkg;
		size_t n = k->sleep ? mh_encode_index(body, index) : mh_encode_package(body, index, cur);

		if (exchange_retry(k->data, body, n, k->rsp, HIST_TIMEOUT_S, 3) < 0) {
			printf("error %s stage=package index=%u\n", k->name, index);
			rc = 8;
			break;
		}
		got++;
		if (k->sleep) {
			if (mh_decode_sleep(g_got, g_got_len, &pkg) < 0) {
				printf("error sleep stage=decode index=%u\n", index);
				rc = 8;
				break;
			}
			for (size_t i = 0; i < pkg.nstate; i++) {
				uint32_t minute = pkg.start_time + (uint32_t)i * 60;

				if (minute < start || minute >= end)
					continue;
				a.sleep_minutes++;
				a.sleep_states[pkg.state[i] & 3]++;
				if (verbose)
					printf("rec sleep %u %u\n", minute, pkg.state[i]);
			}
			continue;
		}
		if (mh_decode_package(g_got, g_got_len, k->hr, hist_record, &a, &pkg) < 0) {
			printf("error %s stage=decode index=%u\n", k->name, index);
			rc = 8;
			break;
		}
		cur = mh_next_start(&pkg);
	}
	/* A stopped run is incomplete: the caller must not move its watermark past it. */
	if (rc == 0 && got < packages) {
		printf("error %s stage=incomplete\n", k->name);
		rc = 8;
	}
	if (k->sleep)
		printf("done sleep packages=%u received=%u minutes=%u s0=%u s1=%u s2=%u s3=%u\n", packages, got, a.sleep_minutes,
		       a.sleep_states[0], a.sleep_states[1], a.sleep_states[2], a.sleep_states[3]);
	else if (k->hr)
		printf("done hr packages=%u received=%u records=%u samples=%u min=%u max=%u avg=%u\n", packages, got, a.records,
		       a.hr_samples, a.hr_min, a.hr_max, a.hr_samples ? (unsigned)(a.hr_sum / a.hr_samples) : 0);
	else
		printf("done act packages=%u received=%u records=%u steps=%u calories=%u distance=%u\n", packages, got, a.records,
		       a.steps, a.calories, a.distance);
	return rc;
}

static const struct hist_kind *find_kind(const char *name)
{
	for (size_t i = 0; i < sizeof(HIST_KINDS) / sizeof(HIST_KINDS[0]); i++)
		if (!strcmp(name, HIST_KINDS[i].name))
			return &HIST_KINDS[i];
	return NULL;
}

int main(int argc, char **argv)
{
	long seconds;
	int32_t version = 0, max_threads = 0;
	int st, registered, rc = 0, dead = 0;
	uint32_t handle = 0;
	time_t deadline;
	void *map;
	unsigned req_id = 0;
	uint8_t req_payload[256];
	size_t req_len = 0;
	const struct hist_kind *hist_kind = NULL;
	uint32_t hist_start = 0, hist_end = 0;
	int hist_verbose = 0;

	if (argc >= 2 && !strcmp(argv[1], "steps") && argc <= 3) {
		g_steps_mode = 1;
		seconds = argc == 3 ? atol(argv[2]) : 10;
		g_log = fopen("/dev/null", "w");
	} else if (argc >= 5 && argc <= 6 && !strcmp(argv[1], "hist") && (hist_kind = find_kind(argv[2])) &&
		   (hist_start = (uint32_t)strtoul(argv[3], NULL, 10)) > 0 && (hist_end = (uint32_t)strtoul(argv[4], NULL, 10)) > hist_start &&
		   (argc == 5 || !strcmp(argv[5], "-v"))) {
		g_hist_mode = 1;
		hist_verbose = argc == 6;
		seconds = 1;
		g_log = fopen("/dev/null", "w");
	} else if (argc >= 3 && argc <= 5 && !strcmp(argv[1], "req") && (req_id = (unsigned)atoi(argv[2])) > 0 && req_id < 0x10000 &&
		   (argc < 4 || !parse_hex(argv[3], req_payload, sizeof(req_payload), &req_len))) {
		g_req_mode = 1;
		seconds = argc == 5 ? atol(argv[4]) : 5;
		g_log = stdout;
	} else if (argc >= 3 && argc <= 4 && (seconds = atol(argv[1])) > 0 && (argc == 3 || !strcmp(argv[3], "--raw"))) {
		g_raw = argc == 4;
		g_log = fopen(argv[2], "w");
		if (!g_log) {
			perror(argv[2]);
			return 2;
		}
	} else {
		seconds = 0;
	}
	if (seconds <= 0 || !g_log) {
		fprintf(stderr, "usage: %s SECONDS OUTFILE [--raw] | %s steps [TIMEOUT_S] | %s req ID [HEXPAYLOAD [SECONDS]] | "
			"%s hist act|hr|sleep START END [-v]\n", argv[0], argv[0], argv[0], argv[0]);
		return 2;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	g_fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
	if (g_fd < 0 || ioctl(g_fd, BINDER_VERSION, &version) < 0 || version != BINDER_CURRENT_PROTOCOL_VERSION) {
		fprintf(stderr, "binder unavailable (version %d): %s\n", version, strerror(errno));
		return 3;
	}
	map = mmap(NULL, MAP_SIZE, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, g_fd, 0);
	if (map == MAP_FAILED || ioctl(g_fd, BINDER_SET_MAX_THREADS, &max_threads) < 0 || send_cmd(BC_ENTER_LOOPER, NULL, 0) < 0) {
		perror("binder setup");
		return 3;
	}

	st = lookup_service(&handle);
	if (!g_steps_mode && !g_req_mode && !g_hist_mode)
		printf("lookup %s: status=%d handle=%u\n", ML_SERVICE_NAME, st, handle);
	fflush(stdout);
	if (st != 0)
		return 4;

	for (int attempt = 0; attempt < SESSION_TRIES; attempt++) {
		dead = 0;

		registered = listener_call(handle, ML_DEAMON_REGISTER);
		if ((!g_steps_mode && !g_req_mode && !g_hist_mode) || registered != 1)
			printf("register domain %d: result=%d\n", ML_DOMAIN_MCU_FRAMEWORK, registered);
		fflush(stdout);
		if (registered != 1)
			return registered == 0 ? 5 : 4;

		rc = 0;
		if (g_steps_mode || g_hist_mode) {
			if (session_alive(g_steps_mode && seconds < SESSION_PROBE_S ? (int)seconds : SESSION_PROBE_S) < 0) {
				dead = 1;
			} else if (g_hist_mode) {
				rc = hist_run(hist_kind, hist_start, hist_end, hist_verbose);
				if (rc == 9) {
					dead = 2;
					rc = 0;
				}
			}
		}
		if (g_req_mode && send_frame(req_id, req_payload, req_len) < 0) {
			perror("/dev/snshub_data");
			rc = 7;
		}
		deadline = time(NULL) + seconds;
		while (!g_stop && !rc && !g_steps_mode && !g_hist_mode && time(NULL) < deadline)
			pump(NULL, 500);

		st = listener_call(handle, ML_DEAMON_UNREGISTER);
		if (!dead || g_stop || attempt + 1 == SESSION_TRIES) {
			if (dead)
				rc = g_steps_mode ? 6 : 8;
			break;
		}
		sleep(2);
	}
	if (g_steps_mode) {
		if (rc == 0 && !g_activity_done)
			rc = 6;
		if (rc == 0)
			printf("steps=%u calories=%u distance_m=%u updated=%u\n", g_activity.steps, g_activity.calories,
			       g_activity.distance_m, g_activity.updated);
		else if (rc == 6)
			fprintf(stderr, "no id-335 reply after %d sessions\n", SESSION_TRIES);
	} else if (g_hist_mode && dead) {
		printf("error %s stage=%s\n", hist_kind->name, dead == 2 ? "first" : "session");
	} else if (!g_req_mode && !g_hist_mode) {
		printf("unregister domain %d: result=%d callbacks=%u\n", ML_DOMAIN_MCU_FRAMEWORK, st, g_callbacks);
	}
	if (g_log != stdout)
		fclose(g_log);
	return rc;
}
