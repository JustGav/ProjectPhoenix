#include "airplay_rtsp.h"

#include <string.h>

static const char *const methods[] = {
	"OPTIONS",
	"ANNOUNCE",
	"SETUP",
	"RECORD",
	"PAUSE",
	"FLUSH",
	"TEARDOWN",
	"SET_PARAMETER",
	"GET_PARAMETER",
	NULL
};

static int ascii_tolower(int c)
{
	if (c >= 'A' && c <= 'Z')
		return c + ('a' - 'A');
	return c;
}

static int header_name_eq(const char *name, size_t nlen, const char *want)
{
	size_t i;
	size_t wlen = strlen(want);

	if (nlen != wlen)
		return 0;
	for (i = 0; i < nlen; i++) {
		if (ascii_tolower((unsigned char)name[i]) !=
		    ascii_tolower((unsigned char)want[i]))
			return 0;
	}
	return 1;
}

/*
 * Any well-formed method token parses; the daemon answers ones it does not
 * implement with 400 and keeps the connection. Senders probe with requests
 * such as "GET /info" or "POST /fp-setup" before ANNOUNCE, so rejecting them
 * here (and dropping the connection) broke pyatv and other clients.
 */
static int method_allowed(const char *method, size_t mlen)
{
	size_t i;

	for (i = 0; methods[i]; i++) {
		if (strlen(methods[i]) == mlen &&
		    memcmp(methods[i], method, mlen) == 0)
			return 1;
	}
	for (i = 0; i < mlen; i++) {
		char c = method[i];

		if (!((c >= 'A' && c <= 'Z') || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

static const char *find_crlf(const char *p, const char *end)
{
	while (p + 1 < end) {
		if (p[0] == '\r' && p[1] == '\n')
			return p;
		p++;
	}
	return NULL;
}

static int parse_cseq(const char *val, const char *end, int *out)
{
	int n = 0;
	int saw = 0;

	while (val < end && (*val == ' ' || *val == '\t'))
		val++;
	while (val < end && *val >= '0' && *val <= '9') {
		int digit = *val - '0';

		if (n > 214748364 || (n == 214748364 && digit > 7))
			return -1;
		n = n * 10 + digit;
		saw = 1;
		val++;
	}
	while (val < end && (*val == ' ' || *val == '\t'))
		val++;
	if (!saw || val != end)
		return -1;
	*out = n;
	return 0;
}

static void copy_header_val(char *dst, size_t dstsz, const char *val,
			    const char *end)
{
	size_t n;

	if (dstsz == 0)
		return;
	while (val < end && (*val == ' ' || *val == '\t'))
		val++;
	while (end > val && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	n = (size_t)(end - val);
	if (n >= dstsz)
		n = dstsz - 1;
	memcpy(dst, val, n);
	dst[n] = '\0';
}

int airplay_rtsp_parse(const char *buf, size_t n, struct airplay_rtsp *out)
{
	const char *line;
	const char *nl;
	const char *sp1;
	const char *sp2;
	const char *hdr_end;
	size_t mlen;
	size_t ulen;
	int saw_cseq = 0;
	int i;

	if (!buf || !out || n < 4)
		return -1;

	memset(out, 0, sizeof *out);

	/* Require a terminating blank line. */
	hdr_end = NULL;
	for (i = 0; (size_t)i + 3 < n; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' &&
		    buf[i + 2] == '\r' && buf[i + 3] == '\n') {
			hdr_end = buf + i + 4;
			break;
		}
	}
	if (!hdr_end)
		return -1;
	out->header_len = (size_t)(hdr_end - buf);

	line = buf;
	nl = find_crlf(line, hdr_end);
	if (!nl || nl == line)
		return -1;

	sp1 = memchr(line, ' ', (size_t)(nl - line));
	if (!sp1 || sp1 == line)
		return -1;
	sp2 = memchr(sp1 + 1, ' ', (size_t)(nl - (sp1 + 1)));
	if (!sp2 || sp2 == sp1 + 1)
		return -1;
	if ((size_t)(nl - (sp2 + 1)) < 5 ||
	    memcmp(sp2 + 1, "RTSP/", 5) != 0)
		return -1;

	mlen = (size_t)(sp1 - line);
	if (mlen == 0 || mlen >= AIRPLAY_RTSP_METHOD_MAX)
		return -1;
	if (!method_allowed(line, mlen))
		return -1;
	memcpy(out->method, line, mlen);
	out->method[mlen] = '\0';

	ulen = (size_t)(sp2 - (sp1 + 1));
	if (ulen >= AIRPLAY_RTSP_URI_MAX)
		ulen = AIRPLAY_RTSP_URI_MAX - 1;
	memcpy(out->uri, sp1 + 1, ulen);
	out->uri[ulen] = '\0';

	line = nl + 2;
	while (line < hdr_end) {
		const char *colon;
		const char *val;
		size_t nlen;

		if (line + 1 < hdr_end && line[0] == '\r' && line[1] == '\n')
			break;
		nl = find_crlf(line, hdr_end);
		if (!nl)
			return -1;
		colon = memchr(line, ':', (size_t)(nl - line));
		if (!colon || colon == line)
			return -1;
		nlen = (size_t)(colon - line);
		val = colon + 1;
		if (header_name_eq(line, nlen, "CSeq")) {
			if (parse_cseq(val, nl, &out->cseq) != 0)
				return -1;
			saw_cseq = 1;
		} else if (header_name_eq(line, nlen, "Apple-Challenge")) {
			out->has_apple_challenge = 1;
			copy_header_val(out->apple_challenge,
					sizeof out->apple_challenge, val, nl);
		} else if (header_name_eq(line, nlen, "Transport")) {
			copy_header_val(out->transport, sizeof out->transport,
					val, nl);
		} else if (header_name_eq(line, nlen, "Session")) {
			copy_header_val(out->session, sizeof out->session, val,
					nl);
		} else if (header_name_eq(line, nlen, "Content-Length")) {
			int clen = 0;

			if (parse_cseq(val, nl, &clen) != 0)
				return -1;
			out->content_length = clen;
		}
		line = nl + 2;
	}

	if (!saw_cseq)
		return -1;
	return 0;
}
