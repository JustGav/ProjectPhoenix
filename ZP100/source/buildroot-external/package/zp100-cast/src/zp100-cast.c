/*
 * zp100-cast.c — Project Phoenix Cast V2 audio receiver for Sonos ZP100
 *
 * TLS CastMessage server on port 8009. Self-signed certs live in
 * /jffs/pp-settings. No Google Cast CA material.
 */

#define _POSIX_C_SOURCE 200809L

#include "cast_msg.h"
#include "cast_slots.h"
#include "priority.h"
#include "pcm_out.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/md.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ticket.h>
#include <mbedtls/x509_crt.h>

#define CAST_PORT_DEFAULT 8009
#define CAST_FRAME_MAX 16384
#define CAST_NAME_MAX 64
#define CAST_ID_MAX 64
#define CAST_URL_MAX 1024
#define CAST_HANDSHAKE_MS 15000
/* Senders connected at once: Music Assistant, Home Assistant, a phone, ... */
#define CAST_MAX_SESSIONS 4
#define CAST_PATH_MAX 512
#define CAST_ORDER_MAX 64
#define CAST_MEDIA_MAX (8 * 1024 * 1024)
#define NS_CONNECTION "urn:x-cast:com.google.cast.tp.connection"
#define NS_HEARTBEAT "urn:x-cast:com.google.cast.tp.heartbeat"
#define NS_DEVICEAUTH "urn:x-cast:com.google.cast.tp.deviceauth"
#define NS_RECEIVER "urn:x-cast:com.google.cast.receiver"
#define NS_MEDIA "urn:x-cast:com.google.cast.media"
#define APP_ID_DMR "CC1AD845"

static volatile sig_atomic_t g_stop;

struct daemon_cfg {
	char conf_path[CAST_PATH_MAX];
	char settings_dir[CAST_PATH_MAX];
	char status_path[CAST_PATH_MAX];
	char pid_path[CAST_PATH_MAX];
	char mdns_dir[CAST_PATH_MAX];
	char mdns_path[CAST_PATH_MAX];
	char cert_path[CAST_PATH_MAX];
	char key_path[CAST_PATH_MAX];
	char id_path[CAST_PATH_MAX];
	char priority_path[CAST_PATH_MAX];
	char sendspin_path[CAST_PATH_MAX];
	char media_path[CAST_PATH_MAX];
	char zp_sock[CAST_PATH_MAX];
	char airplay_status[CAST_PATH_MAX];
	char sonos_status[CAST_PATH_MAX];
	int port;
};

struct session {
	int fd;
	int handshake_done;
	int hs_want_write;   /* last handshake step returned WANT_WRITE */
	long long hs_started_ms;
	mbedtls_ssl_context ssl;
	char sender_id[CAST_MSG_ID_MAX];
	int connected;
	int launched;
	char app_id[32];     /* the app the sender launched; we play its media either way */
	int media_session;
	int media_loaded;
	int playing;
	int paused;
	double volume;
	int muted;
	char content_id[CAST_URL_MAX];
	char content_type[128];
	char session_id[40];
	char transport_id[16];
	pid_t load_pid;
	pid_t play_pid;
	int load_req;
	int load_autoplay;
	long long last_ms;   /* last message received */
};

struct tls_state {
	mbedtls_entropy_context entropy;
	mbedtls_ctr_drbg_context ctr;
	mbedtls_x509_crt cert;
	mbedtls_pk_context key;
	mbedtls_ssl_config conf;
};

static struct daemon_cfg g_cfg;
static struct tls_state g_tls;
static struct session g_sess[CAST_MAX_SESSIONS];
static char g_name[CAST_NAME_MAX + 1];
static char g_id[CAST_ID_MAX + 1];
static char g_error[128];
static int g_playing;
static int g_amp;
static int g_status_running;
static int g_listen_fd = -1;
static int g_saved_mute = -1;
static char g_saved_input[16];

static const char *env_or(const char *key, const char *fallback)
{
	const char *v = getenv(key);

	return (v != NULL && v[0] != '\0') ? v : fallback;
}

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* CAST_DEBUG=1: log each connection, TLS result and Cast message, with the time. */
static int g_debug;

