/*
 * zp100-airplay.c — Project Phoenix AirPlay 1 audio receiver for Sonos ZP100
 *
 * RTSP on TCP 5000. Unofficial Apple-Challenge reply. No Apple private keys.
 */

#define _POSIX_C_SOURCE 200809L

#include "airplay_rtsp.h"
#include "alac.h"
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>

#define AP_PORT_DEFAULT 5000
#define AP_NAME_MAX 64
#define AP_PATH_MAX 512
#define AP_ORDER_MAX 64
#define AP_RTSP_MAX 65536
#define AP_RTP_MAX 2048
#define AP_PCM_SAMPLES 8192
#define AP_RTX_MAX 32

static volatile sig_atomic_t g_stop;

struct daemon_cfg {
	char airplay_conf[AP_PATH_MAX];
	char cast_conf[AP_PATH_MAX];
	char status_path[AP_PATH_MAX];
	char pid_path[AP_PATH_MAX];
	char mdns_dir[AP_PATH_MAX];
	char airplay_mdns[AP_PATH_MAX];
	char raop_mdns[AP_PATH_MAX];
	char priority_path[AP_PATH_MAX];
	char key_path[AP_PATH_MAX];
	char sendspin_path[AP_PATH_MAX];
	char zp_sock[AP_PATH_MAX];
	char cast_status[AP_PATH_MAX];
	char sonos_status[AP_PATH_MAX];
	char sendspin_status[AP_PATH_MAX];
	int port;
};

struct rtp_state {
	int audio_fd;
	int control_fd;
	int timing_fd;
	int audio_port;
	int control_port;
	int timing_port;
	int client_control_port;
	int client_timing_port;
	int active;
};

struct rtx_slot {
	uint16_t seq;
	uint16_t len;
	unsigned char pkt[AP_RTP_MAX];
};

static struct daemon_cfg g_cfg;
static char g_name[AP_NAME_MAX + 1];
static char g_error[128];
static char g_mac[18];
static int g_playing;
static int g_amp;
static int g_status_running;
static int g_listen_fd = -1;
static int g_client_fd = -1;
static struct sockaddr_in g_client_addr;
static struct rtx_slot g_rtx[AP_RTX_MAX];
static int g_rtx_next;
static int g_saved_mute = -1;
static char g_saved_input[16];
/* Owner (cast/sonos) that must report playing=0 before AirPlay unmutes. */
static char g_wait_owner[16];
static long long g_wait_deadline_ms;
static char g_session[16];
static char g_rtsp[AP_RTSP_MAX];
static size_t g_rtsp_len;
static struct rtp_state g_rtp;
static struct alac_params g_alac;
static int g_use_alac = 1;
static int g_have_aes;
static unsigned char g_aes_key[16];
static unsigned char g_aes_iv[16];
static double g_volume;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_ctr;
static mbedtls_pk_context g_pk;
static int g_crypto_ready;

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

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int mkdir_p(const char *path)
{
	char tmp[AP_PATH_MAX];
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

static int mkdir_parent(const char *path)
{
	char dir[AP_PATH_MAX];
	char *slash;

	if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir)
		return -1;
	slash = strrchr(dir, '/');
	if (slash == NULL || slash == dir)
		return 0;
	*slash = '\0';
	return mkdir_p(dir);
}

