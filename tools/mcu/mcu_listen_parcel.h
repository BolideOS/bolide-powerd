/*
 * Parcel encoding for bolide_mcu_listen: the Android 9 libbinder wire format deamonserver speaks (strict-mode word
 * plus string16 interface token, no work-source or header word), and the oneway callback it sends to a registered
 * listener.  Pure byte handling, no binder headers, so the host test can compile and exercise it.
 */
#ifndef MCU_LISTEN_PARCEL_H
#define MCU_LISTEN_PARCEL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ML_STRICT_GATHER 0x400000u /* STRICT_MODE_PENALTY_GATHER = 0x40 << 16 */
#define ML_SM_DESCRIPTOR "android.os.IServiceManager"
#define ML_DEAMON_DESCRIPTOR "com.oppo.sensorhub.service.IDeamonService"
#define ML_LISTENER_DESCRIPTOR "com.oppo.sensorhub.service.ISensorDataChangedListener"
#define ML_SERVICE_NAME "deamonserver"
#define ML_DOMAIN_MCU_FRAMEWORK 100
#define ML_MAX_DATA 0x200u /* OppoDeamonData: int32 len + 0x200 bytes */

enum ml_codes {
	ML_SM_CHECK_SERVICE = 2,
	ML_DEAMON_REGISTER = 2,
	ML_DEAMON_UNREGISTER = 3,
	ML_LISTENER_ON_DATA = 1,
};

struct ml_parcel {
	uint8_t bytes[512];
	size_t len;
};

static inline int ml_put_u32(struct ml_parcel *p, uint32_t v)
{
	if (p->len + 4 > sizeof(p->bytes))
		return -1;
	memcpy(p->bytes + p->len, &v, 4);
	p->len += 4;
	return 0;
}

static inline int ml_put_string16(struct ml_parcel *p, const char *s)
{
	size_t n = strlen(s), padded = ((n + 1) * 2 + 3) & ~(size_t)3;

	if (ml_put_u32(p, (uint32_t)n) < 0 || p->len + padded > sizeof(p->bytes))
		return -1;
	memset(p->bytes + p->len, 0, padded);
	for (size_t i = 0; i < n; i++)
		p->bytes[p->len + 2 * i] = (uint8_t)s[i];
	p->len += padded;
	return 0;
}

static inline int ml_put_header(struct ml_parcel *p, const char *descriptor)
{
	return ml_put_u32(p, ML_STRICT_GATHER) | ml_put_string16(p, descriptor);
}

/* servicemanager checkService("deamonserver"): no binder object in the request */
static inline int ml_build_check_service(struct ml_parcel *p)
{
	p->len = 0;
	return ml_put_header(p, ML_SM_DESCRIPTOR) | ml_put_string16(p, ML_SERVICE_NAME);
}

/*
 * regist/unregist DataChanagedListener(int32 domain, sp<IBinder> listener): everything up to the binder object;
 * the caller appends the flat_binder_object and records its offset.
 */
static inline int ml_build_listener_call_prefix(struct ml_parcel *p, int32_t domain)
{
	p->len = 0;
	return ml_put_header(p, ML_DEAMON_DESCRIPTOR) | ml_put_u32(p, (uint32_t)domain);
}

struct ml_callback {
	int32_t type;
	int32_t has_data;
	uint32_t len;
	const uint8_t *data;
};

static inline int ml_get_u32(const uint8_t *buf, size_t n, size_t *pos, uint32_t *v)
{
	if (*pos + 4 > n)
		return -1;
	memcpy(v, buf + *pos, 4);
	*pos += 4;
	return 0;
}

/* returns 0 and fills out, or -1 when the parcel is not an ISensorDataChangedListener.onDataChanged call */
static inline int ml_parse_callback(const uint8_t *buf, size_t n, struct ml_callback *out)
{
	struct ml_parcel want = { .len = 0 };
	size_t pos = 0;
	uint32_t strict, type, has, len;

	memset(out, 0, sizeof(*out));
	if (ml_get_u32(buf, n, &pos, &strict) < 0)
		return -1;
	if (ml_put_string16(&want, ML_LISTENER_DESCRIPTOR) < 0 || pos + want.len > n || memcmp(buf + pos, want.bytes, want.len))
		return -1;
	pos += want.len;
	if (ml_get_u32(buf, n, &pos, &type) < 0 || ml_get_u32(buf, n, &pos, &has) < 0)
		return -1;
	out->type = (int32_t)type;
	out->has_data = (int32_t)has;
	if (has != 0) {
		if (ml_get_u32(buf, n, &pos, &len) < 0 || len > ML_MAX_DATA || pos + len > n)
			return -1;
		out->len = len;
		out->data = buf + pos;
	}
	return 0;
}

#define ML_MSG_ACTIVITY_REQ 320 /* AP -> MCU, read-only */
#define ML_MSG_ACTIVITY_RSP 335 /* MCU -> AP */

/* id-335 body: nanopb {1: calories, 2: steps (daily total), 3: distance_m, 6: updated epoch} */
struct ml_activity {
	uint32_t calories, steps, distance_m, updated;
	unsigned have_steps;
};

static inline int ml_get_varint(const uint8_t *buf, size_t n, size_t *pos, uint64_t *v)
{
	*v = 0;
	for (int shift = 0; shift < 64 && *pos < n; shift += 7) {
		uint8_t b = buf[(*pos)++];

		*v |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80))
			return 0;
	}
	return -1;
}

/* returns 0 and fills out (unknown fields skipped), or -1 on malformed protobuf or a body without steps */
static inline int ml_decode_activity(const uint8_t *buf, size_t n, struct ml_activity *out)
{
	size_t pos = 0;
	uint64_t key, val;

	memset(out, 0, sizeof(*out));
	while (pos < n) {
		if (ml_get_varint(buf, n, &pos, &key) < 0)
			return -1;
		switch (key & 7) {
		case 0:
			if (ml_get_varint(buf, n, &pos, &val) < 0)
				return -1;
			switch (key >> 3) {
			case 1: out->calories = (uint32_t)val; break;
			case 2: out->steps = (uint32_t)val; out->have_steps = 1; break;
			case 3: out->distance_m = (uint32_t)val; break;
			case 6: out->updated = (uint32_t)val; break;
			}
			break;
		case 1:
			pos += 8;
			break;
		case 5:
			pos += 4;
			break;
		case 2:
			if (ml_get_varint(buf, n, &pos, &val) < 0 || val > n - pos)
				return -1;
			pos += (size_t)val;
			break;
		default:
			return -1;
		}
		if (pos > n)
			return -1;
	}
	return out->have_steps ? 0 : -1;
}

#endif