static void dbg(const char *fmt, ...)
{
	va_list ap;
	char ts[16];
	time_t t;
	struct tm tm;

	if (!g_debug)
		return;
	t = time(NULL);
	localtime_r(&t, &tm);
	strftime(ts, sizeof ts, "%H:%M:%S", &tm);
	fprintf(stderr, "%s cast-dbg: ", ts);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int mkdir_p(const char *path)
{
	char tmp[CAST_PATH_MAX];
	size_t n;
	size_t i;

	n = strlen(path);
	if (n == 0 || n >= sizeof tmp)
		return -1;
	memcpy(tmp, path, n + 1);
	for (i = 1; i < n; i++) {
		if (tmp[i] != '/')
			continue;
		tmp[i] = '\0';
		if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
			return -1;
		tmp[i] = '/';
	}
	if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static int write_file(const char *path, const char *data)
{
	FILE *fp;
	char tmp[CAST_PATH_MAX + 8];

	if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
		return -1;
	fp = fopen(tmp, "w");
	if (fp == NULL)
		return -1;
	if (fputs(data, fp) < 0) {
		fclose(fp);
		unlink(tmp);
		return -1;
	}
	if (fclose(fp) != 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int mkdir_parent(const char *path)
{
	char dir[CAST_PATH_MAX];
	char *slash;

	if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir)
		return -1;
	slash = strrchr(dir, '/');
	if (slash == NULL || slash == dir)
		return 0;
	*slash = '\0';
	return mkdir_p(dir);
}

static void write_status(void)
{
	char buf[256];

	snprintf(buf, sizeof buf, "running=%d\nplaying=%d\nerror=%s\n",
		 g_status_running ? 1 : 0, g_playing ? 1 : 0, g_error);
	(void)mkdir_parent(g_cfg.status_path);
	mkdir_p("/var/run");
	(void)write_file(g_cfg.status_path, buf);
}

static void set_error(const char *msg)
{
	if (msg == NULL)
		msg = "";
	snprintf(g_error, sizeof g_error, "%s", msg);
	write_status();
}

static int read_kv_file(const char *path, const char *key, char *out, size_t outsz)
{
	FILE *fp;
	char line[256];
	size_t klen;

	out[0] = '\0';
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	klen = strlen(key);
	while (fgets(line, sizeof line, fp) != NULL) {
		char *nl = strchr(line, '\n');

		if (nl != NULL)
			*nl = '\0';
		if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
			snprintf(out, outsz, "%s", line + klen + 1);
			fclose(fp);
			return 0;
		}
	}
	fclose(fp);
	return -1;
}

static int status_playing(const char *path)
{
	char val[16];

	if (read_kv_file(path, "playing", val, sizeof val) != 0)
		return 0;
	return strcmp(val, "1") == 0;
}

static int conf_enabled(void)
{
	char val[16];

	if (read_kv_file(g_cfg.conf_path, "enabled", val, sizeof val) != 0)
		return 0;
	return strcmp(val, "1") == 0;
}

static void copy_trunc(char *dst, size_t dstsz, const char *src)
{
	size_t n;

	if (dstsz == 0)
		return;
	n = strlen(src);
	if (n >= dstsz)
		n = dstsz - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void load_name(void)
{
	char val[CAST_NAME_MAX + 8];

	copy_trunc(g_name, sizeof g_name, "Project Phoenix");
	if (read_kv_file(g_cfg.conf_path, "name", val, sizeof val) == 0 &&
	    val[0] != '\0')
		copy_trunc(g_name, sizeof g_name, val);
}

static int load_order(char *order, size_t ordersz)
{
	if (read_kv_file(g_cfg.priority_path, "order", order, ordersz) == 0 &&
	    order[0] != '\0')
		return 0;
	if (read_kv_file("/etc/priority.conf", "order", order, ordersz) == 0 &&
	    order[0] != '\0')
		return 0;
	snprintf(order, ordersz, "sendspin,airplay,cast,sonos,linein");
	return 0;
}

static int load_sink(char *sink, size_t sinksz)
{
	pcm_out_sink(sink, sinksz);
	pcm_out_resolve(sink, sinksz);
	return 0;
}

static int zp100d_status(char *json, size_t jsonsz)
{
	int fd;
	struct sockaddr_un sa;
	ssize_t n;
	const char *req = "status\n";

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	copy_trunc(sa.sun_path, sizeof sa.sun_path, g_cfg.zp_sock);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		close(fd);
		return -1;
	}
	if (write(fd, req, strlen(req)) < 0) {
		close(fd);
		return -1;
	}
	n = read(fd, json, jsonsz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	json[n] = '\0';
	return 0;
}

static int json_true(const char *json, const char *key)
{
	char pat[64];

	snprintf(pat, sizeof pat, "\"%s\":true", key);
	return strstr(json, pat) != NULL;
}

static int json_str_eq(const char *json, const char *key, const char *want)
{
	char pat[80];
	const char *p;

	snprintf(pat, sizeof pat, "\"%s\":\"", key);
	p = strstr(json, pat);
	if (p == NULL)
		return 0;
	p += strlen(pat);
	return strncmp(p, want, strlen(want)) == 0 && p[strlen(want)] == '"';
}

static int zp_linein_active(void)
{
	char json[1024];

	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_true(json, "linein_connected") &&
	       json_str_eq(json, "input", "linein");
}

static int zp_sendspin_active(void)
{
	char json[1024];

	if (g_amp)
		return 0;
	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_true(json, "playing") &&
	       json_str_eq(json, "input_playing", "sendspin");
}

static void consider_owner(const char *order, const char *name, int active,
			   int *best, const char **pick)
{
	int rank;

	if (!active)
		return;
	rank = priority_rank(order, name);
	if (rank >= 0 && rank < *best) {
		*best = rank;
		*pick = name;
	}
}

static void current_owner(char *owner, size_t ownersz)
{
	char order[CAST_ORDER_MAX];
	int best = 99;
	const char *pick = "";

	owner[0] = '\0';
	load_order(order, sizeof order);
	consider_owner(order, "linein", zp_linein_active(), &best, &pick);
	consider_owner(order, "cast", g_amp, &best, &pick);
	consider_owner(order, "sendspin", zp_sendspin_active(), &best, &pick);
	consider_owner(order, "airplay", status_playing(g_cfg.airplay_status),
		       &best, &pick);
	consider_owner(order, "sonos", status_playing(g_cfg.sonos_status),
		       &best, &pick);
	if (pick[0] != '\0')
		snprintf(owner, ownersz, "%s", pick);
	else if (g_amp)
		snprintf(owner, ownersz, "cast");
}

static int cast_may_take(void)
{
	char order[CAST_ORDER_MAX];
	char owner[16];

	load_order(order, sizeof order);
	current_owner(owner, sizeof owner);
	if (strcmp(owner, "cast") == 0)
		return 1;
	return priority_may_take(order, owner, "cast");
}

static void zp100d_cmd(const char *cmd)
{
	int fd;
	struct sockaddr_un sa;
	char req[64];

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	copy_trunc(sa.sun_path, sizeof sa.sun_path, g_cfg.zp_sock);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
		ssize_t n;

		snprintf(req, sizeof req, "%s\n", cmd);
		n = write(fd, req, strlen(req));
		if (n > 0)
			n = read(fd, req, sizeof req);
		(void)n;
	}
	close(fd);
}

static int sink_is_null(void)
{
	char sink[CAST_PATH_MAX];

	load_sink(sink, sizeof sink);
	return strcmp(sink, "null") == 0;
}

static void save_amp_state(void)
{
	char json[1024];

	g_saved_mute = 0;
	g_saved_input[0] = '\0';
	if (zp100d_status(json, sizeof json) != 0)
		return;
	g_saved_mute = json_true(json, "mute") ? 1 : 0;
	if (json_str_eq(json, "input", "linein"))
		copy_trunc(g_saved_input, sizeof g_saved_input, "linein");
	else
		copy_trunc(g_saved_input, sizeof g_saved_input, "sendspin");
}

static void apply_cast_output_policy(void)
{
	if (g_playing && !sink_is_null()) {
		zp100d_cmd("set_mute 0");
		return;
	}
	/* Shared mute silences SendSpin while Cast holds the amp and is
	 * paused, or while Cast is playing to the null sink. */
	zp100d_cmd("set_mute 1");
}

static void take_amp(void)
{
	char owner[16];

	if (!g_amp)
		save_amp_state();
	current_owner(owner, sizeof owner);
	if (strcmp(owner, "sendspin") == 0)
		zp100d_cmd("audio_active 0");
	if (g_playing && !sink_is_null())
		zp100d_cmd("set_input sendspin");
	apply_cast_output_policy();
	zp100d_cmd("audio_active 1");
	g_amp = 1;
}

static void hold_amp(void)
{
	if (!g_amp)
		return;
	apply_cast_output_policy();
	zp100d_cmd("audio_active 1");
}

static void release_amp(void)
{
	if (g_amp) {
		zp100d_cmd("audio_active 0");
		if (g_saved_input[0] != '\0') {
			char cmd[32];

			snprintf(cmd, sizeof cmd, "set_input %s", g_saved_input);
			zp100d_cmd(cmd);
		}
		if (g_saved_mute >= 0)
			zp100d_cmd(g_saved_mute ? "set_mute 1" : "set_mute 0");
	}
	g_amp = 0;
	g_saved_mute = -1;
	g_saved_input[0] = '\0';
	g_playing = 0;
	for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
		g_sess[i].playing = 0;
		g_sess[i].paused = 0;
	}
	write_status();
}

static int persist_id(void)
{
	FILE *fp;
	unsigned char rnd[16];
	size_t i;

	if (read_kv_file(g_cfg.id_path, "id", g_id, sizeof g_id) == 0 &&
	    g_id[0] != '\0')
		return 0;
	fp = fopen("/dev/urandom", "r");
	if (fp == NULL)
		return -1;
	if (fread(rnd, 1, sizeof rnd, fp) != sizeof rnd) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	for (i = 0; i < sizeof rnd; i++)
		snprintf(g_id + i * 2, 3, "%02x", rnd[i]);
	mkdir_p(g_cfg.settings_dir);
	fp = fopen(g_cfg.id_path, "w");
	if (fp == NULL)
		return -1;
	fprintf(fp, "id=%s\n", g_id);
	fclose(fp);
	return 0;
}

static int write_mdns(void)
{
	char body[768];
	char cmd[64];

	if (mkdir_p(g_cfg.mdns_dir) != 0)
		return -1;
	snprintf(body, sizeof body,
		 "name %s\n"
		 "type _googlecast._tcp\n"
		 "port %d\n"
		 "txt fn=%s\n"
		 "txt id=%s\n"
		 "txt md=Project Phoenix\n"
		 "txt ca=4101\n"
		 "txt st=0\n"
		 "txt ve=05\n",
		 g_name, g_cfg.port, g_name, g_id);
	if (write_file(g_cfg.mdns_path, body) != 0)
		return -1;
	snprintf(cmd, sizeof cmd, "killall -HUP mdnsd");
	if (system(cmd) < 0)
		return 0;
	return 0;
}

static void remove_mdns(void)
{
	int rc;

	unlink(g_cfg.mdns_path);
	rc = system("killall -HUP mdnsd");
	(void)rc;
}

static int tls_init_rng(void)
{
	const char *pers = "zp100-cast";

	mbedtls_entropy_init(&g_tls.entropy);
	mbedtls_ctr_drbg_init(&g_tls.ctr);
	return mbedtls_ctr_drbg_seed(&g_tls.ctr, mbedtls_entropy_func,
				     &g_tls.entropy, (const unsigned char *)pers,
				     strlen(pers));
}

static int write_pem_file(const char *path, const unsigned char *pem, mode_t mode)
{
	int fd;
	FILE *fp;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0)
		return -1;
	if (fchmod(fd, mode) != 0) {
		close(fd);
		return -1;
	}
	fp = fdopen(fd, "w");
	if (fp == NULL) {
		close(fd);
		return -1;
	}
	if (fputs((const char *)pem, fp) < 0) {
		fclose(fp);
		return -1;
	}
	return fclose(fp) == 0 ? 0 : -1;
}

static int generate_cert(void)
{
	mbedtls_pk_context pk;
	mbedtls_x509write_cert crt;
	unsigned char pem[4096];
	unsigned char serial[8];
	int rc = -1;

	mbedtls_pk_init(&pk);
	mbedtls_x509write_crt_init(&crt);
	if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0)
		goto out;
	if (mbedtls_rsa_gen_key(mbedtls_pk_rsa(pk), mbedtls_ctr_drbg_random,
				&g_tls.ctr, 2048, 65537) != 0)
		goto out;
	if (mbedtls_ctr_drbg_random(&g_tls.ctr, serial, sizeof serial) != 0)
		goto out;
	serial[0] &= 0x7f;
	mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
	mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
	mbedtls_x509write_crt_set_subject_key(&crt, &pk);
	mbedtls_x509write_crt_set_issuer_key(&crt, &pk);
	if (mbedtls_x509write_crt_set_subject_name(&crt, "CN=Project Phoenix") != 0)
		goto out;
	if (mbedtls_x509write_crt_set_issuer_name(&crt, "CN=Project Phoenix") != 0)
		goto out;
	if (mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof serial) != 0)
		goto out;
	if (mbedtls_x509write_crt_set_validity(&crt, "20260101000000",
					       "20360101000000") != 0)
		goto out;
	if (mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1) != 0)
		goto out;
	memset(pem, 0, sizeof pem);
	if (mbedtls_pk_write_key_pem(&pk, pem, sizeof pem) != 0)
		goto out;
	mkdir_p(g_cfg.settings_dir);
	if (write_pem_file(g_cfg.key_path, pem, 0600) != 0)
		goto out;
	memset(pem, 0, sizeof pem);
	if (mbedtls_x509write_crt_pem(&crt, pem, sizeof pem,
				      mbedtls_ctr_drbg_random, &g_tls.ctr) != 0)
		goto out;
	if (write_pem_file(g_cfg.cert_path, pem, 0644) != 0)
		goto out;
	rc = 0;
out:
	mbedtls_x509write_crt_free(&crt);
	mbedtls_pk_free(&pk);
	return rc;
}

static int ensure_certs(void)
{
	struct stat stc;
	struct stat stk;

	if (stat(g_cfg.cert_path, &stc) == 0 && stat(g_cfg.key_path, &stk) == 0) {
		(void)chmod(g_cfg.key_path, 0600);
		return 0;
	}
	return generate_cert();
}

static mbedtls_ssl_ticket_context g_ticket;

static int tls_setup(void)
{
	mbedtls_x509_crt_init(&g_tls.cert);
	mbedtls_pk_init(&g_tls.key);
	mbedtls_ssl_config_init(&g_tls.conf);
	if (mbedtls_x509_crt_parse_file(&g_tls.cert, g_cfg.cert_path) != 0)
		return -1;
	if (mbedtls_pk_parse_keyfile(&g_tls.key, g_cfg.key_path, NULL,
				     mbedtls_ctr_drbg_random, &g_tls.ctr) != 0)
		return -1;
	if (mbedtls_ssl_config_defaults(&g_tls.conf, MBEDTLS_SSL_IS_SERVER,
					MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT) != 0)
		return -1;
	mbedtls_ssl_conf_rng(&g_tls.conf, mbedtls_ctr_drbg_random, &g_tls.ctr);
	mbedtls_ssl_conf_authmode(&g_tls.conf, MBEDTLS_SSL_VERIFY_NONE);
	if (mbedtls_ssl_conf_own_cert(&g_tls.conf, &g_tls.cert, &g_tls.key) != 0)
		return -1;
	/* A full handshake costs one 2048-bit RSA operation, ~2 s on the SH-4.
	 * Session tickets let a reconnecting sender resume without it. */
	mbedtls_ssl_ticket_init(&g_ticket);
	if (mbedtls_ssl_ticket_setup(&g_ticket, mbedtls_ctr_drbg_random, &g_tls.ctr,
				     MBEDTLS_CIPHER_AES_256_GCM, 86400) == 0)
		mbedtls_ssl_conf_session_tickets_cb(&g_tls.conf, mbedtls_ssl_ticket_write,
						    mbedtls_ssl_ticket_parse, &g_ticket);
	return 0;
}