static int write_file(const char *path, const char *data)
{
	FILE *fp;
	char tmp[AP_PATH_MAX + 8];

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

	if (read_kv_file(g_cfg.airplay_conf, "enabled", val, sizeof val) != 0)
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

static void copy_range(char *dst, size_t dstsz, const char *val, const char *end)
{
	size_t n;

	if (dstsz == 0)
		return;
	while (val < end && (*val == ' ' || *val == '\t' || *val == ':'))
		val++;
	n = (size_t)(end - val);
	if (n >= dstsz)
		n = dstsz - 1;
	memcpy(dst, val, n);
	dst[n] = '\0';
}

static void load_name(void)
{
	char val[AP_NAME_MAX + 8];

	copy_trunc(g_name, sizeof g_name, "Project Phoenix");
	if (read_kv_file(g_cfg.cast_conf, "name", val, sizeof val) == 0 &&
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

static int sink_is_null(void)
{
	char sink[AP_PATH_MAX];

	load_sink(sink, sizeof sink);
	return strcmp(sink, "null") == 0;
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
	char val[16];

	if (read_kv_file(g_cfg.sendspin_status, "playing", val, sizeof val) == 0 &&
	    strcmp(val, "1") == 0)
		return 1;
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
	char order[AP_ORDER_MAX];
	int best = 99;
	const char *pick = "";

	owner[0] = '\0';
	load_order(order, sizeof order);
	consider_owner(order, "linein", zp_linein_active(), &best, &pick);
	consider_owner(order, "sendspin", zp_sendspin_active(), &best, &pick);
	consider_owner(order, "cast", status_playing(g_cfg.cast_status), &best,
		       &pick);
	consider_owner(order, "sonos", status_playing(g_cfg.sonos_status), &best,
		       &pick);
	consider_owner(order, "airplay", g_amp, &best, &pick);
	if (pick[0] != '\0')
		snprintf(owner, ownersz, "%s", pick);
	else if (g_amp)
		snprintf(owner, ownersz, "airplay");
}

static int airplay_may_take(void)
{
	char order[AP_ORDER_MAX];
	char owner[16];

	load_order(order, sizeof order);
	current_owner(owner, sizeof owner);
	if (strcmp(owner, "airplay") == 0)
		return 1;
	return priority_may_take(order, owner, "airplay");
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

#define AP_YIELD_WAIT_MS 3000
#define AP_HOUSEKEEP_MS 250

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *owner_status_path(const char *owner)
{
	if (strcmp(owner, "cast") == 0)
		return g_cfg.cast_status;
	if (strcmp(owner, "sonos") == 0)
		return g_cfg.sonos_status;
	return NULL;
}

static void apply_output_policy(void)
{
	if (g_wait_owner[0] != '\0') {
		/* Previous owner has not yielded yet: keep the amp muted. */
		zp100d_cmd("set_mute 1");
		return;
	}
	if (g_playing && !sink_is_null()) {
		zp100d_cmd("set_mute 0");
		return;
	}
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
	else if (strcmp(owner, "cast") == 0 || strcmp(owner, "sonos") == 0 ||
		 strcmp(owner, "linein") == 0) {
		zp100d_cmd("set_mute 1");
		zp100d_cmd("audio_active 0");
		if (owner_status_path(owner) != NULL) {
			/* Cast/Sonos stop on their own once they see our
			 * playing=1; stay muted until they report playing=0. */
			copy_trunc(g_wait_owner, sizeof g_wait_owner, owner);
			g_wait_deadline_ms = now_ms() + AP_YIELD_WAIT_MS;
		}
	}
	if ((g_playing && !sink_is_null()) || strcmp(owner, "linein") == 0)
		zp100d_cmd("set_input sendspin");
	apply_output_policy();
	zp100d_cmd("audio_active 1");
	g_amp = 1;
}

static void close_sink_out(int discard);

static void release_amp(void)
{
	close_sink_out(1); /* stop writing before the next owner unmutes */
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
	g_wait_owner[0] = '\0';
	g_playing = 0;
	write_status();
}

static void poll_owner_yield(void)
{
	const char *path;

	if (g_wait_owner[0] == '\0')
		return;
	path = owner_status_path(g_wait_owner);
	if (path != NULL && status_playing(path) &&
	    now_ms() < g_wait_deadline_ms)
		return;
	if (path != NULL && status_playing(path))
		logmsg("%s did not yield in %d ms; taking the amp",
		       g_wait_owner, AP_YIELD_WAIT_MS);
	g_wait_owner[0] = '\0';
	if (g_amp)
		apply_output_policy();
}

static void poll_amp_priority(void)
{
	poll_owner_yield();
	if (!g_amp)
		return;
	if (!airplay_may_take()) {
		g_playing = 0;
		release_amp();
	}
}

static void load_mac(void)
{
	FILE *fp;
	char line[64];
	const char *paths[] = {
		"/sys/class/net/eth0/address",
		"/sys/class/net/wlan0/address",
		NULL
	};
	int i;

	copy_trunc(g_mac, sizeof g_mac, "00:11:22:33:44:55");
	for (i = 0; paths[i]; i++) {
		fp = fopen(paths[i], "r");
		if (fp == NULL)
			continue;
		if (fgets(line, sizeof line, fp) != NULL) {
			char *nl = strchr(line, '\n');

			if (nl)
				*nl = '\0';
			if (strlen(line) >= 17)
				copy_trunc(g_mac, sizeof g_mac, line);
		}
		fclose(fp);
		break;
	}
}

static int write_mdns(void)
{
	char body[768];
	char raop_name[AP_NAME_MAX + 24];
	char macplain[16];
	int rc;
	size_t i, j;

	if (mkdir_p(g_cfg.mdns_dir) != 0)
		return -1;
	snprintf(body, sizeof body,
		 "name %s\n"
		 "type _airplay._tcp\n"
		 "port %d\n"
		 "txt deviceid=%s\n"
		 "txt features=0x445F8A00\n"
		 "txt model=ZP100\n"
		 "txt srcvers=220.68\n"
		 "txt flags=0x4\n"
		 "txt vv=2\n",
		 g_name, g_cfg.port, g_mac);
	if (write_file(g_cfg.airplay_mdns, body) != 0)
		return -1;
	j = 0;
	for (i = 0; g_mac[i] && j + 1 < sizeof macplain; i++) {
		if (g_mac[i] != ':')
			macplain[j++] = g_mac[i];
	}
	macplain[j] = '\0';
	snprintf(raop_name, sizeof raop_name, "%s@%s", macplain, g_name);
	snprintf(body, sizeof body,
		 "name %s\n"
		 "type _raop._tcp\n"
		 "port %d\n"
		 "txt txtvers=1\n"
		 "txt ch=2\n"
		 "txt cn=0,1\n"
		 "txt et=0,1\n"
		 "txt sv=false\n"
		 "txt da=true\n"
		 "txt sr=44100\n"
		 "txt ss=16\n"
		 "txt pw=false\n"
		 "txt vn=3\n"
		 "txt tp=UDP\n"
		 "txt md=0,1,2\n"
		 "txt vs=220.68\n"
		 "txt am=ZP100\n"
		 "txt sf=0x4\n",
		 raop_name, g_cfg.port);
	if (write_file(g_cfg.raop_mdns, body) != 0)
		return -1;
	rc = system("killall -HUP mdnsd");
	(void)rc;
	return 0;
}

static void remove_mdns(void)
{
	int rc;

	unlink(g_cfg.airplay_mdns);
	unlink(g_cfg.raop_mdns);
	rc = system("killall -HUP mdnsd");
	(void)rc;
}

/* Best effort: a failed save only means the next start generates again. */
static void save_key(void)
{
	unsigned char pem[2048];
	char tmp[AP_PATH_MAX + 8];
	FILE *fp;
	int fd;

	memset(pem, 0, sizeof pem);
	if (mbedtls_pk_write_key_pem(&g_pk, pem, sizeof pem) != 0)
		return;
	if (mkdir_parent(g_cfg.key_path) != 0)
		return;
	if (snprintf(tmp, sizeof tmp, "%s.tmp", g_cfg.key_path) >= (int)sizeof tmp)
		return;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	fp = fdopen(fd, "w");
	if (fp == NULL) {
		close(fd);
		unlink(tmp);
		return;
	}
	if (fputs((const char *)pem, fp) < 0) {
		fclose(fp);
		unlink(tmp);
	} else if (fclose(fp) != 0 || rename(tmp, g_cfg.key_path) != 0) {
		unlink(tmp);
	}
	memset(pem, 0, sizeof pem);
}

static int crypto_init(void)
{
	const char *pers = "zp100-airplay";

	mbedtls_entropy_init(&g_entropy);
	mbedtls_ctr_drbg_init(&g_ctr);
	mbedtls_pk_init(&g_pk);
	if (mbedtls_ctr_drbg_seed(&g_ctr, mbedtls_entropy_func, &g_entropy,
				  (const unsigned char *)pers, strlen(pers)) != 0)
		return -1;
	/* Generating the RSA key takes ~80 s on the SH-4, so keep it on JFFS. */
	if (mbedtls_pk_parse_keyfile(&g_pk, g_cfg.key_path, NULL,
				     mbedtls_ctr_drbg_random, &g_ctr) == 0 &&
	    mbedtls_pk_get_type(&g_pk) == MBEDTLS_PK_RSA) {
		g_crypto_ready = 1;
		return 0;
	}
	mbedtls_pk_free(&g_pk);
	mbedtls_pk_init(&g_pk);
	if (mbedtls_pk_setup(&g_pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0)
		return -1;
	if (mbedtls_rsa_gen_key(mbedtls_pk_rsa(g_pk), mbedtls_ctr_drbg_random,
				&g_ctr, 1024, 65537) != 0)
		return -1;
	g_crypto_ready = 1;
	save_key();
	return 0;
}

static void crypto_free(void)
{
	if (g_crypto_ready)
		mbedtls_pk_free(&g_pk);
	mbedtls_ctr_drbg_free(&g_ctr);
	mbedtls_entropy_free(&g_entropy);
	g_crypto_ready = 0;
}

static int b64_decode(const char *in, unsigned char *out, size_t outsz, size_t *olen)
{
	char tmp[512];
	size_t n;
	size_t i, j;

	n = strlen(in);
	if (n >= sizeof tmp)
		return -1;
	j = 0;
	for (i = 0; i < n; i++) {
		char c = in[i];

		if (c == '-')
			c = '+';
		else if (c == '_')
			c = '/';
		tmp[j++] = c;
	}
	while (j % 4u)
		tmp[j++] = '=';
	tmp[j] = '\0';
	return mbedtls_base64_decode(out, outsz, olen, (const unsigned char *)tmp,
				     j) == 0 ? 0 : -1;
}

static int b64_encode(const unsigned char *in, size_t n, char *out, size_t outsz)
{
	size_t olen = 0;

	if (mbedtls_base64_encode((unsigned char *)out, outsz, &olen, in, n) != 0)
		return -1;
	while (olen > 0 && (out[olen - 1] == '=' || out[olen - 1] == '\n'))
		olen--;
	out[olen] = '\0';
	return 0;
}

static int local_ipv4(int fd, unsigned char ip[4])
{
	struct sockaddr_in addr;
	socklen_t alen = sizeof addr;

	memset(ip, 0, 4);
	if (fd < 0 || getsockname(fd, (struct sockaddr *)&addr, &alen) != 0)
		return -1;
	memcpy(ip, &addr.sin_addr.s_addr, 4);
	return 0;
}

static void mac_bytes(unsigned char mac[6])
{
	unsigned int b[6];

	memset(mac, 0, 6);
	if (sscanf(g_mac, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4],
		   &b[5]) == 6) {
		int i;

		for (i = 0; i < 6; i++)
			mac[i] = (unsigned char)b[i];
	}
}

static int apple_challenge_response(int fd, const char *challenge, char *out,
				    size_t outsz)
{
	unsigned char chal[32];
	unsigned char block[32];
	unsigned char ip[4];
	unsigned char mac[6];
	unsigned char padded[128];
	unsigned char sig[128];
	size_t chal_len = 0;
	size_t keylen;
	mbedtls_rsa_context *rsa;
	size_t i;

	if (!g_crypto_ready)
		return -1;
	if (b64_decode(challenge, chal, sizeof chal, &chal_len) != 0)
		return -1;
	memset(block, 0, sizeof block);
	if (chal_len > 16)
		chal_len = 16;
	memcpy(block, chal, chal_len);
	(void)local_ipv4(fd, ip);
	mac_bytes(mac);
	memcpy(block + 16, ip, 4);
	memcpy(block + 20, mac, 6);

	rsa = mbedtls_pk_rsa(g_pk);
	keylen = mbedtls_rsa_get_len(rsa);
	if (keylen > sizeof padded || keylen < 32 + 11)
		return -1;
	padded[0] = 0x00;
	padded[1] = 0x01;
	for (i = 2; i < keylen - 32 - 1; i++)
		padded[i] = 0xff;
	padded[keylen - 32 - 1] = 0x00;
	memcpy(padded + keylen - 32, block, 32);
	if (mbedtls_rsa_private(rsa, mbedtls_ctr_drbg_random, &g_ctr, padded,
				sig) != 0)
		return -1;
	return b64_encode(sig, keylen, out, outsz);
}

static int decrypt_aes_key(const char *rsaaeskey)
{
	unsigned char enc[256];
	unsigned char plain[64];
	size_t elen = 0;
	size_t plen = 0;
	mbedtls_rsa_context *rsa;

	g_have_aes = 0;
	if (rsaaeskey == NULL || rsaaeskey[0] == '\0' || !g_crypto_ready)
		return -1;
	if (b64_decode(rsaaeskey, enc, sizeof enc, &elen) != 0)
		return -1;
	rsa = mbedtls_pk_rsa(g_pk);
	mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1);
	if (elen != mbedtls_rsa_get_len(rsa) ||
	    mbedtls_rsa_pkcs1_decrypt(rsa, mbedtls_ctr_drbg_random, &g_ctr, &plen,
				      enc, plain, sizeof plain) != 0) {
		mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
		if (elen != mbedtls_rsa_get_len(rsa) ||
		    mbedtls_rsa_pkcs1_decrypt(rsa, mbedtls_ctr_drbg_random, &g_ctr,
					      &plen, enc, plain,
					      sizeof plain) != 0)
			return -1;
	}
	if (plen < 16)
		return -1;
	memcpy(g_aes_key, plain, 16);
	g_have_aes = 1;
	return 0;
}

static int decrypt_aes_iv(const char *aesiv)
{
	unsigned char iv[32];
	size_t n = 0;

	memset(g_aes_iv, 0, sizeof g_aes_iv);
	if (aesiv == NULL || aesiv[0] == '\0')
		return 0;
	if (b64_decode(aesiv, iv, sizeof iv, &n) != 0 || n < 16)
		return -1;
	memcpy(g_aes_iv, iv, 16);
	return 0;
}

static void sdp_attr(const char *sdp, const char *key, char *out, size_t outsz)
{
	const char *p = sdp;
	size_t klen = strlen(key);

	out[0] = '\0';
	while (p && *p) {
		if ((p == sdp || p[-1] == '\n') && strncmp(p, key, klen) == 0) {
			const char *v = p + klen;
			const char *e = v;

			while (*e && *e != '\r' && *e != '\n')
				e++;
			copy_range(out, outsz, v, e);
			return;
		}
		p++;
	}
}

static int bind_udp(int *port_out)
{
	int fd;
	struct sockaddr_in addr;
	socklen_t alen = sizeof addr;
	int on = 1;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	{
		/* ~1 s of RTP audio, so a slow housekeeping pass drops nothing
		 * (the kernel caps this at net.core.rmem_max). */
		int rcvbuf = 256 * 1024;

		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
	}
	memset(&addr, 0, sizeof addr);
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
		close(fd);
		return -1;
	}
	if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	*port_out = ntohs(addr.sin_port);
	return fd;
}

static void close_rtp(void)
{
	if (g_rtp.audio_fd >= 0)
		close(g_rtp.audio_fd);
	if (g_rtp.control_fd >= 0)
		close(g_rtp.control_fd);
	if (g_rtp.timing_fd >= 0)
		close(g_rtp.timing_fd);
	memset(&g_rtp, 0, sizeof g_rtp);
	g_rtp.audio_fd = -1;
	g_rtp.control_fd = -1;
	g_rtp.timing_fd = -1;
	memset(g_rtx, 0, sizeof g_rtx);
	g_rtx_next = 0;
}

static int open_rtp(void)
{
	close_rtp();
	g_rtp.audio_fd = bind_udp(&g_rtp.audio_port);
	g_rtp.control_fd = bind_udp(&g_rtp.control_port);
	g_rtp.timing_fd = bind_udp(&g_rtp.timing_port);
	if (g_rtp.audio_fd < 0 || g_rtp.control_fd < 0 || g_rtp.timing_fd < 0) {
		close_rtp();
		return -1;
	}
	g_rtp.active = 1;
	return 0;
}

static void client_udp_addr(struct sockaddr_in *dst, int port,
			    const struct sockaddr_in *from)
{
	memset(dst, 0, sizeof *dst);
	dst->sin_family = AF_INET;
	if (g_client_addr.sin_addr.s_addr != 0)
		dst->sin_addr = g_client_addr.sin_addr;
	else if (from != NULL)
		dst->sin_addr = from->sin_addr;
	else
		dst->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (port > 0)
		dst->sin_port = htons((uint16_t)port);
	else if (from != NULL)
		dst->sin_port = from->sin_port;
}

static void rtx_store(const unsigned char *pkt, size_t n)
{
	struct rtx_slot *slot;

	if (n < 4 || n > AP_RTP_MAX)
		return;
	slot = &g_rtx[g_rtx_next];
	slot->seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
	slot->len = (uint16_t)n;
	memcpy(slot->pkt, pkt, n);
	g_rtx_next = (g_rtx_next + 1) % AP_RTX_MAX;
}

static void rtx_send(uint16_t seq)
{
	int i;
	struct sockaddr_in dst;
	unsigned char out[AP_RTP_MAX + 4];

	if (g_rtp.control_fd < 0)
		return;
	client_udp_addr(&dst, g_rtp.client_control_port, NULL);
	for (i = 0; i < AP_RTX_MAX; i++) {
		if (g_rtx[i].len < 4 || g_rtx[i].seq != seq)
			continue;
		out[0] = 0x80;
		out[1] = 0xd6;
		out[2] = (unsigned char)(seq >> 8);
		out[3] = (unsigned char)seq;
		memcpy(out + 4, g_rtx[i].pkt, g_rtx[i].len);
		(void)sendto(g_rtp.control_fd, out, (size_t)g_rtx[i].len + 4, 0,
			     (struct sockaddr *)&dst, sizeof dst);
		return;
	}
}

/*
 * The sink stays open while a session plays: the DSP device drains its
 * queue when the last writer closes, so per-packet open/close would stall.
 */
static struct pcm_out g_out = { .fd = -1 };
static char g_out_path[AP_PATH_MAX];

static void close_sink_out(int discard)
{
	if (!pcm_out_is_open(&g_out))
		return;
	if (discard)
		pcm_out_flush(&g_out);
	pcm_out_close(&g_out);
	g_out_path[0] = '\0';
}

static void write_pcm(const int16_t *pcm, size_t samples)
{
	char sink[AP_PATH_MAX];
	unsigned char le[2 * AP_PCM_SAMPLES];
	size_t i;

	if (g_wait_owner[0] != '\0')
		return; /* previous owner still writing the sink */
	load_sink(sink, sizeof sink);
	if (strcmp(sink, g_out_path) != 0 || !pcm_out_is_open(&g_out) ||
	    pcm_out_stale(&g_out, sink)) {
		close_sink_out(0);
		if (strcmp(sink, "null") == 0)
			return;
		if (pcm_out_open(&g_out, sink, 1) != 0)
			return;
		snprintf(g_out_path, sizeof g_out_path, "%s", sink);
	}
	if (samples > AP_PCM_SAMPLES)
		samples = AP_PCM_SAMPLES;
	for (i = 0; i < samples; i++) {
		le[2 * i] = (unsigned char)(pcm[i] & 0xff);
		le[2 * i + 1] = (unsigned char)((pcm[i] >> 8) & 0xff);
	}
	if (pcm_out_write(&g_out, le, samples * 2, 44100, 2, 16) != 0)
		close_sink_out(0);
}

static void aes_decrypt_payload(unsigned char *buf, size_t n)
{
	mbedtls_aes_context aes;
	unsigned char iv[16];
	size_t blocks;

	if (!g_have_aes || n < 16)
		return;
	blocks = n & ~(size_t)15;
	memcpy(iv, g_aes_iv, 16);
	mbedtls_aes_init(&aes);
	mbedtls_aes_setkey_dec(&aes, g_aes_key, 128);
	mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, blocks, iv, buf, buf);
	mbedtls_aes_free(&aes);
}

static void fail_playback(const char *why);

/* Returns 1 if a packet was read, 0 when the socket is empty. */
static int handle_rtp_audio(void)
{
	unsigned char pkt[AP_RTP_MAX];
	unsigned char *payload;
	ssize_t n;
	int16_t pcm[AP_PCM_SAMPLES];
	size_t frames = 0;
	size_t plen;
	int pt;

	if (g_rtp.audio_fd < 0)
		return 0;
	n = recv(g_rtp.audio_fd, pkt, sizeof pkt, MSG_DONTWAIT);
	if (n < 0)
		return 0;
	if (n < 12)
		return 1;
	rtx_store(pkt, (size_t)n);
	pt = pkt[1] & 0x7f;
	payload = pkt + 12;
	plen = (size_t)n - 12;
	if ((pkt[0] & 0x0f) != 0) {
		int cc = pkt[0] & 0x0f;

		if (n < 12 + cc * 4)
			return 1;
		payload = pkt + 12 + cc * 4;
		plen = (size_t)n - 12 - (size_t)cc * 4;
	}
	aes_decrypt_payload(payload, plen);
	if (g_use_alac) {
		if (alac_decode(&g_alac, payload, plen, pcm, AP_PCM_SAMPLES,
				&frames) != 0 ||
		    frames == 0) {
			fail_playback("decode_failed");
			return 0;
		}
		write_pcm(pcm, frames * g_alac.channels);
		return 1;
	}
	(void)pt;
	/* L16 big-endian PCM */
	if (plen < 2) {
		fail_playback("decode_failed");
		return 0;
	}
	if (plen / 2 > AP_PCM_SAMPLES)
		plen = AP_PCM_SAMPLES * 2;
	for (frames = 0; frames < plen / 2; frames++) {
		pcm[frames] = (int16_t)((payload[frames * 2] << 8) |
					payload[frames * 2 + 1]);
	}
	write_pcm(pcm, plen / 2);
	return 1;
}

static void handle_timing(void)
{
	unsigned char pkt[128];
	unsigned char reply[32];
	struct sockaddr_in from;
	socklen_t flen = sizeof from;
	ssize_t n;
	struct timespec ts;
	uint64_t ns;

	n = recvfrom(g_rtp.timing_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&from,
		     &flen);
	if (n < 32)
		return;
	memset(reply, 0, sizeof reply);
	reply[0] = 0x80;
	reply[1] = 0xd3;
	reply[2] = pkt[2];
	reply[3] = pkt[3];
	memcpy(reply + 8, pkt + 24, 8);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	reply[16] = (unsigned char)(ns >> 56);
	reply[17] = (unsigned char)(ns >> 48);
	reply[18] = (unsigned char)(ns >> 40);
	reply[19] = (unsigned char)(ns >> 32);
	reply[20] = (unsigned char)(ns >> 24);
	reply[21] = (unsigned char)(ns >> 16);
	reply[22] = (unsigned char)(ns >> 8);
	reply[23] = (unsigned char)ns;
	memcpy(reply + 24, reply + 16, 8);
	{
		struct sockaddr_in dst;

		client_udp_addr(&dst, g_rtp.client_timing_port, &from);
		(void)sendto(g_rtp.timing_fd, reply, sizeof reply, 0,
			     (struct sockaddr *)&dst, sizeof dst);
	}
}

static void handle_control(void)
{
	unsigned char pkt[AP_RTP_MAX];
	struct sockaddr_in from;
	socklen_t flen = sizeof from;
	ssize_t n;
	int pt;
	uint16_t seq;
	uint16_t count;
	uint16_t i;

	n = recvfrom(g_rtp.control_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&from,
		     &flen);
	if (n < 8)
		return;
	pt = pkt[1] & 0x7f;
	if (pt != 0x55)
		return;
	seq = (uint16_t)((pkt[4] << 8) | pkt[5]);
	count = (uint16_t)((pkt[6] << 8) | pkt[7]);
	if (count == 0)
		count = 1;
	for (i = 0; i < count; i++)
		rtx_send((uint16_t)(seq + i));
}

static void drain_udp(int fd)
{
	unsigned char pkt[AP_RTP_MAX];

	while (recv(fd, pkt, sizeof pkt, 0) > 0)
		;
}

static int send_all(int fd, const char *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		ssize_t w = send(fd, buf + off, n - off, 0);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				struct pollfd pfd;

				pfd.fd = fd;
				pfd.events = POLLOUT;
				pfd.revents = 0;
				if (poll(&pfd, 1, 2000) <= 0)
					return -1;
				continue;
			}
			return -1;
		}
		if (w == 0)
			return -1;
		off += (size_t)w;
	}
	return 0;
}

