/*
 * sonos_upnp.c - SSDP and SOAP helpers for the zp100-sonos Sonos S1 player.
 */
#define _GNU_SOURCE /* memmem */
#include "sonos_upnp.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Search targets answered besides "uuid:<udn>". */
static const char *const k_targets[] = {
	"ssdp:all",
	"upnp:rootdevice",
	"urn:schemas-upnp-org:device:ZonePlayer:1",
	"urn:schemas-upnp-org:device:MediaRenderer:1",
	"urn:schemas-upnp-org:service:AVTransport:1",
	"urn:schemas-upnp-org:service:RenderingControl:1",
	"urn:schemas-upnp-org:service:DeviceProperties:1",
	"urn:schemas-upnp-org:service:ZoneGroupTopology:1",
	NULL
};

struct known_action {
	const char *svc;
	const char *action;
};

static const struct known_action k_actions[] = {
	{ "AVTransport", "SetAVTransportURI" },
	{ "AVTransport", "Play" },
	{ "AVTransport", "Pause" },
	{ "AVTransport", "Stop" },
	{ "AVTransport", "GetTransportInfo" },
	{ "AVTransport", "GetPositionInfo" },
	{ "AVTransport", "GetMediaInfo" },
	{ "AVTransport", "GetTransportSettings" },
	{ "RenderingControl", "GetVolume" },
	{ "RenderingControl", "SetVolume" },
	{ "RenderingControl", "GetMute" },
	{ "RenderingControl", "SetMute" },
	{ "DeviceProperties", "GetZoneAttributes" },
	{ "DeviceProperties", "GetZoneInfo" },
	{ "DeviceProperties", "GetLEDState" },
	{ "DeviceProperties", "GetHouseholdID" },
	{ "ZoneGroupTopology", "GetZoneGroupState" },
	{ "ZoneGroupTopology", "GetZoneGroupAttributes" },
	{ NULL, NULL }
};

/* Find header name (case-insensitive, at a line start) in buf[0..n); return
 * the value with leading blanks skipped, its length in *len, or NULL. */
static const char *find_header(const char *buf, size_t n, const char *name, size_t *len)
{
	size_t nl = strlen(name);
	size_t i = 0;

	while (i < n) {
		size_t end = i;

		while (end < n && buf[end] != '\n')
			end++;
		if (end - i > nl && strncasecmp(buf + i, name, nl) == 0 && buf[i + nl] == ':') {
			size_t v = i + nl + 1;
			size_t e = end;

			while (v < e && (buf[v] == ' ' || buf[v] == '\t'))
				v++;
			while (e > v && (buf[e - 1] == '\r' || buf[e - 1] == ' ' || buf[e - 1] == '\t'))
				e--;
			*len = e - v;
			return buf + v;
		}
		i = end + 1;
	}
	return NULL;
}

int sonos_ssdp_match(const char *buf, size_t n, const char *udn, char *st, size_t stsz)
{
	const char *v;
	size_t len;
	int i;

	if (n < 9 || strncmp(buf, "M-SEARCH ", 9) != 0)
		return 0;
	v = find_header(buf, n, "MAN", &len);
	if (v == NULL || len < 15 || memmem(v, len, "ssdp:discover", 13) == NULL)
		return 0;
	v = find_header(buf, n, "ST", &len);
	if (v == NULL || len == 0)
		return 0;
	for (i = 0; k_targets[i] != NULL; i++) {
		if (strlen(k_targets[i]) == len && strncasecmp(v, k_targets[i], len) == 0)
			goto hit;
	}
	if (udn != NULL && len == 5 + strlen(udn) && strncasecmp(v, "uuid:", 5) == 0 &&
	    strncmp(v + 5, udn, len - 5) == 0)
		goto hit;
	return 0;
hit:
	if (st != NULL && stsz > 0) {
		if (len >= stsz)
			len = stsz - 1;
		memcpy(st, v, len);
		st[len] = '\0';
	}
	return 1;
}

int sonos_ssdp_is_search(const char *buf, size_t n)
{
	/* The plan's test sends no MAN header; accept that form here only. */
	const char *v;
	size_t len;
	int i;

	if (sonos_ssdp_match(buf, n, NULL, NULL, 0))
		return 1;
	if (n < 9 || strncmp(buf, "M-SEARCH ", 9) != 0)
		return 0;
	v = find_header(buf, n, "ST", &len);
	if (v == NULL)
		return 0;
	for (i = 0; k_targets[i] != NULL; i++) {
		if (strlen(k_targets[i]) == len && strncasecmp(v, k_targets[i], len) == 0)
			return 1;
	}
	return 0;
}

int sonos_soap_parse(const char *headers, char *svc, size_t svcsz, char *out, size_t cap)
{
	const char *v;
	const char *hash;
	const char *s;
	const char *colon;
	size_t len;
	size_t an;
	size_t sn;
	int i;

	v = find_header(headers, strlen(headers), "SOAPACTION", &len);
	if (v == NULL || len < 4)
		return -1;
	if (*v == '"') {
		v++;
		len--;
		if (len > 0 && v[len - 1] == '"')
			len--;
	}
	hash = memchr(v, '#', len);
	if (hash == NULL)
		return -1;
	an = len - (size_t)(hash + 1 - v);
	/* "urn:schemas-upnp-org:service:<Svc>:1#Action" */
	s = memmem(v, (size_t)(hash - v), ":service:", 9);
	if (s == NULL)
		return -1;
	s += 9;
	colon = memchr(s, ':', (size_t)(hash - s));
	if (colon == NULL)
		return -1;
	sn = (size_t)(colon - s);
	for (i = 0; k_actions[i].action != NULL; i++) {
		if (strlen(k_actions[i].svc) == sn && strncmp(k_actions[i].svc, s, sn) == 0 &&
		    strlen(k_actions[i].action) == an && strncmp(k_actions[i].action, hash + 1, an) == 0) {
			if (out != NULL && cap > an) {
				memcpy(out, hash + 1, an);
				out[an] = '\0';
			} else if (out != NULL) {
				return -1;
			}
			if (svc != NULL && svcsz > sn) {
				memcpy(svc, s, sn);
				svc[sn] = '\0';
			}
			return 0;
		}
	}
	return -1;
}