static int ssl_wait(int fd, int want_write)
{
	struct pollfd pfd;

	pfd.fd = fd;
	pfd.events = want_write ? POLLOUT : POLLIN;
	pfd.revents = 0;
	return poll(&pfd, 1, 5000);
}

static int ssl_send_all(struct session *s, const unsigned char *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		int rc = mbedtls_ssl_write(&s->ssl, buf + off, n - off);

		if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
			if (ssl_wait(s->fd, 0) <= 0)
				return -1;
			continue;
		}
		if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
			if (ssl_wait(s->fd, 1) <= 0)
				return -1;
			continue;
		}
		if (rc <= 0)
			return -1;
		off += (size_t)rc;
	}
	return 0;
}

static int ssl_recv_all(struct session *s, unsigned char *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		int rc = mbedtls_ssl_read(&s->ssl, buf + off, n - off);

		if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
			if (ssl_wait(s->fd, 0) <= 0)
				return -1;
			continue;
		}
		if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
			if (ssl_wait(s->fd, 1) <= 0)
				return -1;
			continue;
		}
		if (rc <= 0)
			return -1;
		off += (size_t)rc;
	}
	return 0;
}

static int send_cast(struct session *s, const char *dest, const char *ns,
		     int payload_type, const char *utf8, const uint8_t *bin,
		     size_t bin_len)
{
	struct cast_msg msg;
	uint8_t body[CAST_FRAME_MAX];
	uint8_t frame[CAST_FRAME_MAX + 4];
	size_t n = 0;
	uint32_t be;

	memset(&msg, 0, sizeof msg);
	snprintf(msg.source_id, sizeof msg.source_id, "receiver-0");
	snprintf(msg.destination_id, sizeof msg.destination_id, "%s",
		 dest != NULL && dest[0] != '\0' ? dest : "sender-0");
	snprintf(msg.namespace, sizeof msg.namespace, "%s", ns);
	msg.payload_type = payload_type;
	if (payload_type == 1) {
		if (bin_len > sizeof msg.payload_bin)
			return -1;
		if (bin_len > 0)
			memcpy(msg.payload_bin, bin, bin_len);
		msg.payload_bin_len = bin_len;
	} else if (utf8 != NULL) {
		snprintf(msg.payload_utf8, sizeof msg.payload_utf8, "%s", utf8);
	}
	if (cast_msg_encode(&msg, body, sizeof body, &n) != 0)
		return -1;
	be = htonl((uint32_t)n);
	memcpy(frame, &be, 4);
	memcpy(frame + 4, body, n);
	if (payload_type == 1)
		dbg("tx[%d] %s -> %s: <binary %u bytes>", (int)(s - g_sess), ns,
		    msg.destination_id, (unsigned)bin_len);
	else
		dbg("tx[%d] %s -> %s: %.300s", (int)(s - g_sess), ns, msg.destination_id,
		    msg.payload_utf8);
	if (ssl_send_all(s, frame, n + 4) != 0) {
		dbg("tx failed on %s", ns);
		return -1;
	}
	return 0;
}

static int json_get_type(const char *json, char *out, size_t outsz)
{
	const char *p = strstr(json, "\"type\"");
	const char *q;
	size_t n;

	out[0] = '\0';
	if (p == NULL)
		return -1;
	p = strchr(p + 6, ':');
	if (p == NULL)
		return -1;
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p != '"')
		return -1;
	p++;
	q = strchr(p, '"');
	if (q == NULL)
		return -1;
	n = (size_t)(q - p);
	if (n >= outsz)
		n = outsz - 1;
	memcpy(out, p, n);
	out[n] = '\0';
	return 0;
}

static int json_get_int(const char *json, const char *key, int *out)
{
	char pat[48];
	const char *p;

	snprintf(pat, sizeof pat, "\"%s\"", key);
	p = strstr(json, pat);
	if (p == NULL)
		return -1;
	p = strchr(p + strlen(pat), ':');
	if (p == NULL)
		return -1;
	*out = atoi(p + 1);
	return 0;
}

static int json_get_str(const char *json, const char *key, char *out, size_t outsz)
{
	char pat[48];
	const char *p;
	const char *q;
	size_t n;

	out[0] = '\0';
	snprintf(pat, sizeof pat, "\"%s\"", key);
	p = strstr(json, pat);
	if (p == NULL)
		return -1;
	p = strchr(p + strlen(pat), ':');
	if (p == NULL)
		return -1;
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p != '"')
		return -1;
	p++;
	q = p;
	while (*q != '\0' && *q != '"') {
		if (*q == '\\' && q[1] != '\0')
			q += 2;
		else
			q++;
	}
	if (*q != '"')
		return -1;
	n = (size_t)(q - p);
	if (n >= outsz)
		n = outsz - 1;
	memcpy(out, p, n);
	out[n] = '\0';
	return 0;
}

static int json_get_bool(const char *json, const char *key, int def)
{
	char pat[48];
	const char *p;

	snprintf(pat, sizeof pat, "\"%s\"", key);
	p = strstr(json, pat);
	if (p == NULL)
		return def;
	p = strchr(p + strlen(pat), ':');
	if (p == NULL)
		return def;
	p++;
	while (*p == ' ')
		p++;
	if (strncmp(p, "true", 4) == 0)
		return 1;
	if (strncmp(p, "false", 5) == 0)
		return 0;
	return def;
}

static int pb_get_varint(const uint8_t *buf, size_t n, size_t *pos, uint32_t *out)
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

static int pb_put_varint(uint8_t *buf, size_t cap, size_t *pos, uint32_t v)
{
	while (v >= 0x80) {
		if (*pos >= cap)
			return -1;
		buf[(*pos)++] = (uint8_t)((v & 0x7f) | 0x80);
		v >>= 7;
	}
	if (*pos >= cap)
		return -1;
	buf[(*pos)++] = (uint8_t)v;
	return 0;
}

static int pb_put_bytes(uint8_t *buf, size_t cap, size_t *pos, uint32_t field,
			const uint8_t *data, size_t len)
{
	if (pb_put_varint(buf, cap, pos, (field << 3) | 2) != 0)
		return -1;
	if (pb_put_varint(buf, cap, pos, (uint32_t)len) != 0)
		return -1;
	if (len > cap - *pos)
		return -1;
	memcpy(buf + *pos, data, len);
	*pos += len;
	return 0;
}