static void rtsp_reply(int fd, int cseq, int code, const char *reason,
		       const char *extra, const char *body)
{
	char hdr[2048];
	size_t blen = body ? strlen(body) : 0;
	int n;

	n = snprintf(hdr, sizeof hdr,
		     "RTSP/1.0 %d %s\r\n"
		     "CSeq: %d\r\n"
		     "Server: AirTunes/220.68\r\n"
		     "%s"
		     "Content-Length: %zu\r\n"
		     "\r\n",
		     code, reason, cseq, extra ? extra : "", blen);
	if (n < 0 || n >= (int)sizeof hdr)
		return;
	(void)send_all(fd, hdr, (size_t)n);
	if (blen > 0)
		(void)send_all(fd, body, blen);
}

static int transport_int(const char *transport, const char *key)
{
	const char *p = strstr(transport, key);
	int v = 0;

	if (p == NULL)
		return 0;
	p += strlen(key);
	while (*p >= '0' && *p <= '9') {
		v = v * 10 + (*p - '0');
		p++;
	}
	return v;
}

static void parse_announce(const char *body)
{
	char rtpmap[128];
	char fmtp[128];
	char rsaaeskey[256];
	char aesiv[64];
	const char *p;

	alac_default_params(&g_alac);
	g_use_alac = 1;
	g_have_aes = 0;
	sdp_attr(body, "a=rtpmap:", rtpmap, sizeof rtpmap);
	if (strstr(rtpmap, "L16") != NULL || strstr(rtpmap, "l16") != NULL)
		g_use_alac = 0;
	sdp_attr(body, "a=fmtp:", fmtp, sizeof fmtp);
	p = fmtp;
	while (*p && *p != ' ')
		p++;
	while (*p == ' ')
		p++;
	if (*p)
		(void)alac_parse_fmtp(p, &g_alac);
	sdp_attr(body, "a=rsaaeskey:", rsaaeskey, sizeof rsaaeskey);
	sdp_attr(body, "a=aesiv:", aesiv, sizeof aesiv);
	(void)decrypt_aes_iv(aesiv);
	if (rsaaeskey[0] != '\0')
		(void)decrypt_aes_key(rsaaeskey);
}

