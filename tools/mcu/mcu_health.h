/*
 * Health-protocol helpers for bolide_mcu_listen: the protobuf request bodies the AP sends the sensor hub for a ranged
 * history pull, and the decoders for the replies (POWER_SAVER_MCU_PLAN.md 2.13.28; field numbers come from the stock
 * health app's Daily/HeartRate messages).  Pure byte handling so the host test can compile it.
 */
#ifndef MCU_HEALTH_H
#define MCU_HEALTH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum mh_ids {
	MH_ACTIVITY_HIS_SYNC = 322,
	MH_ACTIVITY_HIS_FIRST = 323,
	MH_ACTIVITY_HIS_DATA = 324,
	MH_ACTIVITY_HIS_DATA_RSP = 325,
	MH_HR_HIS_SYNC = 434,
	MH_HR_HIS_FIRST = 435,
	MH_HR_HIS_DATA = 436,
	MH_HR_HIS_DATA_RSP = 437,
	MH_SLEEP_HIS_SYNC = 481,
	MH_SLEEP_HIS_FIRST = 482,
	MH_SLEEP_HIS_DATA = 483,
	MH_SLEEP_HIS_DATA_RSP = 484,
};

/* one record of a history package; fields a record omits stay zero */
struct mh_rec {
	uint32_t offset;     /* minutes after the package start_time */
	uint32_t steps;      /* HealthData.minuteStep */
	uint32_t calories;
	uint32_t distance;
	uint32_t height;
	uint32_t sport_type;
	uint32_t exercise;
	uint32_t value;      /* HR.value (heart-rate packages) */
	uint32_t accuracy;   /* HR.accuracy */
};

struct mh_first {
	uint32_t package_total;
	uint32_t start_time;
	uint32_t max_day;
};

struct mh_pkg {
	uint32_t index;
	uint32_t start_time;
	uint32_t nrec;
	uint32_t last_offset;
	const uint8_t *state; /* sleep packages: one state byte per minute */
	size_t nstate;
};

typedef void (*mh_rec_fn)(void *ctx, const struct mh_rec *rec, const struct mh_pkg *pkg);