static int pb_skip(const uint8_t *buf, size_t n, size_t *pos, uint32_t wire)
{
	uint32_t len;

	if (wire == 0)
		return pb_get_varint(buf, n, pos, &len);
	if (wire == 2) {
		if (pb_get_varint(buf, n, pos, &len) != 0)
			return -1;
		if (len > n - *pos)
			return -1;
		*pos += len;
		return 0;
	}
	if (wire == 1) {
		if (8 > n - *pos)
			return -1;
		*pos += 8;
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

static void parse_challenge(const uint8_t *buf, size_t n, uint8_t *nonce,
			    size_t *nonce_len, int *hash_alg)
{
	size_t pos = 0;

	*nonce_len = 0;
	*hash_alg = 0;
	while (pos < n) {
		uint32_t tag;
		uint32_t field;
		uint32_t wire;
		uint32_t len;
		uint32_t v;

		if (pb_get_varint(buf, n, &pos, &tag) != 0)
			return;
		field = tag >> 3;
		wire = tag & 7;
		if (field == 2 && wire == 2) {
			if (pb_get_varint(buf, n, &pos, &len) != 0)
				return;
			if (len > n - pos)
				return;
			if (len > 64)
				len = 64;
			memcpy(nonce, buf + pos, len);
			*nonce_len = len;
			pos += len;
			continue;
		}
		if (field == 3 && wire == 0) {
			if (pb_get_varint(buf, n, &pos, &v) != 0)
				return;
			*hash_alg = (int)v;
			continue;
		}
		if (pb_skip(buf, n, &pos, wire) != 0)
			return;
	}
}

static int sign_tls_cert(const uint8_t *nonce, size_t nonce_len, int hash_alg,
			 uint8_t *sig, size_t *sig_len)
{
	uint8_t hash[32];
	size_t hash_len;
	mbedtls_md_type_t md;
	const uint8_t *cert = g_tls.cert.raw.p;
	size_t cert_len = g_tls.cert.raw.len;
	uint8_t *blob;
	size_t blob_len;
	int rc;

	if (cert == NULL || cert_len == 0)
		return -1;
	blob_len = cert_len + nonce_len;
	blob = malloc(blob_len);
	if (blob == NULL)
		return -1;
	memcpy(blob, cert, cert_len);
	if (nonce_len > 0)
		memcpy(blob + cert_len, nonce, nonce_len);
	if (hash_alg == 1) {
		mbedtls_sha256(blob, blob_len, hash, 0);
		hash_len = 32;
		md = MBEDTLS_MD_SHA256;
	} else {
		mbedtls_sha1(blob, blob_len, hash);
		hash_len = 20;
		md = MBEDTLS_MD_SHA1;
	}
	free(blob);
	rc = mbedtls_pk_sign(&g_tls.key, md, hash, hash_len, sig, 256, sig_len,
			     mbedtls_ctr_drbg_random, &g_tls.ctr);
	return rc == 0 ? 0 : -1;
}

static int reply_deviceauth(struct session *s, const struct cast_msg *in)
{
	const uint8_t *p = in->payload_bin;
	size_t n = in->payload_bin_len;
	size_t pos = 0;
	uint8_t nonce[64];
	size_t nonce_len = 0;
	int hash_alg = 0;
	uint8_t sig[256];
	size_t sig_len = 0;
	uint8_t resp[CAST_MSG_PAYLOAD_MAX];
	uint8_t wrap[CAST_MSG_PAYLOAD_MAX];
	size_t rpos = 0;
	size_t wpos = 0;

	while (pos < n) {
		uint32_t tag;
		uint32_t field;
		uint32_t wire;
		uint32_t len;

		if (pb_get_varint(p, n, &pos, &tag) != 0)
			break;
		field = tag >> 3;
		wire = tag & 7;
		if (field == 1 && wire == 2) {
			if (pb_get_varint(p, n, &pos, &len) != 0)
				break;
			if (len > n - pos)
				break;
			parse_challenge(p + pos, len, nonce, &nonce_len, &hash_alg);
			pos += len;
			continue;
		}
		if (pb_skip(p, n, &pos, wire) != 0)
			break;
	}

	if (g_tls.cert.raw.p == NULL ||
	    g_tls.cert.raw.len > CAST_MSG_PAYLOAD_MAX - 400)
		return -1;
	if (sign_tls_cert(nonce, nonce_len, hash_alg, sig, &sig_len) != 0)
		return -1;
	if (pb_put_bytes(resp, sizeof resp, &rpos, 1, sig, sig_len) != 0)
		return -1;
	if (pb_put_bytes(resp, sizeof resp, &rpos, 2, g_tls.cert.raw.p,
			 g_tls.cert.raw.len) != 0)
		return -1;
	if (nonce_len > 0 &&
	    pb_put_bytes(resp, sizeof resp, &rpos, 5, nonce, nonce_len) != 0)
		return -1;
	if (pb_put_varint(resp, sizeof resp, &rpos, (6u << 3) | 0) != 0)
		return -1;
	if (pb_put_varint(resp, sizeof resp, &rpos, hash_alg == 1 ? 1u : 0u) != 0)
		return -1;
	if (pb_put_bytes(wrap, sizeof wrap, &wpos, 2, resp, rpos) != 0)
		return -1;
	return send_cast(s, in->source_id, NS_DEVICEAUTH, 1, NULL, wrap, wpos);
}

static void make_ids(struct session *s)
{
	snprintf(s->session_id, sizeof s->session_id, "phoenix-%ld",
		 (long)time(NULL));
	snprintf(s->transport_id, sizeof s->transport_id, "web-0");
}

static int send_receiver_status(struct session *s, int request_id)
{
	char json[CAST_MSG_PAYLOAD_MAX];
	const char *apps;

	if (s->launched) {
		snprintf(json, sizeof json,
			 "{\"type\":\"RECEIVER_STATUS\",\"requestId\":%d,"
			 "\"status\":{\"applications\":[{"
			 "\"appId\":\"%s\",\"displayName\":\"%s\","
			 "\"sessionId\":\"%s\",\"transportId\":\"%s\","
			 "\"statusText\":\"Ready To Cast\","
			 "\"namespaces\":["
			 "{\"name\":\"%s\"},{\"name\":\"%s\"},{\"name\":\"%s\"}"
			 "]}],"
			 "\"volume\":{\"level\":%.3f,\"muted\":%s}}}",
			 request_id, s->app_id[0] ? s->app_id : APP_ID_DMR,
			 strcmp(s->app_id[0] ? s->app_id : APP_ID_DMR, APP_ID_DMR) == 0 ?
				 "Default Media Receiver" : "Project Phoenix",
			 s->session_id, s->transport_id,
			 NS_MEDIA, NS_HEARTBEAT, NS_RECEIVER, s->volume,
			 s->muted ? "true" : "false");
	} else {
		apps = "";
		(void)apps;
		snprintf(json, sizeof json,
			 "{\"type\":\"RECEIVER_STATUS\",\"requestId\":%d,"
			 "\"status\":{\"volume\":{\"level\":%.3f,\"muted\":%s}}}",
			 request_id, s->volume, s->muted ? "true" : "false");
	}
	return send_cast(s, s->sender_id, NS_RECEIVER, 0, json, NULL, 0);
}

static const char *player_state(const struct session *s)
{
	if (s->load_pid > 0)
		return "BUFFERING";
	if (s->paused)
		return "PAUSED";
	if (s->playing)
		return "PLAYING";
	if (s->media_session > 0)
		return "IDLE";
	return "IDLE";
}

static int send_media_status(struct session *s, int request_id)
{
	char json[CAST_MSG_PAYLOAD_MAX];

	if (s->media_session <= 0) {
		snprintf(json, sizeof json,
			 "{\"type\":\"MEDIA_STATUS\",\"requestId\":%d,\"status\":[]}",
			 request_id);
	} else {
		snprintf(json, sizeof json,
			 "{\"type\":\"MEDIA_STATUS\",\"requestId\":%d,\"status\":[{"
			 "\"mediaSessionId\":%d,\"playbackRate\":1,"
			 "\"playerState\":\"%s\",\"currentTime\":0,"
			 "\"supportedMediaCommands\":15,"
			 "\"volume\":{\"level\":%.3f,\"muted\":%s},"
			 "\"media\":{\"contentId\":\"%s\",\"streamType\":\"BUFFERED\","
			 "\"contentType\":\"%s\"}}]}",
			 request_id, s->media_session, player_state(s), s->volume,
			 s->muted ? "true" : "false", s->content_id,
			 s->content_type[0] ? s->content_type : "audio/wav");
	}
	return send_cast(s, s->sender_id, NS_MEDIA, 0, json, NULL, 0);
}

static int send_load_failed(struct session *s, int request_id)
{
	char json[128];

	snprintf(json, sizeof json,
		 "{\"type\":\"LOAD_FAILED\",\"requestId\":%d}", request_id);
	return send_cast(s, s->sender_id, NS_MEDIA, 0, json, NULL, 0);
}

static int url_ok(const char *url)
{
	if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
		return 0;
	if (strpbrk(url, " \t\r\n'\"\\") != NULL)
		return 0;
	return 1;
}

static int media_too_big(const char *path)
{
	struct stat st;

	if (stat(path, &st) != 0)
		return 1;
	return st.st_size > CAST_MEDIA_MAX;
}

static int parse_pcm_media(FILE *in, uint32_t *rate, uint16_t *channels,
			   uint16_t *bits, long *data_off, long *data_len)
{
	unsigned char hdr[12];
	unsigned char ch[8];
	unsigned char fmt[16];
	int have_fmt = 0;
	long off;

	*rate = 44100;
	*channels = 2;
	*bits = 16;
	if (fseek(in, 0, SEEK_END) != 0)
		return -1;
	*data_len = ftell(in);
	*data_off = 0;
	if (*data_len < 0)
		return -1;
	rewind(in);
	if (fread(hdr, 1, sizeof hdr, in) != sizeof hdr ||
	    memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
		rewind(in);
		return 0;
	}
	for (;;) {
		uint32_t sz;

		if (fread(ch, 1, 8, in) != 8)
			return -1;
		sz = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) |
		     ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
		off = ftell(in);
		if (off < 0)
			return -1;
		if (memcmp(ch, "fmt ", 4) == 0) {
			if (sz < 16 || fread(fmt, 1, 16, in) != 16)
				return -1;
			*channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
			*rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
				((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
			*bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
			have_fmt = 1;
			if (fseek(in, off + (long)sz, SEEK_SET) != 0)
				return -1;
		} else if (memcmp(ch, "data", 4) == 0) {
			*data_off = off;
			*data_len = (long)sz;
			break;
		} else if (fseek(in, (long)sz, SEEK_CUR) != 0) {
			return -1;
		}
		if ((sz & 1u) != 0 && fseek(in, 1, SEEK_CUR) != 0)
			return -1;
	}
	return have_fmt && *rate > 0 && *channels > 0 && *bits >= 8 ? 0 : -1;
}

#define CAST_PLAY_YIELDED 3

/* A receiver at status_path is playing and ranks above Cast. */
static int receiver_outranks_cast(const char *name, const char *status_path)
{
	char order[CAST_ORDER_MAX];
	int other_rank;
	int cast_rank;

	if (!status_playing(status_path))
		return 0;
	load_order(order, sizeof order);
	other_rank = priority_rank(order, name);
	cast_rank = priority_rank(order, "cast");
	return other_rank >= 0 && cast_rank >= 0 && other_rank < cast_rank;
}

/* AirPlay or Sonos S1 is playing and ranks above Cast in the priority order. */
static int airplay_outranks_cast(void)
{
	return receiver_outranks_cast("airplay", g_cfg.airplay_status) ||
	       receiver_outranks_cast("sonos", g_cfg.sonos_status);
}

static int play_media_to_sink(const char *media, const char *sink)
{
	FILE *in;
	struct pcm_out out;
	unsigned char buf[4096];
	uint32_t rate;
	uint16_t channels;
	uint16_t bits;
	long data_off;
	long data_len;
	long left;
	unsigned bps;
	size_t n;

	if (strcmp(sink, "null") == 0)
		return 0;
	in = fopen(media, "rb");
	if (in == NULL)
		return -1;
	if (parse_pcm_media(in, &rate, &channels, &bits, &data_off, &data_len) !=
	    0) {
		fclose(in);
		return -1;
	}
	if (fseek(in, data_off, SEEK_SET) != 0) {
		fclose(in);
		return -1;
	}
	if (pcm_out_open(&out, sink, 0) != 0) {
		fclose(in);
		return -1;
	}
	bps = rate * (uint32_t)channels * ((uint32_t)bits / 8u);
	if (bps == 0)
		bps = 44100u * 2u * 2u;
	left = data_len;
	while (left > 0) {
		struct timespec ts;
		size_t want = sizeof buf;
		unsigned long ns;

		if ((long)want > left)
			want = (size_t)left;
		n = fread(buf, 1, want, in);
		if (n == 0)
			break;
		if (airplay_outranks_cast()) {
			/* Stop writing the shared sink before AirPlay unmutes. */
			fclose(in);
			pcm_out_flush(&out);
			pcm_out_close(&out);
			return CAST_PLAY_YIELDED;
		}
		if (pcm_out_write(&out, buf, n, rate, channels, bits) != 0) {
			fclose(in);
			pcm_out_close(&out);
			return -1;
		}
		left -= (long)n;
		if (!pcm_out_paced(&out))
			continue; /* the DSP device blocks at its own rate */
		ns = (unsigned long)((n * 1000000000ull) / bps);
		ts.tv_sec = (time_t)(ns / 1000000000ul);
		ts.tv_nsec = (long)(ns % 1000000000ul);
		while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
			;
	}
	fclose(in);
	pcm_out_close(&out);
	return 0;
}

#define CAST_FETCH_HDR_MAX 8192
#define CAST_FETCH_REDIR_MAX 5

static int parse_http_url(const char *url, int *https, char *host, size_t hostsz,
			  char *port, size_t portsz, char *path, size_t pathsz)
{
	const char *p;
	const char *host_start;
	const char *host_end;
	const char *path_start;
	const char *colon;
	size_t n;

	*https = 0;
	if (strncmp(url, "https://", 8) == 0) {
		*https = 1;
		p = url + 8;
		snprintf(port, portsz, "443");
	} else if (strncmp(url, "http://", 7) == 0) {
		p = url + 7;
		snprintf(port, portsz, "80");
	} else {
		return -1;
	}
	if (*p == '\0' || *p == '/')
		return -1;
	host_start = p;
	path_start = strchr(p, '/');
	host_end = path_start != NULL ? path_start : p + strlen(p);
	{
		const char *at = memchr(host_start, '@', (size_t)(host_end - host_start));

		if (at != NULL)
			host_start = at + 1;
	}
	if (host_start >= host_end)
		return -1;
	if (*host_start == '[') {
		const char *rb = memchr(host_start, ']', (size_t)(host_end - host_start));

		if (rb == NULL || rb == host_start + 1)
			return -1;
		n = (size_t)(rb - host_start - 1);
		if (n >= hostsz)
			return -1;
		memcpy(host, host_start + 1, n);
		host[n] = '\0';
		if (rb + 1 < host_end) {
			if (rb[1] != ':')
				return -1;
			n = (size_t)(host_end - (rb + 2));
			if (n == 0 || n >= portsz)
				return -1;
			memcpy(port, rb + 2, n);
			port[n] = '\0';
		}
	} else {
		colon = memchr(host_start, ':', (size_t)(host_end - host_start));
		n = (size_t)((colon != NULL ? colon : host_end) - host_start);
		if (n == 0 || n >= hostsz)
			return -1;
		memcpy(host, host_start, n);
		host[n] = '\0';
		if (colon != NULL) {
			n = (size_t)(host_end - colon - 1);
			if (n == 0 || n >= portsz)
				return -1;
			memcpy(port, colon + 1, n);
			port[n] = '\0';
		}
	}
	if (path_start != NULL)
		copy_trunc(path, pathsz, path_start);
	else
		copy_trunc(path, pathsz, "/");
	return host[0] != '\0' ? 0 : -1;
}

static int hdr_value(const char *hdrs, const char *name, char *out, size_t outsz)
{
	size_t nlen = strlen(name);
	const char *p = hdrs;

	out[0] = '\0';
	while (*p != '\0') {
		const char *line = p;
		const char *nl = strstr(p, "\r\n");
		size_t linelen;

		if (nl == NULL)
			nl = p + strlen(p);
		linelen = (size_t)(nl - line);
		if (linelen > nlen && line[nlen] == ':' &&
		    strncasecmp(line, name, nlen) == 0) {
			const char *v = line + nlen + 1;

			while (*v == ' ' || *v == '\t')
				v++;
			copy_trunc(out, outsz, v);
			{
				char *end = strstr(out, "\r\n");

				if (end != NULL)
					*end = '\0';
			}
			return 0;
		}
		if (*nl == '\0')
			break;
		p = nl + 2;
	}
	return -1;
}

static int resolve_redirect(const char *base, const char *loc, char *out,
			    size_t outsz)
{
	int https;
	char host[256];
	char port[16];
	char path[CAST_URL_MAX];

	if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
		copy_trunc(out, outsz, loc);
		return url_ok(out) ? 0 : -1;
	}
	if (parse_http_url(base, &https, host, sizeof host, port, sizeof port, path,
			   sizeof path) != 0)
		return -1;
	if (loc[0] == '/') {
		if (snprintf(out, outsz, "%s://%s:%s%s", https ? "https" : "http",
			     host, port, loc) >= (int)outsz)
			return -1;
		return url_ok(out) ? 0 : -1;
	}
	return -1;
}

static int tls_read_some(mbedtls_ssl_context *ssl, unsigned char *buf, size_t n)
{
	for (;;) {
		int rc = mbedtls_ssl_read(ssl, buf, n);

		if (rc == MBEDTLS_ERR_SSL_WANT_READ ||
		    rc == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == 0)
			return 0;
		return rc;
	}
}

static int tls_write_all(mbedtls_ssl_context *ssl, const unsigned char *buf,
			 size_t n)
{
	size_t off = 0;

	while (off < n) {
		int rc = mbedtls_ssl_write(ssl, buf + off, n - off);

		if (rc == MBEDTLS_ERR_SSL_WANT_READ ||
		    rc == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (rc <= 0)
			return -1;
		off += (size_t)rc;
	}
	return 0;
}

static int write_plain_body(FILE *fp, const unsigned char *buf, size_t n,
			    long *left, long *wrote)
{
	if (*left >= 0) {
		if ((long)n > *left)
			n = (size_t)*left;
		*left -= (long)n;
	}
	if (n == 0)
		return 0;
	if (*wrote + (long)n > CAST_MEDIA_MAX)
		return -1;
	if (fwrite(buf, 1, n, fp) != n)
		return -1;
	*wrote += (long)n;
	return 0;
}

static int fetch_https_once(const char *url, char *redir, size_t redirsz)
{
	int https = 0;
	char host[256];
	char port[16];
	char path[CAST_URL_MAX];
	char req[CAST_URL_MAX + 256];
	char hdrs[CAST_FETCH_HDR_MAX];
	char loc[CAST_URL_MAX];
	char clen[32];
	unsigned char buf[4096];
	mbedtls_net_context net;
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	FILE *fp = NULL;
	size_t hdr_len = 0;
	int status = 0;
	int rc = -1;
	int n;
	long left = -1;
	long wrote = 0;
	const char *body;
	size_t body_len;

	redir[0] = '\0';
	if (parse_http_url(url, &https, host, sizeof host, port, sizeof port, path,
			   sizeof path) != 0 ||
	    !https)
		return -1;

	mbedtls_net_init(&net);
	mbedtls_ssl_init(&ssl);
	mbedtls_ssl_config_init(&conf);
	if (mbedtls_ctr_drbg_seed(&g_tls.ctr, mbedtls_entropy_func, &g_tls.entropy,
				  (const unsigned char *)"zp100-cast-get",
				  14) != 0)
		goto out;
	if (mbedtls_net_connect(&net, host, port, MBEDTLS_NET_PROTO_TCP) != 0)
		goto out;
	if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
					MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT) != 0)
		goto out;
	mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &g_tls.ctr);
	mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
	if (mbedtls_ssl_setup(&ssl, &conf) != 0)
		goto out;
	if (mbedtls_ssl_set_hostname(&ssl, host) != 0)
		goto out;
	mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, mbedtls_net_recv, NULL);
	for (;;) {
		n = mbedtls_ssl_handshake(&ssl);
		if (n == 0)
			break;
		if (n != MBEDTLS_ERR_SSL_WANT_READ &&
		    n != MBEDTLS_ERR_SSL_WANT_WRITE)
			goto out;
	}
	{
		char hosthdr[280];

		if (strchr(host, ':') != NULL)
			snprintf(hosthdr, sizeof hosthdr, "[%s]:%s", host, port);
		else if (strcmp(port, "443") != 0)
			snprintf(hosthdr, sizeof hosthdr, "%s:%s", host, port);
		else
			snprintf(hosthdr, sizeof hosthdr, "%s", host);
		if (snprintf(req, sizeof req,
			     "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n"
			     "User-Agent: zp100-cast\r\n\r\n",
			     path, hosthdr) >= (int)sizeof req)
			goto out;
	}
	if (tls_write_all(&ssl, (const unsigned char *)req, strlen(req)) != 0)
		goto out;

	hdrs[0] = '\0';
	while (hdr_len + 1 < sizeof hdrs) {
		n = tls_read_some(&ssl, (unsigned char *)hdrs + hdr_len,
				  sizeof hdrs - 1 - hdr_len);
		if (n <= 0)
			goto out;
		hdr_len += (size_t)n;
		hdrs[hdr_len] = '\0';
		if (strstr(hdrs, "\r\n\r\n") != NULL)
			break;
	}
	body = strstr(hdrs, "\r\n\r\n");
	if (body == NULL)
		goto out;
	body += 4;
	body_len = hdr_len - (size_t)(body - hdrs);
	if (sscanf(hdrs, "HTTP/%*s %d", &status) != 1)
		goto out;
	if (status == 301 || status == 302 || status == 303 || status == 307 ||
	    status == 308) {
		if (hdr_value(hdrs, "Location", loc, sizeof loc) != 0)
			goto out;
		if (resolve_redirect(url, loc, redir, redirsz) != 0)
			goto out;
		rc = 1;
		goto out;
	}
	if (status < 200 || status > 299)
		goto out;
	if (hdr_value(hdrs, "Content-Length", clen, sizeof clen) == 0) {
		left = strtol(clen, NULL, 10);
		if (left > CAST_MEDIA_MAX)
			goto out;
	}
	fp = fopen(g_cfg.media_path, "wb");
	if (fp == NULL)
		goto out;
	if (write_plain_body(fp, (const unsigned char *)body, body_len, &left,
			     &wrote) != 0)
		goto out;
	while (left != 0) {
		n = tls_read_some(&ssl, buf, sizeof buf);
		if (n < 0)
			goto out;
		if (n == 0)
			break;
		if (write_plain_body(fp, buf, (size_t)n, &left, &wrote) != 0)
			goto out;
	}
	if (left > 0)
		goto out;
	rc = 0;