static void end_session(void)
{
	g_rtp.active = 0;
	close_rtp();
	release_amp();
}

static void fail_playback(const char *why)
{
	set_error(why);
	end_session();
}

static void close_client(void)
{
	if (g_client_fd >= 0) {
		close(g_client_fd);
		g_client_fd = -1;
	}
	g_rtsp_len = 0;
	end_session();
}

static void handle_rtsp(const char *req, size_t n, const struct airplay_rtsp *r)
{
	char extra[768];
	char challenge_resp[256];
	char both[1024];
	const char *body = req + r->header_len;
	size_t body_len = n > r->header_len ? n - r->header_len : 0;
	char bodyz[8192];

	extra[0] = '\0';
	if (body_len >= sizeof bodyz)
		body_len = sizeof bodyz - 1;
	memcpy(bodyz, body, body_len);
	bodyz[body_len] = '\0';

	if (r->has_apple_challenge &&
	    apple_challenge_response(g_client_fd, r->apple_challenge,
				     challenge_resp, sizeof challenge_resp) == 0) {
		snprintf(extra, sizeof extra, "Apple-Response: %s\r\n",
			 challenge_resp);
	}

	if (strcmp(r->method, "OPTIONS") == 0) {
		snprintf(both, sizeof both,
			 "%sPublic: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, "
			 "TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER\r\n",
			 extra);
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", both, NULL);
		return;
	}
	if (strcmp(r->method, "ANNOUNCE") == 0) {
		parse_announce(bodyz);
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, NULL);
		return;
	}
	if (strcmp(r->method, "SETUP") == 0) {
		if (open_rtp() != 0) {
			rtsp_reply(g_client_fd, r->cseq, 500, "Internal Server Error",
				   extra, NULL);
			return;
		}
		snprintf(g_session, sizeof g_session, "1");
		snprintf(both, sizeof both,
			 "%sTransport: RTP/AVP/UDP;unicast;mode=record;"
			 "server_port=%d;control_port=%d;timing_port=%d\r\n"
			 "Session: %s\r\n"
			 "Audio-Jack-Status: connected; type=analog\r\n",
			 extra, g_rtp.audio_port, g_rtp.control_port,
			 g_rtp.timing_port, g_session);
		g_rtp.client_control_port = transport_int(r->transport, "control_port=");
		g_rtp.client_timing_port = transport_int(r->transport, "timing_port=");
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", both, NULL);
		return;
	}
	if (strcmp(r->method, "RECORD") == 0) {
		if (!airplay_may_take()) {
			g_playing = 0;
			write_status();
			rtsp_reply(g_client_fd, r->cseq, 453,
				   "Not Enough Bandwidth", extra, NULL);
			return;
		}
		g_playing = 1;
		g_error[0] = '\0';
		/* Publish playing=1 first so Cast/Sonos yield before we unmute. */
		write_status();
		take_amp();
		snprintf(both, sizeof both, "%sAudio-Latency: 2205\r\n", extra);
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", both, NULL);
		return;
	}
	if (strcmp(r->method, "PAUSE") == 0) {
		g_playing = 0;
		if (g_amp)
			apply_output_policy();
		write_status();
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, NULL);
		return;
	}
	if (strcmp(r->method, "FLUSH") == 0) {
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, NULL);
		return;
	}
	if (strcmp(r->method, "TEARDOWN") == 0) {
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, NULL);
		end_session();
		return;
	}
	if (strcmp(r->method, "SET_PARAMETER") == 0) {
		const char *v = strstr(bodyz, "volume:");

		if (v != NULL)
			g_volume = atof(v + 7);
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, NULL);
		return;
	}
	if (strcmp(r->method, "GET_PARAMETER") == 0) {
		char vol[64];

		snprintf(vol, sizeof vol, "volume: %.6f\r\n", g_volume);
		rtsp_reply(g_client_fd, r->cseq, 200, "OK", extra, vol);
		return;
	}
	rtsp_reply(g_client_fd, r->cseq, 400, "Bad Request", extra, NULL);
}