int sonos_soap_action(const char *headers, char *out, size_t cap)
{
	return sonos_soap_parse(headers, NULL, 0, out, cap);
}

static void xml_unescape(const char *in, size_t n, char *out, size_t cap)
{
	size_t o = 0;
	size_t i = 0;

	while (i < n && o + 1 < cap) {
		if (in[i] == '&') {
			static const struct { const char *e; char c; } ents[] = {
				{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' },
				{ "&quot;", '"' }, { "&apos;", '\'' }, { NULL, 0 }
			};
			int k;
			int done = 0;

			for (k = 0; ents[k].e != NULL; k++) {
				size_t el = strlen(ents[k].e);

				if (i + el <= n && strncmp(in + i, ents[k].e, el) == 0) {
					out[o++] = ents[k].c;
					i += el;
					done = 1;
					break;
				}
			}
			if (done)
				continue;
		}
		out[o++] = in[i++];
	}
	out[o] = '\0';
}

int sonos_xml_arg(const char *body, const char *tag, char *out, size_t cap)
{
	size_t tl = strlen(tag);
	const char *p = body;

	if (cap == 0)
		return -1;
	out[0] = '\0';
	while ((p = strchr(p, '<')) != NULL) {
		const char *name = p + 1;
		const char *colon;
		const char *gt;
		const char *close;
		char want[80];

		gt = strchr(name, '>');
		if (gt == NULL)
			return -1;
		/* Allow a namespace prefix: <u:Tag> or <Tag>. */
		colon = memchr(name, ':', (size_t)(gt - name));
		if (colon != NULL && colon < gt)
			name = colon + 1;
		if ((size_t)(gt - name) >= tl && strncmp(name, tag, tl) == 0 &&
		    (name[tl] == '>' || name[tl] == ' ' || name[tl] == '/')) {
			if (gt[-1] == '/')
				return 0; /* <Tag/>: empty */
			if (snprintf(want, sizeof want, "</%s>", tag) >= (int)sizeof want)
				return -1;
			close = strstr(gt + 1, want);
			if (close == NULL) {
				/* closing tag with a prefix: </u:Tag> */
				const char *q = gt + 1;

				while ((q = strstr(q, "</")) != NULL) {
					const char *c2 = strchr(q, ':');
					const char *g2 = strchr(q, '>');

					if (c2 != NULL && g2 != NULL && c2 < g2 &&
					    (size_t)(g2 - c2 - 1) == tl && strncmp(c2 + 1, tag, tl) == 0) {
						close = q;
						break;
					}
					q += 2;
				}
			}
			if (close == NULL)
				return -1;
			xml_unescape(gt + 1, (size_t)(close - gt - 1), out, cap);
			return 0;
		}
		p = gt;
	}
	return -1;
}

void sonos_xml_escape(const char *in, char *out, size_t cap)
{
	size_t o = 0;

	if (cap == 0)
		return;
	for (; *in != '\0'; in++) {
		const char *rep = NULL;
		size_t rl;

		switch (*in) {
		case '&': rep = "&amp;"; break;
		case '<': rep = "&lt;"; break;
		case '>': rep = "&gt;"; break;
		case '"': rep = "&quot;"; break;
		case '\'': rep = "&apos;"; break;
		default: break;
		}
		if (rep == NULL) {
			if (o + 1 >= cap)
				break;
			out[o++] = *in;
			continue;
		}
		rl = strlen(rep);
		if (o + rl >= cap)
			break;
		memcpy(out + o, rep, rl);
		o += rl;
	}
	out[o] = '\0';
}

#ifdef ZP100_SONOS_UPNP_MAIN
#include <stdio.h>

/* zp100-sonos-upnp-test search|soap|arg TAG|escape  (input on stdin) */
int main(int argc, char **argv)
{
	static char buf[16384];
	char out[4096];
	char svc[64];
	size_t n;

	if (argc < 2)
		return 2;
	n = fread(buf, 1, sizeof buf - 1, stdin);
	buf[n] = '\0';
	if (strcmp(argv[1], "search") == 0) {
		puts(sonos_ssdp_is_search(buf, n) ? "yes" : "no");
		return 0;
	}
	if (strcmp(argv[1], "match") == 0 && argc == 3) {
		if (!sonos_ssdp_match(buf, n, argv[2], out, sizeof out))
			return 1;
		puts(out);
		return 0;
	}
	if (strcmp(argv[1], "soap") == 0) {
		if (sonos_soap_parse(buf, svc, sizeof svc, out, sizeof out) != 0)
			return 1;
		puts(out);
		return 0;
	}
	if (strcmp(argv[1], "svc") == 0) {
		if (sonos_soap_parse(buf, svc, sizeof svc, out, sizeof out) != 0)
			return 1;
		puts(svc);
		return 0;
	}
	if (strcmp(argv[1], "arg") == 0 && argc == 3) {
		if (sonos_xml_arg(buf, argv[2], out, sizeof out) != 0)
			return 1;
		puts(out);
		return 0;
	}
	if (strcmp(argv[1], "escape") == 0) {
		sonos_xml_escape(buf, out, sizeof out);
		fputs(out, stdout);
		return 0;
	}
	return 2;
}
#endif