out:
	if (fp != NULL)
		fclose(fp);
	mbedtls_ssl_free(&ssl);
	mbedtls_ssl_config_free(&conf);
	mbedtls_net_free(&net);
	if (rc < 0)
		unlink(g_cfg.media_path);
	return rc;
}

static int wget_fetch(const char *url)
{
	pid_t pid;
	int st;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		struct rlimit rl;

		rl.rlim_cur = CAST_MEDIA_MAX;
		rl.rlim_max = CAST_MEDIA_MAX;
		(void)setrlimit(RLIMIT_FSIZE, &rl);
		execl("/usr/bin/wget", "wget", "-q", "-O", g_cfg.media_path, url,
		      (char *)NULL);
		execl("/bin/wget", "wget", "-q", "-O", g_cfg.media_path, url,
		      (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
		return -1;
	if (media_too_big(g_cfg.media_path)) {
		unlink(g_cfg.media_path);
		return -1;
	}
	return 0;
}

static int fetch_https(const char *url)
{
	char cur[CAST_URL_MAX];
	char next[CAST_URL_MAX];
	int hop;

	copy_trunc(cur, sizeof cur, url);
	for (hop = 0; hop < CAST_FETCH_REDIR_MAX; hop++) {
		int rc;

		if (strncmp(cur, "http://", 7) == 0)
			return wget_fetch(cur);
		rc = fetch_https_once(cur, next, sizeof next);
		if (rc == 0) {
			if (media_too_big(g_cfg.media_path)) {
				unlink(g_cfg.media_path);
				return -1;
			}
			return 0;
		}
		if (rc != 1)
			return -1;
		copy_trunc(cur, sizeof cur, next);
	}
	return -1;
}

static int https_fetch_exec(const char *url)
{
	pid_t pid;
	int st;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		execl("/proc/self/exe", "zp100-cast", "--fetch", url,
		      (char *)NULL);
		execl("/usr/bin/zp100-cast", "zp100-cast", "--fetch", url,
		      (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
		return -1;
	return 0;
}

static void child_load(const char *url)
{
	if (strncmp(url, "https://", 8) == 0) {
		if (https_fetch_exec(url) != 0)
			_exit(1);
	} else if (wget_fetch(url) != 0) {
		_exit(1);
	}
	if (media_too_big(g_cfg.media_path)) {
		unlink(g_cfg.media_path);
		_exit(1);
	}
	_exit(0);
}

static void child_play(const char *sink)
{
	int rc = play_media_to_sink(g_cfg.media_path, sink);

	if (rc == CAST_PLAY_YIELDED)
		_exit(CAST_PLAY_YIELDED);
	if (rc != 0)
		_exit(1);
	_exit(0);
}

static int wait_pid_ms(pid_t pid, int timeout_ms)
{
	int waited = 0;

	while (waited <= timeout_ms) {
		pid_t r = waitpid(pid, NULL, WNOHANG);

		if (r == pid || (r < 0 && errno == ECHILD))
			return 0;
		if (poll(NULL, 0, 50) < 0 && errno != EINTR)
			return -1;
		waited += 50;
	}
	return -1;
}

static void kill_load(struct session *s)
{
	pid_t pid = s->load_pid;

	if (pid <= 0)
		return;
	(void)kill(-pid, SIGTERM);
	(void)kill(pid, SIGTERM);
	if (wait_pid_ms(pid, 1000) != 0) {
		(void)kill(-pid, SIGKILL);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
	}
	s->load_pid = 0;
}

static void kill_play(struct session *s)
{
	pid_t pid = s->play_pid;

	if (pid <= 0)
		return;
	(void)kill(-pid, SIGCONT);
	(void)kill(pid, SIGCONT);
	(void)kill(-pid, SIGTERM);
	(void)kill(pid, SIGTERM);
	if (wait_pid_ms(pid, 1000) != 0) {
		(void)kill(-pid, SIGKILL);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
	}
	s->play_pid = 0;
}

static int start_play(struct session *s)
{
	char sink[CAST_PATH_MAX];
	pid_t pid;

	kill_play(s);
	load_sink(sink, sizeof sink);
	if (strcmp(sink, "null") == 0)
		return 0;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		(void)setpgid(0, 0);
		child_play(sink);
	}
	(void)setpgid(pid, pid);
	s->play_pid = pid;
	return 0;
}

static int start_load(struct session *s, const char *url, int autoplay, int req)
{
	pid_t pid;

	kill_load(s);
	kill_play(s);
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		(void)setpgid(0, 0);
		child_load(url);
	}
	(void)setpgid(pid, pid);
	s->load_pid = pid;
	s->load_req = req;
	s->load_autoplay = autoplay;
	return 0;
}

static void stop_media(struct session *s);

static void clear_media(struct session *s)
{
	s->playing = 0;
	s->paused = 0;
	s->media_session = 0;
	s->media_loaded = 0;
	s->content_id[0] = '\0';
	g_playing = 0;
}

static void finish_load_child(struct session *s)
{
	int st;
	pid_t r;

	if (s->load_pid <= 0)
		return;
	r = waitpid(s->load_pid, &st, WNOHANG);
	if (r == 0)
		return;
	s->load_pid = 0;
	if (r < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		set_error("media_fetch_failed");
		clear_media(s);
		release_amp();
		if (s->fd >= 0)
			(void)send_load_failed(s, s->load_req);
		return;
	}
	if (s->load_autoplay && !cast_may_take()) {
		set_error("load_failed");
		clear_media(s);
		release_amp();
		if (s->fd >= 0)
			(void)send_load_failed(s, s->load_req);
		return;
	}
	set_error("");
	s->media_session = s->media_session > 0 ? s->media_session : 1;
	s->media_loaded = 1;
	if (s->load_autoplay) {
		s->playing = 1;
		s->paused = 0;
		g_playing = 1;
		take_amp();
		if (start_play(s) != 0) {
			set_error("media_fetch_failed");
			clear_media(s);
			release_amp();
			if (s->fd >= 0)
				(void)send_load_failed(s, s->load_req);
			return;
		}
	} else {
		s->playing = 0;
		s->paused = 1;
		g_playing = 0;
	}
	write_status();
	if (s->fd >= 0)
		(void)send_media_status(s, s->load_req);
}

/*
 * A higher-priority source (AirPlay) took the amp. Stop output, publish
 * playing=0, and drop ownership without sending zp100d mute/input commands:
 * the new owner manages the amp and must not see an unmute from us.
 */
static void yield_amp(struct session *s)
{
	kill_load(s);
	kill_play(s);
	clear_media(s);
	g_amp = 0;
	g_saved_mute = -1;
	g_saved_input[0] = '\0';
	write_status();
}

static void finish_play_child(struct session *s)
{
	int st;
	pid_t r;

	if (s->play_pid <= 0)
		return;
	r = waitpid(s->play_pid, &st, WNOHANG);
	if (r == 0)
		return;
	s->play_pid = 0;
	if (WIFEXITED(st) && WEXITSTATUS(st) == CAST_PLAY_YIELDED) {
		yield_amp(s);
		if (s->fd >= 0)
			(void)send_media_status(s, 0);
		return;
	}
	if (!s->playing)
		return;
	s->playing = 0;
	s->paused = 0;
	g_playing = 0;
	release_amp();
	if (s->fd >= 0)
		(void)send_media_status(s, 0);
}

static void poll_amp_priority(struct session *s)
{
	char order[CAST_ORDER_MAX];
	int linein_rank;
	int cast_rank;

	if (!g_amp)
		return;
	load_order(order, sizeof order);
	linein_rank = priority_rank(order, "linein");
	cast_rank = priority_rank(order, "cast");
	if (zp_linein_active() && linein_rank >= 0 && cast_rank >= 0 &&
	    linein_rank < cast_rank) {
		stop_media(s);
		if (s->fd >= 0)
			(void)send_media_status(s, 0);
		return;
	}
	if (airplay_outranks_cast()) {
		yield_amp(s);
		if (s->fd >= 0)
			(void)send_media_status(s, 0);
		return;
	}
	hold_amp();
}

static void stop_media(struct session *s)
{
	kill_load(s);
	kill_play(s);
	clear_media(s);
	release_amp();
}

/* The session whose LOAD the current media came from. Only it stops the media when it
 * closes; other senders come and go without touching playback. */
static int session_owns_media(const struct session *s)
{
	return s->load_pid > 0 || s->play_pid > 0 || s->media_loaded || s->playing ||
	       s->paused;
}

static struct session *media_owner(void)
{
	for (int i = 0; i < CAST_MAX_SESSIONS; i++)
		if (session_owns_media(&g_sess[i]))
			return &g_sess[i];
	return NULL;
}

static void close_session(struct session *s)
{
	if (s->fd < 0)
		return;
	dbg("close session %d", (int)(s - g_sess));
	if (session_owns_media(s))
		stop_media(s);
	mbedtls_ssl_close_notify(&s->ssl);
	mbedtls_ssl_free(&s->ssl);
	close(s->fd);
	s->fd = -1;
	s->handshake_done = 0;
	s->connected = 0;
	s->launched = 0;
}

static void handle_connection(struct session *s, const struct cast_msg *in,
			      const char *type)
{
	if (strcmp(type, "CONNECT") == 0) {
		s->connected = 1;
		snprintf(s->sender_id, sizeof s->sender_id, "%s",
			 in->source_id[0] ? in->source_id : "sender-0");
		return;
	}
	if (strcmp(type, "CLOSE") == 0) {
		close_session(s);
	}
}

static void handle_receiver(struct session *s, const struct cast_msg *in,
			    const char *type, int req)
{
	char app[32];

	if (strcmp(type, "GET_STATUS") == 0) {
		(void)send_receiver_status(s, req);
		return;
	}
	if (strcmp(type, "LAUNCH") == 0) {
		if (json_get_str(in->payload_utf8, "appId", app, sizeof app) != 0)
			snprintf(app, sizeof app, "%s", APP_ID_DMR);
		/* Senders launch their own receiver apps (Music Assistant: 46C1A819), which
		 * still play through the standard media namespace. Answer as that app rather
		 * than refuse it. An ID that is not plain hex/letters falls back to the DMR. */
		if (app[0] == '\0' || strspn(app, "0123456789ABCDEFabcdef") != strlen(app))
			snprintf(app, sizeof app, "%s", APP_ID_DMR);
		snprintf(s->app_id, sizeof s->app_id, "%s", app);
		dbg("LAUNCH %s on session %d", s->app_id, (int)(s - g_sess));
		make_ids(s);
		s->launched = 1;
		(void)send_receiver_status(s, req);
		return;
	}
	if (strcmp(type, "STOP") == 0) {
		stop_media(s);
		s->launched = 0;
		(void)send_receiver_status(s, req);
		return;
	}
	if (strcmp(type, "SET_VOLUME") == 0) {
		const char *p = strstr(in->payload_utf8, "\"level\"");
		int muted;

		if (p != NULL) {
			p = strchr(p, ':');
			if (p != NULL)
				s->volume = atof(p + 1);
		}
		muted = json_get_bool(in->payload_utf8, "muted", s->muted);
		s->muted = muted;
		(void)send_receiver_status(s, req);
	}
}

static void handle_media(struct session *s, const struct cast_msg *in,
			 const char *type, int req)
{
	char url[CAST_URL_MAX];
	char ctype[128];
	int autoplay;

	if (strcmp(type, "GET_STATUS") == 0) {
		(void)send_media_status(s, req);
		return;
	}
	if (strcmp(type, "LOAD") == 0) {
		if (json_get_str(in->payload_utf8, "contentId", url, sizeof url) !=
			    0 ||
		    !url_ok(url)) {
			set_error("load_failed");
			(void)send_load_failed(s, req);
			return;
		}
		if (!cast_may_take()) {
			(void)send_load_failed(s, req);
			return;
		}
		if (json_get_str(in->payload_utf8, "contentType", ctype,
				 sizeof ctype) != 0)
			snprintf(ctype, sizeof ctype, "audio/wav");
		autoplay = json_get_bool(in->payload_utf8, "autoplay", 1);
		/* One DSP: a LOAD from this sender replaces another sender's media. */
		for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
			struct session *o = &g_sess[i];

			if (o == s || !session_owns_media(o))
				continue;
			dbg("LOAD on session %d replaces session %d's media",
			    (int)(s - g_sess), i);
			stop_media(o);
			if (o->fd >= 0)
				(void)send_media_status(o, 0);
		}
		stop_media(s);
		snprintf(s->content_id, sizeof s->content_id, "%s", url);
		snprintf(s->content_type, sizeof s->content_type, "%s", ctype);
		s->media_session++;
		if (s->media_session <= 0)
			s->media_session = 1;
		s->media_loaded = 0;
		if (start_load(s, url, autoplay, req) != 0) {
			set_error("media_fetch_failed");
			clear_media(s);
			(void)send_load_failed(s, req);
			return;
		}
		(void)send_media_status(s, req);
		return;
	}
	if (strcmp(type, "PLAY") == 0) {
		if (s->media_loaded && s->load_pid <= 0) {
			if (!cast_may_take()) {
				s->playing = 0;
				s->paused = 1;
				g_playing = 0;
				write_status();
			} else {
				s->playing = 1;
				s->paused = 0;
				g_playing = 1;
				take_amp();
				if (s->play_pid > 0) {
					(void)kill(-s->play_pid, SIGCONT);
					(void)kill(s->play_pid, SIGCONT);
				} else if (start_play(s) != 0) {
					s->playing = 0;
					s->paused = 1;
					g_playing = 0;
					release_amp();
				}
				write_status();
			}
		}
		(void)send_media_status(s, req);
		return;
	}
	if (strcmp(type, "PAUSE") == 0) {
		s->playing = 0;
		s->paused = 1;
		g_playing = 0;
		if (s->play_pid > 0) {
			(void)kill(-s->play_pid, SIGSTOP);
			(void)kill(s->play_pid, SIGSTOP);
		}
		if (g_amp)
			hold_amp();
		write_status();
		(void)send_media_status(s, req);
		return;
	}
	if (strcmp(type, "STOP") == 0) {
		stop_media(s);
		(void)send_media_status(s, req);
	}
}

static void handle_message(struct session *s, const struct cast_msg *in)
{
	char type[64];
	int req = 0;

	s->last_ms = now_ms();
	if (in->payload_type == 1)
		dbg("rx[%d] %s %s -> %s: <binary %u bytes>", (int)(s - g_sess), in->namespace,
		    in->source_id, in->destination_id, (unsigned)in->payload_bin_len);
	else
		dbg("rx[%d] %s %s -> %s: %.400s", (int)(s - g_sess), in->namespace,
		    in->source_id, in->destination_id, in->payload_utf8);
	if (in->source_id[0] != '\0')
		snprintf(s->sender_id, sizeof s->sender_id, "%s", in->source_id);
	if (strcmp(in->namespace, NS_DEVICEAUTH) == 0) {
		if (reply_deviceauth(s, in) != 0)
			logmsg("deviceauth reply failed");
		return;
	}
	if (in->payload_type == 1)
		return;
	if (json_get_type(in->payload_utf8, type, sizeof type) != 0)
		return;
	(void)json_get_int(in->payload_utf8, "requestId", &req);
	if (strcmp(in->namespace, NS_CONNECTION) == 0) {
		handle_connection(s, in, type);
		return;
	}
	if (strcmp(in->namespace, NS_HEARTBEAT) == 0) {
		if (strcmp(type, "PING") == 0)
			(void)send_cast(s, s->sender_id, NS_HEARTBEAT, 0,
					"{\"type\":\"PONG\"}", NULL, 0);
		return;
	}
	if (strcmp(in->namespace, NS_RECEIVER) == 0) {
		handle_receiver(s, in, type, req);
		return;
	}
	if (strcmp(in->namespace, NS_MEDIA) == 0)
		handle_media(s, in, type, req);
}

static int session_handshake(struct session *s)
{
	int rc = mbedtls_ssl_handshake(&s->ssl);

	s->hs_want_write = 0;
	if (rc == 0) {
		s->handshake_done = 1;
		dbg("TLS handshake done in %lld ms (%s)", now_ms() - s->hs_started_ms,
		    mbedtls_ssl_get_ciphersuite(&s->ssl));
		return 0;
	}
	if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
		s->hs_want_write = 1;
		return 1;
	}
	if (rc == MBEDTLS_ERR_SSL_WANT_READ)
		return 1;
	dbg("TLS handshake failed: -0x%04x", (unsigned)-rc);
	return -1;
}