static int request_complete(const char *buf, size_t n, size_t *need)
{
	const char *hdr;
	size_t i;
	int clen = 0;
	const char *p;

	hdr = NULL;
	for (i = 0; i + 3 < n; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
		    buf[i + 3] == '\n') {
			hdr = buf + i + 4;
			break;
		}
	}
	if (hdr == NULL)
		return 0;
	p = buf;
	while (p < hdr) {
		if ((p == buf || p[-1] == '\n') &&
		    strncasecmp(p, "Content-Length:", 15) == 0) {
			clen = atoi(p + 15);
			break;
		}
		p++;
	}
	if (clen < 0)
		clen = 0;
	*need = (size_t)(hdr - buf) + (size_t)clen;
	return n >= *need;
}

static void client_read(void)
{
	ssize_t n;
	size_t need = 0;
	struct airplay_rtsp r;

	if (g_rtsp_len >= sizeof g_rtsp) {
		close_client();
		return;
	}
	n = recv(g_client_fd, g_rtsp + g_rtsp_len, sizeof g_rtsp - g_rtsp_len, 0);
	if (n < 0) {
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
			return;
		close_client();
		return;
	}
	if (n == 0) {
		close_client();
		return;
	}
	g_rtsp_len += (size_t)n;
	while (g_rtsp_len > 0 && request_complete(g_rtsp, g_rtsp_len, &need)) {
		if (airplay_rtsp_parse(g_rtsp, need, &r) != 0) {
			rtsp_reply(g_client_fd, 0, 400, "Bad Request", NULL, NULL);
			close_client();
			return;
		}
		handle_rtsp(g_rtsp, need, &r);
		if (g_client_fd < 0)
			return;
		memmove(g_rtsp, g_rtsp + need, g_rtsp_len - need);
		g_rtsp_len -= need;
	}
}

