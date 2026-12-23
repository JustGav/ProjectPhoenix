/*
 * pp-fetch - fetch one HTTPS URL to a file, verifying the server certificate.
 *
 *   pp-fetch [--max BYTES] [--ca FILE] URL OUTFILE
 *
 * BusyBox wget on the ZP100 has no TLS, and GitHub only serves HTTPS. This uses
 * the mbedTLS already in the image. The certificate chain and host name are
 * checked against the CA bundle (default /etc/ssl/certs/ca-certificates.crt),
 * so the clock must be set (NTP) - an unset clock is refused up front.
 * Follows up to 3 redirects (https only), handles Content-Length and chunked
 * bodies, refuses bodies over --max (default 8 MiB), and writes OUTFILE.tmp
 * then renames it, so OUTFILE is never partial.
 *
 * Exit: 0 ok, 2 usage, 3 network/TLS, 4 certificate, 5 HTTP status, 6 too large,
 *       7 file, 8 clock not set.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#ifdef MBEDTLS_USE_PSA_CRYPTO
#include <psa/crypto.h>
#endif

#define DEFAULT_CA   "/etc/ssl/certs/ca-certificates.crt"
#define DEFAULT_MAX  (8L * 1024 * 1024)
#define MAX_REDIRECT 3
#define TIMEOUT_MS   20000
#define MIN_YEAR     2025

static const char *g_ca = DEFAULT_CA;
static long g_max = DEFAULT_MAX;
static int g_insecure_http_for_tests;	/* PP_FETCH_TEST_HTTP=1: allow http:// (host tests only) */

struct conn {
	mbedtls_net_context net;
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	int tls;
	unsigned char buf[4096];
	size_t len, off;
};

static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static mbedtls_x509_crt g_cacert;
static char g_tmp[1100];	/* OUTFILE.tmp while it is being written; removed on any failure */

static void drop_tmp(void)
{
	if (g_tmp[0])
		unlink(g_tmp);
}

static void die(int code, const char *what)
{
	fprintf(stderr, "pp-fetch: %s\n", what);
	exit(code);
}

static void tls_die(int code, const char *what, int ret)
{
	char e[128];
	mbedtls_strerror(ret, e, sizeof e);
	fprintf(stderr, "pp-fetch: %s: %s (-0x%04x)\n", what, e, (unsigned)-ret);
	exit(code);
}

/* https://host[:port]/path -> parts. Returns 0 on success. */
static int parse_url(const char *url, int *tls, char *host, size_t hostsz, char *port, size_t portsz,
                     char *path, size_t pathsz)
{
	const char *p, *slash, *colon;
	size_t n;

	if (strncmp(url, "https://", 8) == 0) {
		*tls = 1;
		p = url + 8;
	} else if (g_insecure_http_for_tests && strncmp(url, "http://", 7) == 0) {
		*tls = 0;
		p = url + 7;
	} else {
		return -1;
	}
	slash = strchr(p, '/');
	if (!slash)
		slash = p + strlen(p);
	colon = memchr(p, ':', (size_t)(slash - p));
	n = (size_t)((colon ? colon : slash) - p);
	if (n == 0 || n >= hostsz)
		return -1;
	memcpy(host, p, n);
	host[n] = 0;
	if (colon) {
		n = (size_t)(slash - colon - 1);
		if (n == 0 || n >= portsz)
			return -1;
		memcpy(port, colon + 1, n);
		port[n] = 0;
	} else {
		snprintf(port, portsz, "%s", *tls ? "443" : "80");
	}
	snprintf(path, pathsz, "%s", *slash ? slash : "/");
	return strlen(path) < pathsz - 1 ? 0 : -1;
}

static int c_read_raw(struct conn *c, unsigned char *b, size_t n)
{
	int r;
	for (;;) {
		r = c->tls ? mbedtls_ssl_read(&c->ssl, b, n) : mbedtls_net_recv_timeout(&c->net, b, n, TIMEOUT_MS);
		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
		if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
			continue;
#endif
		if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
			return 0;
		return r;
	}
}

/* Next byte, -1 at EOF. */
static int c_getc(struct conn *c)
{
	if (c->off == c->len) {
		int r = c_read_raw(c, c->buf, sizeof c->buf);
		if (r < 0)
			tls_die(3, "read", r);
		if (r == 0)
			return -1;
		c->len = (size_t)r;
		c->off = 0;
	}
	return c->buf[c->off++];
}

