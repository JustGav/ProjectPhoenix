#ifndef CAST_MSG_H
#define CAST_MSG_H

#include <stddef.h>
#include <stdint.h>

#define CAST_MSG_ID_MAX 64
#define CAST_MSG_NS_MAX 128
#define CAST_MSG_PAYLOAD_MAX 4096

struct cast_msg {
	char source_id[CAST_MSG_ID_MAX];
	char destination_id[CAST_MSG_ID_MAX];
	char namespace[CAST_MSG_NS_MAX];
	int payload_type;
	char payload_utf8[CAST_MSG_PAYLOAD_MAX];
	uint8_t payload_bin[CAST_MSG_PAYLOAD_MAX];
	size_t payload_bin_len;
};

int cast_msg_decode(const uint8_t *buf, size_t n, struct cast_msg *out);
int cast_msg_encode(const struct cast_msg *in, uint8_t *buf, size_t cap, size_t *n);

#endif