static void accept_client(void)
{
	int fd;
	struct sockaddr_in addr;
	socklen_t alen = sizeof addr;

	fd = accept(g_listen_fd, (struct sockaddr *)&addr, &alen);
	if (fd < 0)
		return;
	if (g_client_fd >= 0)
		close_client();
	fcntl(fd, F_SETFL, O_NONBLOCK);
	g_client_fd = fd;
	g_client_addr = addr;
	g_rtsp_len = 0;
}

static int listen_rtsp(void)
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

static void load_paths(void)
{
	snprintf(g_cfg.airplay_conf, sizeof g_cfg.airplay_conf, "%s",
		 env_or("AIRPLAY_CONF", "/jffs/pp-settings/airplay.conf"));
	snprintf(g_cfg.cast_conf, sizeof g_cfg.cast_conf, "%s",
		 env_or("CAST_CONF", "/jffs/pp-settings/cast.conf"));
	snprintf(g_cfg.status_path, sizeof g_cfg.status_path, "%s",
		 env_or("AIRPLAY_STATUS", "/var/run/zp100-airplay.status"));
	snprintf(g_cfg.pid_path, sizeof g_cfg.pid_path, "%s",
		 env_or("AIRPLAY_PIDFILE", "/var/run/zp100-airplay.pid"));
	snprintf(g_cfg.mdns_dir, sizeof g_cfg.mdns_dir, "%s",
		 env_or("AIRPLAY_MDNS_DIR", "/run/mdns.d"));
	if (snprintf(g_cfg.airplay_mdns, sizeof g_cfg.airplay_mdns,
		     "%s/airplay.service", g_cfg.mdns_dir) >=
	    (int)sizeof g_cfg.airplay_mdns)
		copy_trunc(g_cfg.airplay_mdns, sizeof g_cfg.airplay_mdns,
			   "/run/mdns.d/airplay.service");
	if (snprintf(g_cfg.raop_mdns, sizeof g_cfg.raop_mdns, "%s/raop.service",
		     g_cfg.mdns_dir) >= (int)sizeof g_cfg.raop_mdns)
		copy_trunc(g_cfg.raop_mdns, sizeof g_cfg.raop_mdns,
			   "/run/mdns.d/raop.service");
	snprintf(g_cfg.key_path, sizeof g_cfg.key_path, "%s",
		 env_or("AIRPLAY_KEY", "/jffs/pp-settings/airplay-key.pem"));
	snprintf(g_cfg.priority_path, sizeof g_cfg.priority_path, "%s",
		 env_or("PRIORITY_CONF", "/jffs/pp-settings/priority.conf"));
	snprintf(g_cfg.sendspin_path, sizeof g_cfg.sendspin_path, "%s",
		 env_or("SENDSPIN_CONF", "/jffs/pp-settings/sendspin.conf"));
	snprintf(g_cfg.zp_sock, sizeof g_cfg.zp_sock, "%s",
		 env_or("ZP100D_SOCK", "/var/run/zp100d.sock"));
	snprintf(g_cfg.cast_status, sizeof g_cfg.cast_status, "%s",
		 env_or("CAST_STATUS", "/var/run/zp100-cast.status"));
	snprintf(g_cfg.sonos_status, sizeof g_cfg.sonos_status, "%s",
		 env_or("SONOS_STATUS", "/var/run/zp100-sonos.status"));
	snprintf(g_cfg.sendspin_status, sizeof g_cfg.sendspin_status, "%s",
		 env_or("SENDSPIN_STATUS", "/var/run/zp100-sendspin.status"));
	g_cfg.port = atoi(env_or("AIRPLAY_PORT", "5000"));
	if (g_cfg.port <= 0)
		g_cfg.port = AP_PORT_DEFAULT;
}

