#include "cast_msg.h"

#include <string.h>

static int put_byte(uint8_t *buf, size_t cap, size_t *pos, uint8_t b)
{
	if (*pos >= cap)
		return -1;
	buf[(*pos)++] = b;
	return 0;
}

static int put_varint(uint8_t *buf, size_t cap, size_t *pos, uint32_t v)
{
	while (v >= 0x80) {
		if (put_byte(buf, cap, pos, (uint8_t)((v & 0x7f) | 0x80)) != 0)
			return -1;
		v >>= 7;
	}
	return put_byte(buf, cap, pos, (uint8_t)v);
}

static int put_bytes(uint8_t *buf, size_t cap, size_t *pos, uint32_t field,
		     const uint8_t *s, size_t len)
{
	if (s == NULL && len != 0)
		return -1;
	if (len > 0xffffffffu)
		return -1;
	if (put_varint(buf, cap, pos, (field << 3) | 2) != 0)
		return -1;
	if (put_varint(buf, cap, pos, (uint32_t)len) != 0)
		return -1;
	if (len > cap - *pos)
		return -1;
	if (len > 0)
		memcpy(buf + *pos, s, len);
	*pos += len;
	return 0;
}

static int put_string(uint8_t *buf, size_t cap, size_t *pos, uint32_t field,
		      const char *s)
{
	if (s == NULL)
		return -1;
	return put_bytes(buf, cap, pos, field, (const uint8_t *)s, strlen(s));
}

int cast_msg_encode(const struct cast_msg *in, uint8_t *buf, size_t cap, size_t *n)
{
	size_t pos = 0;

	if (in == NULL || buf == NULL || n == NULL)
		return -1;

	/* field 1 protocol_version = 0 */
	if (put_varint(buf, cap, &pos, (1u << 3) | 0) != 0)
		return -1;
	if (put_varint(buf, cap, &pos, 0) != 0)
		return -1;
	if (put_string(buf, cap, &pos, 2, in->source_id) != 0)
		return -1;
	if (put_string(buf, cap, &pos, 3, in->destination_id) != 0)
		return -1;
	if (put_string(buf, cap, &pos, 4, in->namespace) != 0)
		return -1;
	/* field 5 payload_type: 0 STRING, 1 BINARY */
	if (put_varint(buf, cap, &pos, (5u << 3) | 0) != 0)
		return -1;
	if (put_varint(buf, cap, &pos, in->payload_type == 1 ? 1u : 0u) != 0)
		return -1;
	if (in->payload_type == 1) {
		if (put_bytes(buf, cap, &pos, 7, in->payload_bin,
			      in->payload_bin_len) != 0)
			return -1;
	} else if (put_string(buf, cap, &pos, 6, in->payload_utf8) != 0) {
		return -1;
	}

	*n = pos;
	return 0;
}

static int get_varint(const uint8_t *buf, size_t n, size_t *pos, uint32_t *out)
{
	uint32_t v = 0;
	int shift = 0;

	while (*pos < n) {
		uint8_t b = buf[(*pos)++];

		if (shift > 28)
			return -1;
		v |= (uint32_t)(b & 0x7f) << shift;
		if ((b & 0x80) == 0) {
			*out = v;
			return 0;
		}
		shift += 7;
	}
	return -1;
}

static int copy_str(char *dst, size_t dstsz, const uint8_t *src, size_t len)
{
	if (len >= dstsz)
		return -1;
	memcpy(dst, src, len);
	dst[len] = '\0';
	return 0;
}

static int skip_field(const uint8_t *buf, size_t n, size_t *pos, uint32_t wire)
{
	uint32_t len;

	if (wire == 0)
		return get_varint(buf, n, pos, &len);
	if (wire == 1) {
		if (8 > n - *pos)
			return -1;
		*pos += 8;
		return 0;
	}
	if (wire == 2) {
		if (get_varint(buf, n, pos, &len) != 0)
			return -1;
		if (len > n - *pos)
			return -1;
		*pos += len;
		return 0;
	}
	if (wire == 5) {
		if (4 > n - *pos)
			return -1;
		*pos += 4;
		return 0;
	}
	return -1;
}

int cast_msg_decode(const uint8_t *buf, size_t n, struct cast_msg *out)
{
	size_t pos = 0;

	if (buf == NULL || out == NULL || n == 0)
		return -1;

	memset(out, 0, sizeof *out);

	while (pos < n) {
		uint32_t tag;
		uint32_t field;
		uint32_t wire;
		uint32_t len;
		uint32_t unused;

		if (get_varint(buf, n, &pos, &tag) != 0)
			return -1;
		field = tag >> 3;
		wire = tag & 7;
		if (field == 0)
			return -1;

		if (field == 1 && wire == 0) {
			if (get_varint(buf, n, &pos, &unused) != 0)
				return -1;
			continue;
		}
		if (field == 5 && wire == 0) {
			if (get_varint(buf, n, &pos, &unused) != 0)
				return -1;
			out->payload_type = unused == 1 ? 1 : 0;
			continue;
		}
		if ((field == 2 || field == 3 || field == 4 || field == 6 ||
		     field == 7) &&
		    wire == 2) {
			if (get_varint(buf, n, &pos, &len) != 0)
				return -1;
			if (len > n - pos)
				return -1;
			if (field == 2) {
				if (copy_str(out->source_id, sizeof out->source_id,
					     buf + pos, len) != 0)
					return -1;
			} else if (field == 3) {
				if (copy_str(out->destination_id,
					     sizeof out->destination_id, buf + pos,
					     len) != 0)
					return -1;
			} else if (field == 4) {
				if (copy_str(out->namespace, sizeof out->namespace,
					     buf + pos, len) != 0)
					return -1;
			} else if (field == 6) {
				if (copy_str(out->payload_utf8,
					     sizeof out->payload_utf8, buf + pos,
					     len) != 0)
					return -1;
			} else {
				if (len > sizeof out->payload_bin)
					return -1;
				memcpy(out->payload_bin, buf + pos, len);
				out->payload_bin_len = len;
			}
			pos += len;
			continue;
		}
		if (skip_field(buf, n, &pos, wire) != 0)
			return -1;
	}
	return 0;
}