static inline size_t mh_put_varint(uint8_t *out, uint64_t v)
{
	size_t n = 0;

	do {
		out[n++] = (uint8_t)((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
		v >>= 7;
	} while (v);
	return n;
}

static inline size_t mh_put_field(uint8_t *out, unsigned field, uint64_t v)
{
	size_t n = mh_put_varint(out, (uint64_t)field << 3);

	return n + mh_put_varint(out + n, v);
}

/* body of 322 / 434 / 481: {1: start, 2: end}; out needs 22 bytes */
static inline size_t mh_encode_range(uint8_t *out, uint32_t start, uint32_t end)
{
	size_t n = mh_put_field(out, 1, start);

	return n + mh_put_field(out + n, 2, end);
}

/* body of 324 / 436: {1: index, 2: start_time}; out needs 22 bytes */
static inline size_t mh_encode_package(uint8_t *out, uint32_t index, uint32_t start_time)
{
	size_t n = mh_put_field(out, 1, index);

	return n + mh_put_field(out + n, 2, start_time);
}

/* body of 483: {1: index} */
static inline size_t mh_encode_index(uint8_t *out, uint32_t index)
{
	return mh_put_field(out, 1, index);
}

static inline int mh_get_varint(const uint8_t *buf, size_t n, size_t *pos, uint64_t *out)
{
	uint64_t v = 0;

	for (unsigned shift = 0; shift < 64 && *pos < n; shift += 7) {
		uint8_t b = buf[(*pos)++];

		v |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) {
			*out = v;
			return 0;
		}
	}
	return -1;
}

/* walk one message: varint fields go to on_varint, length-delimited to on_bytes; others are skipped */
static inline int mh_walk(const uint8_t *buf, size_t n, void *ctx,
			  void (*on_varint)(void *, unsigned, uint64_t),
			  void (*on_bytes)(void *, unsigned, const uint8_t *, size_t))
{
	size_t pos = 0;
	uint64_t key, val;

	while (pos < n) {
		if (mh_get_varint(buf, n, &pos, &key) < 0)
			return -1;
		switch (key & 7) {
		case 0:
			if (mh_get_varint(buf, n, &pos, &val) < 0)
				return -1;
			if (on_varint)
				on_varint(ctx, (unsigned)(key >> 3), val);
			break;
		case 1:
			if (n - pos < 8)
				return -1;
			pos += 8;
			break;
		case 5:
			if (n - pos < 4)
				return -1;
			pos += 4;
			break;
		case 2:
			if (mh_get_varint(buf, n, &pos, &val) < 0 || val > n - pos)
				return -1;
			if (on_bytes)
				on_bytes(ctx, (unsigned)(key >> 3), buf + pos, (size_t)val);
			pos += (size_t)val;
			break;
		default:
			return -1;
		}
	}
	return 0;
}

static inline void mh_first_varint(void *ctx, unsigned field, uint64_t v)
{
	struct mh_first *f = ctx;

	if (field == 1)
		f->package_total = (uint32_t)v;
	else if (field == 2)
		f->start_time = (uint32_t)v;
	else if (field == 3)
		f->max_day = (uint32_t)v;
}

/* 323 / 435 / 482 -> how many packages the range spans */
static inline int mh_decode_first(const uint8_t *buf, size_t n, struct mh_first *out)
{
	memset(out, 0, sizeof(*out));
	return mh_walk(buf, n, out, mh_first_varint, NULL);
}

struct mh_walk_ctx {
	struct mh_pkg *pkg;
	mh_rec_fn fn;
	void *ctx;
	int hr;
};

static inline void mh_rec_varint(void *c, unsigned field, uint64_t v)
{
	struct mh_rec *r = c;

	switch (field) {
	case 1: r->offset = (uint32_t)v; break;
	case 2: r->calories = (uint32_t)v; r->value = (uint32_t)v; break; /* HealthData.calorie / HR.value */
	case 3: r->distance = (uint32_t)v; r->accuracy = (uint32_t)v; break; /* HealthData.distance / HR.accuracy */
	case 4: r->height = (uint32_t)v; break;
	case 5: r->sport_type = (uint32_t)v; break;
	case 6: r->exercise = (uint32_t)v; break;
	case 7: r->steps = (uint32_t)v; break;
	}
}

static inline void mh_pkg_varint(void *c, unsigned field, uint64_t v)
{
	struct mh_walk_ctx *w = c;

	if (field == 1)
		w->pkg->index = (uint32_t)v;
	else if (field == 2)
		w->pkg->start_time = (uint32_t)v;
}

static inline void mh_pkg_bytes(void *c, unsigned field, const uint8_t *d, size_t n)
{
	struct mh_walk_ctx *w = c;
	struct mh_rec r;

	if (field != 3)
		return;
	memset(&r, 0, sizeof(r));
	if (mh_walk(d, n, &r, mh_rec_varint, NULL) < 0)
		return;
	if (w->hr) { /* HR records only carry offset/value/accuracy; keep the other columns clean */
		r.calories = r.distance = 0;
	} else {
		r.value = r.accuracy = 0;
	}
	w->pkg->nrec++;
	w->pkg->last_offset = r.offset;
	if (w->fn)
		w->fn(w->ctx, &r, w->pkg);
}

/*
 * 325 (hr == 0) / 437 (hr == 1): header fields are read first so every record callback sees the package start_time.
 * Records are reported in order; returns -1 on malformed protobuf.
 */
static inline int mh_decode_package(const uint8_t *buf, size_t n, int hr, mh_rec_fn fn, void *ctx, struct mh_pkg *pkg)
{
	struct mh_walk_ctx w = { pkg, fn, ctx, hr };

	memset(pkg, 0, sizeof(*pkg));
	if (mh_walk(buf, n, &w, mh_pkg_varint, NULL) < 0)
		return -1;
	return mh_walk(buf, n, &w, NULL, mh_pkg_bytes);
}

static inline void mh_sleep_bytes(void *c, unsigned field, const uint8_t *d, size_t n)
{
	struct mh_pkg *p = c;

	if (field == 3) {
		p->state = d;
		p->nstate = n;
	}
}

static inline void mh_sleep_varint(void *c, unsigned field, uint64_t v)
{
	struct mh_pkg *p = c;

	if (field == 1)
		p->index = (uint32_t)v;
	else if (field == 2)
		p->start_time = (uint32_t)v;
}

/* 484: one state byte per minute from start_time */
static inline int mh_decode_sleep(const uint8_t *buf, size_t n, struct mh_pkg *pkg)
{
	memset(pkg, 0, sizeof(*pkg));
	return mh_walk(buf, n, pkg, mh_sleep_varint, mh_sleep_bytes);
}

/* start_time the stock client uses for the request after this package: last record's minute + 60 s */
static inline uint32_t mh_next_start(const struct mh_pkg *pkg)
{
	return pkg->nrec ? pkg->start_time + pkg->last_offset * 60 + 60 : pkg->start_time;
}

#endif