static int c_getline(struct conn *c, char *line, size_t sz)
{
	size_t n = 0;
	int ch;
	while ((ch = c_getc(c)) >= 0) {
		if (ch == '\n') {
			if (n && line[n - 1] == '\r')
				n--;
			line[n] = 0;
			return 0;
		}
		if (n + 1 < sz)
			line[n++] = (char)ch;
	}
	return -1;
}

static void c_write(struct conn *c, const char *s)
{
	size_t len = strlen(s), off = 0;
	while (off < len) {
		int r = c->tls ? mbedtls_ssl_write(&c->ssl, (const unsigned char *)s + off, len - off)
		               : mbedtls_net_send(&c->net, (const unsigned char *)s + off, len - off);
		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (r <= 0)
			tls_die(3, "write", r);
		off += (size_t)r;
	}
}

static void c_open(struct conn *c, int tls, const char *host, const char *port)
{
	int r;
	uint32_t flags;

	memset(c, 0, sizeof *c);
	c->tls = tls;
	mbedtls_net_init(&c->net);
	r = mbedtls_net_connect(&c->net, host, port, MBEDTLS_NET_PROTO_TCP);
	if (r)
		tls_die(3, "connect", r);
	if (!tls)
		return;
	mbedtls_ssl_init(&c->ssl);
	mbedtls_ssl_config_init(&c->conf);
	r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
	                                MBEDTLS_SSL_PRESET_DEFAULT);
	if (r)
		tls_die(3, "tls config", r);
	mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_ca_chain(&c->conf, &g_cacert, NULL);
	mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &g_drbg);
	mbedtls_ssl_conf_read_timeout(&c->conf, TIMEOUT_MS);
	r = mbedtls_ssl_setup(&c->ssl, &c->conf);
	if (r)
		tls_die(3, "tls setup", r);
	r = mbedtls_ssl_set_hostname(&c->ssl, host);
	if (r)
		tls_die(3, "tls hostname", r);
	mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, NULL, mbedtls_net_recv_timeout);
	while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
			char why[256];
			flags = mbedtls_ssl_get_verify_result(&c->ssl);
			mbedtls_x509_crt_verify_info(why, sizeof why, "", flags);
			fprintf(stderr, "pp-fetch: certificate for %s rejected: %s", host, why);
			exit(4);
		}
		tls_die(3, "tls handshake", r);
	}
}

static void c_close(struct conn *c)
{
	if (c->tls) {
		mbedtls_ssl_close_notify(&c->ssl);
		mbedtls_ssl_free(&c->ssl);
		mbedtls_ssl_config_free(&c->conf);
	}
	mbedtls_net_free(&c->net);
}

static void put_bytes(FILE *f, const unsigned char *b, size_t n, long *total)
{
	*total += (long)n;
	if (*total > g_max)
		die(6, "response larger than --max");
	if (n && fwrite(b, 1, n, f) != n)
		die(7, "write failed");
}

/* Copy n bytes (or to EOF when n < 0) from the connection to f. */
static void copy_body(struct conn *c, FILE *f, long n, long *total)
{
	if (c->off < c->len) {
		size_t have = c->len - c->off;
		if (n >= 0 && (long)have > n)
			have = (size_t)n;
		put_bytes(f, c->buf + c->off, have, total);
		c->off += have;
		if (n >= 0)
			n -= (long)have;
		if (n == 0)
			return;	/* the rest of the buffer belongs to what follows (next chunk) */
	}
	while (n != 0) {
		size_t want = sizeof c->buf;
		int r;
		if (n > 0 && (long)want > n)
			want = (size_t)n;
		r = c_read_raw(c, c->buf, want);
		if (r < 0)
			tls_die(3, "read", r);
		if (r == 0) {
			if (n > 0)
				die(3, "connection closed early");
			break;
		}
		put_bytes(f, c->buf, (size_t)r, total);
		if (n > 0)
			n -= r;
	}
	c->off = c->len = 0;
}