static int session_read_frame(struct session *s)
{
	unsigned char hdr[4];
	unsigned char body[CAST_FRAME_MAX];
	uint32_t n;
	struct cast_msg msg;

	if (ssl_recv_all(s, hdr, 4) != 0) {
		dbg("read: peer closed or TLS error (header)");
		return -1;
	}
	n = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
	    ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
	if (n == 0 || n > CAST_FRAME_MAX) {
		dbg("read: bad frame length %u (max %u)", (unsigned)n, (unsigned)CAST_FRAME_MAX);
		return -1;
	}
	if (ssl_recv_all(s, body, n) != 0) {
		dbg("read: peer closed or TLS error (%u-byte body)", (unsigned)n);
		return -1;
	}
	if (cast_msg_decode(body, n, &msg) != 0) {
		dbg("read: could not decode %u-byte message", (unsigned)n);
		return -1;
	}
	handle_message(s, &msg);
	return 0;
}

static int listen_tls(void)
{
	int fd;
	int on = 1;
	struct sockaddr_in addr;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	memset(&addr, 0, sizeof addr);
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)g_cfg.port);
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
		close(fd);
		return -1;
	}
	if (listen(fd, 4) != 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	return fd;
}

static void accept_client(void)
{
	int fd;
	int slot;
	int evict;
	struct sockaddr_in addr;
	socklen_t alen = sizeof addr;
	struct cast_slot_info info[CAST_MAX_SESSIONS];
	struct session *s;
	char ip[INET_ADDRSTRLEN];

	fd = accept(g_listen_fd, (struct sockaddr *)&addr, &alen);
	if (fd < 0)
		return;
	inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip);
	for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
		info[i].in_use = g_sess[i].fd >= 0;
		info[i].handshaking = g_sess[i].fd >= 0 && !g_sess[i].handshake_done;
		info[i].owns_media = session_owns_media(&g_sess[i]);
		info[i].since_ms = info[i].handshaking ? g_sess[i].hs_started_ms :
							 g_sess[i].last_ms;
	}
	/* Senders such as Chrome open connections in pairs and retry quickly; a 2 s RSA
	 * handshake is let finish before another starts. See cast_slots.h. */
	slot = cast_pick_slot(info, CAST_MAX_SESSIONS, now_ms(), CAST_HANDSHAKE_MS, &evict);
	if (slot == CAST_SLOT_TURN_AWAY) {
		dbg("accept %s:%u turned away (handshake in progress or all slots busy)", ip,
		    (unsigned)ntohs(addr.sin_port));
		close(fd);
		return;
	}
	s = &g_sess[slot];
	if (evict) {
		dbg("slots full: closing idle session %d", slot);
		close_session(s);
	}
	dbg("accept %s:%u into session %d", ip, (unsigned)ntohs(addr.sin_port), slot);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	memset(s, 0, sizeof *s);
	s->fd = fd;
	s->hs_started_ms = now_ms();
	s->last_ms = s->hs_started_ms;
	s->volume = 1.0;
	snprintf(s->sender_id, sizeof s->sender_id, "sender-0");
	mbedtls_ssl_init(&s->ssl);
	if (mbedtls_ssl_setup(&s->ssl, &g_tls.conf) != 0) {
		mbedtls_ssl_free(&s->ssl);
		close(fd);
		s->fd = -1;
		return;
	}
	mbedtls_ssl_set_bio(&s->ssl, &s->fd, mbedtls_net_send, mbedtls_net_recv, NULL);
}