int main(void)
{
	char last_name[AP_NAME_MAX + 1];
	long long next_housekeep = 0;
	FILE *pf;

	load_paths();
	if (!conf_enabled())
		return 0;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);

	load_name();
	load_mac();
	snprintf(last_name, sizeof last_name, "%s", g_name);
	g_error[0] = '\0';
	g_playing = 0;
	g_amp = 0;
	g_status_running = 0;
	g_volume = 0.0;
	g_saved_mute = -1;
	g_saved_input[0] = '\0';
	g_rtp.audio_fd = -1;
	g_rtp.control_fd = -1;
	g_rtp.timing_fd = -1;
	memset(&g_client_addr, 0, sizeof g_client_addr);
	alac_default_params(&g_alac);

	if (crypto_init() != 0) {
		logmsg("crypto init failed");
		set_error("crypto_failed");
		crypto_free();
		return 1;
	}
	if (write_mdns() != 0) {
		logmsg("mdns write failed");
		set_error("mdns_failed");
		remove_mdns();
		crypto_free();
		return 1;
	}
	set_error("");

	g_listen_fd = listen_rtsp();
	if (g_listen_fd < 0) {
		logmsg("listen %d failed", g_cfg.port);
		set_error("listen_failed");
		remove_mdns();
		crypto_free();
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
	logmsg("zp100-airplay listening on %d as %s", g_cfg.port, g_name);

	while (!g_stop) {
		struct pollfd pfd[6];
		int nfds = 0;
		int rc;
		int listen_i, client_i, audio_i, control_i, timing_i;
		char name_now[AP_NAME_MAX + 1];

		/*
		 * Housekeeping reads several files and asks zp100d for status;
		 * doing it per RTP packet (~126/s) starved the audio socket on
		 * the SH-4, so run it at most every AP_HOUSEKEEP_MS.
		 */
		if (now_ms() >= next_housekeep) {
			next_housekeep = now_ms() + AP_HOUSEKEEP_MS;
			if (!conf_enabled())
				break;
			poll_amp_priority();
			load_name();
			snprintf(name_now, sizeof name_now, "%s", g_name);
			if (strcmp(name_now, last_name) != 0) {
				snprintf(last_name, sizeof last_name, "%s",
					 name_now);
				(void)write_mdns();
			}
		}

		listen_i = nfds;
		pfd[nfds].fd = g_listen_fd;
		pfd[nfds].events = POLLIN;
		pfd[nfds].revents = 0;
		nfds++;
		client_i = -1;
		audio_i = -1;
		control_i = -1;
		timing_i = -1;
		if (g_client_fd >= 0) {
			client_i = nfds;
			pfd[nfds].fd = g_client_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds].revents = 0;
			nfds++;
		}
		if (g_rtp.audio_fd >= 0) {
			audio_i = nfds;
			pfd[nfds].fd = g_rtp.audio_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds].revents = 0;
			nfds++;
		}
		if (g_rtp.control_fd >= 0) {
			control_i = nfds;
			pfd[nfds].fd = g_rtp.control_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds].revents = 0;
			nfds++;
		}
		if (g_rtp.timing_fd >= 0) {
			timing_i = nfds;
			pfd[nfds].fd = g_rtp.timing_fd;
			pfd[nfds].events = POLLIN;
			pfd[nfds].revents = 0;
			nfds++;
		}

		rc = poll(pfd, (nfds_t)nfds, g_wait_owner[0] != '\0' ? 100 : 500);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[listen_i].revents & POLLIN)
			accept_client();
		if (client_i >= 0 &&
		    (pfd[client_i].revents & (POLLIN | POLLHUP | POLLERR)))
			client_read();
		if (audio_i >= 0 && (pfd[audio_i].revents & POLLIN) && g_playing) {
			int k;

			/* Drain the queue: one packet per poll() cannot keep up. */
			for (k = 0; k < 64 && g_playing && handle_rtp_audio(); k++)
				;
		}
		else if (audio_i >= 0 && (pfd[audio_i].revents & POLLIN))
			drain_udp(g_rtp.audio_fd);
		if (control_i >= 0 && (pfd[control_i].revents & POLLIN))
			handle_control();
		if (timing_i >= 0 && (pfd[timing_i].revents & POLLIN))
			handle_timing();
	}

	close_client();
	end_session();
	remove_mdns();
	g_status_running = 0;
	unlink(g_cfg.status_path);
	unlink(g_cfg.pid_path);
	if (g_listen_fd >= 0)
		close(g_listen_fd);
	crypto_free();
	return 0;
}