int main(int argc, char **argv)
{
	char url[1024], host[256], port[8], path[1024], line[1024], req[1400], tmp[1100];
	const char *out;
	int i, redirects, tls, r;
	FILE *f;

	g_insecure_http_for_tests = getenv("PP_FETCH_TEST_HTTP") && !strcmp(getenv("PP_FETCH_TEST_HTTP"), "1");
	for (i = 1; i < argc - 2; i++) {
		if (!strcmp(argv[i], "--max") && i + 1 < argc - 2) {
			g_max = strtol(argv[++i], NULL, 10);
			if (g_max <= 0)
				die(2, "bad --max");
		} else if (!strcmp(argv[i], "--ca") && i + 1 < argc - 2) {
			g_ca = argv[++i];
		} else {
			break;
		}
	}
	if (argc - i != 2) {
		fprintf(stderr, "usage: pp-fetch [--max BYTES] [--ca FILE] URL OUTFILE\n");
		return 2;
	}
	if (strlen(argv[i]) >= sizeof url)
		die(2, "URL too long");
	snprintf(url, sizeof url, "%s", argv[i]);
	out = argv[i + 1];
	if (strlen(out) + 5 >= sizeof tmp)
		die(2, "OUTFILE too long");
	snprintf(tmp, sizeof tmp, "%s.tmp", out);
	atexit(drop_tmp);

	{
		time_t now = time(NULL);
		struct tm tm;
		gmtime_r(&now, &tm);
		if (tm.tm_year + 1900 < MIN_YEAR && !getenv("PP_FETCH_IGNORE_CLOCK"))
			die(8, "the clock is not set yet (waiting for NTP); certificates cannot be checked");
	}

#ifdef MBEDTLS_USE_PSA_CRYPTO
	if (psa_crypto_init() != PSA_SUCCESS)
		die(3, "psa init failed");
#endif
	mbedtls_entropy_init(&g_entropy);
	mbedtls_ctr_drbg_init(&g_drbg);
	r = mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy, (const unsigned char *)"pp-fetch", 8);
	if (r)
		tls_die(3, "rng", r);
	mbedtls_x509_crt_init(&g_cacert);
	r = mbedtls_x509_crt_parse_file(&g_cacert, g_ca);
	if (r < 0)
		tls_die(4, "CA bundle", r);

	for (redirects = 0;; redirects++) {
		struct conn c;
		long clen = -1, total = 0;
		int status, chunked = 0;
		char location[1024] = "";

		if (parse_url(url, &tls, host, sizeof host, port, sizeof port, path, sizeof path))
			die(2, "only https:// URLs are supported");
		c_open(&c, tls, host, port);
		snprintf(req, sizeof req,
		         "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: pp-fetch/1\r\nAccept: */*\r\n"
		         "Connection: close\r\n\r\n", path, host);
		c_write(&c, req);
		if (c_getline(&c, line, sizeof line) || sscanf(line, "HTTP/%*s %d", &status) != 1)
			die(3, "bad HTTP response");
		while (!c_getline(&c, line, sizeof line) && line[0]) {
			if (!strncasecmp(line, "Content-Length:", 15))
				clen = strtol(line + 15, NULL, 10);
			else if (!strncasecmp(line, "Transfer-Encoding:", 18) && strstr(line + 18, "chunked"))
				chunked = 1;
			else if (!strncasecmp(line, "Location:", 9)) {
				const char *v = line + 9;
				while (*v == ' ')
					v++;
				snprintf(location, sizeof location, "%s", v);
			}
		}
		if (status >= 300 && status < 400 && location[0]) {
			c_close(&c);
			if (redirects >= MAX_REDIRECT)
				die(5, "too many redirects");
			if (location[0] == '/') {
				int dflt = !strcmp(port, tls ? "443" : "80");
				const char *parts[6] = {tls ? "https://" : "http://", host, dflt ? "" : ":", dflt ? "" : port,
				                        location, NULL};
				size_t len = 0, k;
				for (k = 0; parts[k]; k++) {
					size_t pl = strlen(parts[k]);
					if (len + pl >= sizeof url)
						die(5, "redirect URL too long");
					memcpy(url + len, parts[k], pl);
					len += pl;
				}
				url[len] = 0;
			} else {
				snprintf(url, sizeof url, "%s", location);
			}
			continue;
		}
		if (status != 200) {
			fprintf(stderr, "pp-fetch: HTTP %d for %s\n", status, url);
			return 5;
		}
		if (clen > g_max)
			die(6, "response larger than --max");
		f = fopen(tmp, "wb");
		if (!f)
			die(7, strerror(errno));
		snprintf(g_tmp, sizeof g_tmp, "%s", tmp);
		if (chunked) {
			for (;;) {
				long n;
				if (c_getline(&c, line, sizeof line))
					die(3, "bad chunk");
				n = strtol(line, NULL, 16);
				if (n < 0)
					die(3, "bad chunk size");
				if (n == 0)
					break;
				copy_body(&c, f, n, &total);
				if (c_getline(&c, line, sizeof line))
					die(3, "bad chunk end");
			}
		} else {
			copy_body(&c, f, clen, &total);
		}
		c_close(&c);
		if (fflush(f) || fsync(fileno(f)) || fclose(f))
			die(7, "write failed");
		if (rename(tmp, out))
			die(7, strerror(errno));
		g_tmp[0] = 0;
		return 0;
	}
}