static void load_paths(void)
{
	const char *settings = env_or("CAST_SETTINGS", "/jffs/pp-settings");

	snprintf(g_cfg.settings_dir, sizeof g_cfg.settings_dir, "%s", settings);
	snprintf(g_cfg.conf_path, sizeof g_cfg.conf_path, "%s",
		 env_or("CAST_CONF", "/jffs/pp-settings/cast.conf"));
	snprintf(g_cfg.status_path, sizeof g_cfg.status_path, "%s",
		 env_or("CAST_STATUS", "/var/run/zp100-cast.status"));
	snprintf(g_cfg.pid_path, sizeof g_cfg.pid_path, "%s",
		 env_or("CAST_PIDFILE", "/var/run/zp100-cast.pid"));
	snprintf(g_cfg.mdns_dir, sizeof g_cfg.mdns_dir, "%s",
		 env_or("CAST_MDNS_DIR", "/run/mdns.d"));
	if (snprintf(g_cfg.mdns_path, sizeof g_cfg.mdns_path, "%s/googlecast.service",
		     g_cfg.mdns_dir) >= (int)sizeof g_cfg.mdns_path)
		copy_trunc(g_cfg.mdns_path, sizeof g_cfg.mdns_path,
			   "/run/mdns.d/googlecast.service");
	if (snprintf(g_cfg.cert_path, sizeof g_cfg.cert_path, "%s/cast-cert.pem",
		     g_cfg.settings_dir) >= (int)sizeof g_cfg.cert_path)
		copy_trunc(g_cfg.cert_path, sizeof g_cfg.cert_path,
			   "/jffs/pp-settings/cast-cert.pem");
	if (snprintf(g_cfg.key_path, sizeof g_cfg.key_path, "%s/cast-key.pem",
		     g_cfg.settings_dir) >= (int)sizeof g_cfg.key_path)
		copy_trunc(g_cfg.key_path, sizeof g_cfg.key_path,
			   "/jffs/pp-settings/cast-key.pem");
	if (snprintf(g_cfg.id_path, sizeof g_cfg.id_path, "%s/cast-id",
		     g_cfg.settings_dir) >= (int)sizeof g_cfg.id_path)
		copy_trunc(g_cfg.id_path, sizeof g_cfg.id_path,
			   "/jffs/pp-settings/cast-id");
	snprintf(g_cfg.priority_path, sizeof g_cfg.priority_path, "%s",
		 env_or("PRIORITY_CONF", "/jffs/pp-settings/priority.conf"));
	snprintf(g_cfg.sendspin_path, sizeof g_cfg.sendspin_path, "%s",
		 env_or("SENDSPIN_CONF", "/jffs/pp-settings/sendspin.conf"));
	snprintf(g_cfg.media_path, sizeof g_cfg.media_path, "%s",
		 env_or("CAST_MEDIA", "/tmp/cast-media"));
	snprintf(g_cfg.zp_sock, sizeof g_cfg.zp_sock, "%s",
		 env_or("ZP100D_SOCK", "/var/run/zp100d.sock"));
	snprintf(g_cfg.airplay_status, sizeof g_cfg.airplay_status, "%s",
		 env_or("AIRPLAY_STATUS", "/var/run/zp100-airplay.status"));
	snprintf(g_cfg.sonos_status, sizeof g_cfg.sonos_status, "%s",
		 env_or("SONOS_STATUS", "/var/run/zp100-sonos.status"));
	g_cfg.port = atoi(env_or("CAST_PORT", "8009"));
	if (g_cfg.port <= 0)
		g_cfg.port = CAST_PORT_DEFAULT;
}

