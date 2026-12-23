#include "cast_msg.h"

#include <stdio.h>
#include <string.h>

static int fail(const char *msg)
{
	fprintf(stderr, "FAIL: %s\n", msg);
	return 1;
}

int main(void)
{
	struct cast_msg in;
	struct cast_msg out;
	uint8_t buf[512];
	size_t n = 0;

	memset(&in, 0, sizeof in);
	memset(&out, 0, sizeof out);
	strcpy(in.source_id, "sender-0");
	strcpy(in.destination_id, "receiver-0");
	strcpy(in.namespace, "urn:x-cast:com.google.cast.tp.heartbeat");
	strcpy(in.payload_utf8, "{\"type\":\"PING\"}");

	if (cast_msg_encode(&in, buf, sizeof buf, &n) != 0)
		return fail("encode PING");
	if (n < 4)
		return fail("encoded length too small");
	/* protocol_version field 1 varint 0, payload_type field 5 varint 0 */
	if (buf[0] != 0x08 || buf[1] != 0x00)
		return fail("protocol_version not 0");
	{
		size_t i;
		int saw_type = 0;

		for (i = 0; i + 1 < n; i++) {
			if (buf[i] == 0x28 && buf[i + 1] == 0x00) {
				saw_type = 1;
				break;
			}
		}
		if (!saw_type)
			return fail("payload_type not STRING 0");
	}

	if (cast_msg_decode(buf, n, &out) != 0)
		return fail("decode PING");
	if (strcmp(out.namespace, in.namespace) != 0)
		return fail("namespace mismatch");
	if (strcmp(out.payload_utf8, in.payload_utf8) != 0)
		return fail("payload mismatch");
	if (strcmp(out.source_id, in.source_id) != 0)
		return fail("source_id mismatch");
	if (strcmp(out.destination_id, in.destination_id) != 0)
		return fail("destination_id mismatch");

	memset(&out, 0, sizeof out);
	if (cast_msg_decode(buf, n - 1, &out) == 0)
		return fail("truncated buffer accepted");
	if (cast_msg_decode(buf, 0, &out) == 0)
		return fail("empty buffer accepted");

	return 0;
}