int main(int argc, char **argv)
{
	char last_name[CAST_NAME_MAX + 1];
	FILE *pf;

	load_paths();
	g_debug = env_or("CAST_DEBUG", "0")[0] == '1';
	if (argc == 3 && strcmp(argv[1], "--fetch") == 0) {
		if (tls_init_rng() != 0)
			return 1;
		return fetch_https(argv[2]) == 0 ? 0 : 1;
	}
	if (!conf_enabled())
		return 0;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_DFL);

	load_name();
	snprintf(last_name, sizeof last_name, "%s", g_name);
	g_error[0] = '\0';
	g_playing = 0;
	g_amp = 0;
	g_status_running = 0;
	for (int i = 0; i < CAST_MAX_SESSIONS; i++)
		g_sess[i].fd = -1;
	g_saved_mute = -1;
	g_saved_input[0] = '\0';

	if (tls_init_rng() != 0) {
		logmsg("rng init failed");
		set_error("tls_failed");
		remove_mdns();
		return 1;
	}
	if (ensure_certs() != 0) {
		logmsg("cert generation failed");
		set_error("tls_failed");
		remove_mdns();
		return 1;
	}
	if (tls_setup() != 0) {
		logmsg("tls setup failed");
		set_error("tls_failed");
		remove_mdns();
		return 1;
	}
	if (persist_id() != 0) {
		logmsg("device id failed");
		set_error("id_failed");
		remove_mdns();
		return 1;
	}
	if (write_mdns() != 0) {
		logmsg("mdns write failed");
		set_error("mdns_failed");
		remove_mdns();
		return 1;
	}
	set_error("");

	g_listen_fd = listen_tls();
	if (g_listen_fd < 0) {
		logmsg("listen %d failed", g_cfg.port);
		set_error("listen_failed");
		remove_mdns();
		return 1;
	}

	mkdir_p("/var/run");
	pf = fopen(g_cfg.pid_path, "w");
	if (pf != NULL) {
		fprintf(pf, "%d\n", (int)getpid());
		fclose(pf);
	}
	g_status_running = 1;
	write_status();
	logmsg("zp100-cast listening on %d as %s", g_cfg.port, g_name);

	while (!g_stop) {
		struct pollfd pfd[1 + CAST_MAX_SESSIONS];
		int slot_of[1 + CAST_MAX_SESSIONS];
		int nfds = 1;
		int rc;
		char name_now[CAST_NAME_MAX + 1];

		if (!conf_enabled())
			break;

		load_name();
		snprintf(name_now, sizeof name_now, "%s", g_name);
		if (strcmp(name_now, last_name) != 0) {
			snprintf(last_name, sizeof last_name, "%s", name_now);
			(void)write_mdns();
		}

		for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
			finish_load_child(&g_sess[i]);
			finish_play_child(&g_sess[i]);
		}
		{
			struct session *owner = media_owner();

			poll_amp_priority(owner != NULL ? owner : &g_sess[0]);
		}

		pfd[0].fd = g_listen_fd;
		pfd[0].events = POLLIN;
		pfd[0].revents = 0;
		for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
			struct session *s = &g_sess[i];

			if (s->fd < 0)
				continue;
			pfd[nfds].fd = s->fd;
			pfd[nfds].events = POLLIN;
			if (!s->handshake_done && s->hs_want_write)
				pfd[nfds].events = POLLOUT;
			pfd[nfds].revents = 0;
			slot_of[nfds] = i;
			nfds++;
		}
		rc = poll(pfd, (nfds_t)nfds, 500);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int k = 1; k < nfds; k++) {
			struct session *s = &g_sess[slot_of[k]];

			if (s->fd < 0 || s->fd != pfd[k].fd)
				continue;
			if (!s->handshake_done &&
			    now_ms() - s->hs_started_ms >= CAST_HANDSHAKE_MS) {
				logmsg("handshake timed out");
				close_session(s);
			} else if (!s->handshake_done &&
				   (pfd[k].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR))) {
				if (session_handshake(s) < 0) {
					dbg("session %d closed after a failed handshake", slot_of[k]);
					close_session(s);
				}
			} else if (s->handshake_done &&
				   (pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) {
				if (session_read_frame(s) != 0) {
					dbg("session %d closed after a read error", slot_of[k]);
					close_session(s);
				}
			}
		}
		/* After the sessions: a newcomer may close an idle one. */
		if (pfd[0].revents & POLLIN)
			accept_client();
	}

	for (int i = 0; i < CAST_MAX_SESSIONS; i++) {
		if (g_sess[i].fd >= 0)
			close_session(&g_sess[i]);
		else if (session_owns_media(&g_sess[i]))
			stop_media(&g_sess[i]);
	}
	release_amp();
	remove_mdns();
	g_status_running = 0;
	unlink(g_cfg.status_path);
	if (g_listen_fd >= 0)
		close(g_listen_fd);
	mbedtls_ssl_ticket_free(&g_ticket);
	mbedtls_ssl_config_free(&g_tls.conf);
	mbedtls_x509_crt_free(&g_tls.cert);
	mbedtls_pk_free(&g_tls.key);
	mbedtls_ctr_drbg_free(&g_tls.ctr);
	mbedtls_entropy_free(&g_tls.entropy);
	return 0;
}
