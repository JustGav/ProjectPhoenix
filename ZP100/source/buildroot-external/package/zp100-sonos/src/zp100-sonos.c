/*
 * zp100-sonos.c - Project Phoenix Sonos S1 player for the Sonos ZP100.
 *
 * Answers SSDP as a ZonePlayer, serves a device description and service
 * definitions on TCP 1400, and handles SOAP control from UPnP control points:
 * AVTransport (SetAVTransportURI, Play, Pause, Stop, transport/position/media
 * info), RenderingControl (volume and mute through zp100d), DeviceProperties
 * and ZoneGroupTopology (so the player shows as a one-member zone), plus GENA
 * event subscriptions for those services.
 *
 * Playback asks the shared priority order before taking the amp, and stops
 * when a higher-ranked source becomes active. With the "null" sink a Play only
 * checks the URI is reachable and holds playing=1, as Cast and AirPlay do.
 * With a real sink it downloads a PCM WAV (up to 8 MiB) and writes it there.
 *
 * No Sonos keys or certificates are used or shipped. The official S1
 * Controller filters players by household and may not list this one.
 *
 * Settings: /jffs/pp-settings/sonos.conf (enabled=), cast.conf (shared name),
 * priority.conf. Status: /var/run/zp100-sonos.status.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "priority.h"
#include "pcm_out.h"
#include "sonos_upnp.h"

#define SN_PATH_MAX 256
#define SN_NAME_MAX 64
#define SN_URI_MAX 1024
#define SN_META_MAX 4096
#define SN_REQ_MAX 16384
#define SN_RESP_MAX 16384
#define SN_MEDIA_MAX (8 * 1024 * 1024)
#define SN_MAX_CLIENTS 6
#define SN_MAX_SUBS 12
#define SN_SUB_TIMEOUT_S 1800
#define SN_NOTIFY_EVERY_MS 60000
#define SN_YIELD_WAIT_MS 3000
#define SN_SW_VERSION "15.9-34001" /* reported version; S1 era */
#define SN_SERVER "Linux UPnP/1.0 Sonos/" SN_SW_VERSION " (ZPS1)"
#define SN_SSDP_GROUP "239.255.255.250"

/* Child exit codes */
#define SN_CHILD_OK 0
#define SN_CHILD_FETCH 2
#define SN_CHILD_URI 3
#define SN_CHILD_FORMAT 4
#define SN_CHILD_SINK 5

struct cfg {
	char conf[SN_PATH_MAX];
	char cast_conf[SN_PATH_MAX];
	char priority[SN_PATH_MAX];
	char sendspin_conf[SN_PATH_MAX];
	char status[SN_PATH_MAX];
	char pidfile[SN_PATH_MAX];
	char media[SN_PATH_MAX];
	char zp_sock[SN_PATH_MAX];
	char cast_status[SN_PATH_MAX];
	char airplay_status[SN_PATH_MAX];
	char sendspin_status[SN_PATH_MAX];
	char advertise_ip[64];
	int port;
	int ssdp_port;
};

struct client {
	int fd;
	size_t len;
	long long deadline;
	char buf[SN_REQ_MAX];
};

struct sub {
	int used;
	int svc; /* index into k_svcs */
	unsigned seq;
	long long expires;
	char sid[64];
	char host[64];
	int port;
	char path[256];
};

/* Services: name, base path, owning device (0 root, 1 MediaRenderer). */
struct svc_def {
	const char *name;
	const char *base;
	int media_renderer;
};

static const struct svc_def k_svcs[] = {
	{ "DeviceProperties", "/DeviceProperties", 0 },
	{ "ZoneGroupTopology", "/ZoneGroupTopology", 0 },
	{ "AVTransport", "/MediaRenderer/AVTransport", 1 },
	{ "RenderingControl", "/MediaRenderer/RenderingControl", 1 },
};
#define SN_NSVCS ((int)(sizeof k_svcs / sizeof k_svcs[0]))
enum { SVC_DP, SVC_ZGT, SVC_AVT, SVC_RC };

/* Action definitions for the SCPD documents: "dir:Name:StateVar" items,
 * comma separated (dir i or o). */
struct act_def {
	int svc;
	const char *name;
	const char *args;
};

static const struct act_def k_acts[] = {
	{ SVC_AVT, "SetAVTransportURI", "i:InstanceID:A_ARG_TYPE_InstanceID,i:CurrentURI:AVTransportURI,i:CurrentURIMetaData:AVTransportURIMetaData" },
	{ SVC_AVT, "Play", "i:InstanceID:A_ARG_TYPE_InstanceID,i:Speed:TransportPlaySpeed" },
	{ SVC_AVT, "Pause", "i:InstanceID:A_ARG_TYPE_InstanceID" },
	{ SVC_AVT, "Stop", "i:InstanceID:A_ARG_TYPE_InstanceID" },
	{ SVC_AVT, "GetTransportInfo", "i:InstanceID:A_ARG_TYPE_InstanceID,o:CurrentTransportState:TransportState,o:CurrentTransportStatus:TransportStatus,o:CurrentSpeed:TransportPlaySpeed" },
	{ SVC_AVT, "GetPositionInfo", "i:InstanceID:A_ARG_TYPE_InstanceID,o:Track:CurrentTrack,o:TrackDuration:CurrentTrackDuration,o:TrackMetaData:CurrentTrackMetaData,o:TrackURI:CurrentTrackURI,o:RelTime:RelativeTimePosition,o:AbsTime:AbsoluteTimePosition,o:RelCount:RelativeCounterPosition,o:AbsCount:AbsoluteCounterPosition" },
	{ SVC_AVT, "GetMediaInfo", "i:InstanceID:A_ARG_TYPE_InstanceID,o:NrTracks:NumberOfTracks,o:MediaDuration:CurrentMediaDuration,o:CurrentURI:AVTransportURI,o:CurrentURIMetaData:AVTransportURIMetaData,o:NextURI:NextAVTransportURI,o:NextURIMetaData:NextAVTransportURIMetaData,o:PlayMedium:PlaybackStorageMedium,o:RecordMedium:RecordStorageMedium,o:WriteStatus:RecordMediumWriteStatus" },
	{ SVC_AVT, "GetTransportSettings", "i:InstanceID:A_ARG_TYPE_InstanceID,o:PlayMode:CurrentPlayMode,o:RecQualityMode:CurrentRecordQualityMode" },
	{ SVC_RC, "GetVolume", "i:InstanceID:A_ARG_TYPE_InstanceID,i:Channel:A_ARG_TYPE_Channel,o:CurrentVolume:Volume" },
	{ SVC_RC, "SetVolume", "i:InstanceID:A_ARG_TYPE_InstanceID,i:Channel:A_ARG_TYPE_Channel,i:DesiredVolume:Volume" },
	{ SVC_RC, "GetMute", "i:InstanceID:A_ARG_TYPE_InstanceID,i:Channel:A_ARG_TYPE_Channel,o:CurrentMute:Mute" },
	{ SVC_RC, "SetMute", "i:InstanceID:A_ARG_TYPE_InstanceID,i:Channel:A_ARG_TYPE_Channel,i:DesiredMute:Mute" },
	{ SVC_DP, "GetZoneAttributes", "o:CurrentZoneName:ZoneName,o:CurrentIcon:Icon,o:CurrentConfiguration:Configuration" },
	{ SVC_DP, "GetZoneInfo", "o:SerialNumber:SerialNumber,o:SoftwareVersion:SoftwareVersion,o:DisplaySoftwareVersion:DisplaySoftwareVersion,o:HardwareVersion:HardwareVersion,o:IPAddress:IPAddress,o:MACAddress:MACAddress,o:CopyrightInfo:CopyrightInfo,o:ExtraInfo:ExtraInfo,o:HTAudioIn:HTAudioIn,o:Flags:Flags" },
	{ SVC_DP, "GetLEDState", "o:CurrentLEDState:LEDState" },
	{ SVC_DP, "GetHouseholdID", "o:CurrentHouseholdID:HouseholdID" },
	{ SVC_ZGT, "GetZoneGroupState", "o:ZoneGroupState:ZoneGroupState" },
	{ SVC_ZGT, "GetZoneGroupAttributes", "o:CurrentZoneGroupName:ZoneGroupName,o:CurrentZoneGroupID:ZoneGroupID,o:CurrentZonePlayerUUIDsInGroup:ZonePlayerUUIDsInGroup,o:CurrentMuseHouseholdId:MuseHouseholdId" },
};
#define SN_NACTS ((int)(sizeof k_acts / sizeof k_acts[0]))

static struct cfg g_cfg;
static volatile sig_atomic_t g_stop;
static char g_name[SN_NAME_MAX + 1];
static char g_mac[18];          /* 00:0e:58:... */
static char g_udn[40];          /* RINCON_000E58xxxxxx01400 */
static char g_serial[24];       /* 00-0E-58-xx-xx-xx (serial number, before ":0") */
static char g_error[64];
static char g_transport[24] = "NO_MEDIA_PRESENT";
static char g_uri[SN_URI_MAX];
static char g_meta[SN_META_MAX];
static int g_playing;
static int g_amp;
static int g_status_running;
static int g_saved_mute = -1;
static char g_saved_input[16];
static char g_wait_owner[16];
static long long g_wait_deadline_ms;
static pid_t g_child;
static int g_child_null_sink;
static int g_child_stopped;
static unsigned g_bootseq = 1;
static struct client g_clients[SN_MAX_CLIENTS];
static struct sub g_subs[SN_MAX_SUBS];
static unsigned g_sid_counter;

/* ------------------------------------------------------------------ util */

/* snprintf without -Wformat-truncation noise: output here is bounded on purpose. */
static int sfmt(char *buf, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int sfmt(char *buf, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(buf, n, fmt, ap);
	va_end(ap);
	return r;
}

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

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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

static int mkdir_parent(const char *path)
{
	char dir[SN_PATH_MAX];
	char *p;

	copy_trunc(dir, sizeof dir, path);
	p = strrchr(dir, '/');
	if (p == NULL || p == dir)
		return 0;
	*p = '\0';
	for (p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(dir, 0755);
			*p = '/';
		}
	}
	if (mkdir(dir, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static int write_file(const char *path, const char *data)
{
	char tmp[SN_PATH_MAX + 8];
	FILE *fp;

	if (sfmt(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
		return -1;
	(void)mkdir_parent(path);
	fp = fopen(tmp, "w");
	if (fp == NULL)
		return -1;
	if (fputs(data, fp) < 0) {
		fclose(fp);
		unlink(tmp);
		return -1;
	}
	if (fclose(fp) != 0 || rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int read_kv_file(const char *path, const char *key, char *out, size_t outsz)
{
	FILE *fp;
	char line[512];
	size_t klen = strlen(key);

	out[0] = '\0';
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	while (fgets(line, sizeof line, fp) != NULL) {
		char *nl = strchr(line, '\n');

		if (nl != NULL)
			*nl = '\0';
		if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
			copy_trunc(out, outsz, line + klen + 1);
			fclose(fp);
			return 0;
		}
	}
	fclose(fp);
	return -1;
}

static int status_playing(const char *path)
{
	char v[8];

	return read_kv_file(path, "playing", v, sizeof v) == 0 && strcmp(v, "1") == 0;
}

static void write_status(void)
{
	char buf[256];

	sfmt(buf, sizeof buf, "running=%d\nplaying=%d\nerror=%s\ntransport=%s\n",
		 g_status_running ? 1 : 0, g_playing ? 1 : 0, g_error, g_transport);
	(void)write_file(g_cfg.status, buf);
}

static void set_error(const char *msg)
{
	copy_trunc(g_error, sizeof g_error, msg != NULL ? msg : "");
	write_status();
}

static int conf_enabled(void)
{
	char v[8];

	return read_kv_file(g_cfg.conf, "enabled", v, sizeof v) == 0 && strcmp(v, "1") == 0;
}

static void load_name(char *out, size_t outsz)
{
	char v[SN_NAME_MAX + 8];

	copy_trunc(out, outsz, "Project Phoenix");
	if (read_kv_file(g_cfg.cast_conf, "name", v, sizeof v) == 0 && v[0] != '\0')
		copy_trunc(out, outsz, v);
}

static void load_order(char *order, size_t ordersz)
{
	if (read_kv_file(g_cfg.priority, "order", order, ordersz) == 0 && order[0] != '\0')
		return;
	if (read_kv_file("/etc/priority.conf", "order", order, ordersz) == 0 && order[0] != '\0')
		return;
	copy_trunc(order, ordersz, "sendspin,airplay,cast,sonos,linein");
}

static void load_sink(char *sink, size_t sinksz)
{
	pcm_out_sink(sink, sinksz);
	pcm_out_resolve(sink, sinksz);
}

static int sink_is_null(void)
{
	char sink[SN_PATH_MAX];

	load_sink(sink, sizeof sink);
	return strcmp(sink, "null") == 0;
}

static void load_mac(void)
{
	static const char *const paths[] = {
		"/sys/class/net/eth0/address", "/sys/class/net/wlan0/address", NULL
	};
	char line[64];
	char hex[13];
	int i, j;
	size_t k;

	copy_trunc(g_mac, sizeof g_mac, env_or("SONOS_MAC", "00:0e:58:00:00:01"));
	for (i = 0; getenv("SONOS_MAC") == NULL && paths[i] != NULL; i++) {
		FILE *fp = fopen(paths[i], "r");

		if (fp == NULL)
			continue;
		if (fgets(line, sizeof line, fp) != NULL && strlen(line) >= 17) {
			line[17] = '\0';
			copy_trunc(g_mac, sizeof g_mac, line);
		}
		fclose(fp);
		break;
	}
	for (j = 0, k = 0; g_mac[k] != '\0' && j < 12; k++) {
		char c = g_mac[k];

		if (c == ':')
			continue;
		if (c >= 'a' && c <= 'f')
			c = (char)(c - 'a' + 'A');
		hex[j++] = c;
	}
	hex[j] = '\0';
	sfmt(g_udn, sizeof g_udn, "RINCON_%s01400", hex);
	for (j = 0, k = 0; hex[k] != '\0' && j + 3 < (int)sizeof g_serial; k++) {
		if (k > 0 && k % 2 == 0)
			g_serial[j++] = '-';
		g_serial[j++] = hex[k];
	}
	g_serial[j] = '\0';
}

/* --------------------------------------------------------------- zp100d */

static int zp100d_req(const char *req, char *out, size_t outsz)
{
	struct sockaddr_un sa;
	ssize_t n;
	size_t got = 0;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	copy_trunc(sa.sun_path, sizeof sa.sun_path, g_cfg.zp_sock);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    write(fd, req, strlen(req)) < 0) {
		close(fd);
		return -1;
	}
	while (out != NULL && got + 1 < outsz) {
		struct pollfd p = { fd, POLLIN, 0 };

		if (poll(&p, 1, 1000) <= 0)
			break;
		n = read(fd, out + got, outsz - 1 - got);
		if (n <= 0)
			break;
		got += (size_t)n;
		if (memchr(out, '\n', got) != NULL)
			break;
	}
	if (out != NULL)
		out[got] = '\0';
	close(fd);
	return (out == NULL || got > 0) ? 0 : -1;
}

static void zp100d_cmd(const char *cmd)
{
	char req[64];
	char resp[256];

	sfmt(req, sizeof req, "%s\n", cmd);
	(void)zp100d_req(req, resp, sizeof resp);
}

static int zp100d_status(char *json, size_t jsonsz)
{
	return zp100d_req("status\n", json, jsonsz);
}

static int json_true(const char *json, const char *key)
{
	char pat[64];

	sfmt(pat, sizeof pat, "\"%s\":true", key);
	return strstr(json, pat) != NULL;
}

static int json_int(const char *json, const char *key, int dflt)
{
	char pat[64];
	const char *p;

	sfmt(pat, sizeof pat, "\"%s\":", key);
	p = strstr(json, pat);
	if (p == NULL)
		return dflt;
	p += strlen(pat);
	if (*p != '-' && (*p < '0' || *p > '9'))
		return dflt;
	return atoi(p);
}

static int json_str_eq(const char *json, const char *key, const char *want)
{
	char pat[80];
	const char *p;

	sfmt(pat, sizeof pat, "\"%s\":\"", key);
	p = strstr(json, pat);
	if (p == NULL)
		return 0;
	p += strlen(pat);
	return strncmp(p, want, strlen(want)) == 0 && p[strlen(want)] == '"';
}

static int hw_volume(void)
{
	char json[1536];

	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_int(json, "volume", 0);
}

static int hw_mute(void)
{
	char json[1536];

	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_true(json, "mute");
}

/* ------------------------------------------------------------- priority */

static int zp_linein_active(void)
{
	char json[1536];

	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_true(json, "linein_connected") && json_str_eq(json, "input", "linein");
}

static int zp_sendspin_active(void)
{
	char json[1536];

	if (status_playing(g_cfg.sendspin_status))
		return 1;
	if (g_amp)
		return 0;
	if (zp100d_status(json, sizeof json) != 0)
		return 0;
	return json_true(json, "playing") && json_str_eq(json, "input_playing", "sendspin");
}

static void consider_owner(const char *order, const char *name, int active, int *best,
			   const char **pick)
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
	char order[96];
	int best = 99;
	const char *pick = "";

	load_order(order, sizeof order);
	consider_owner(order, "linein", zp_linein_active(), &best, &pick);
	consider_owner(order, "sendspin", zp_sendspin_active(), &best, &pick);
	consider_owner(order, "airplay", status_playing(g_cfg.airplay_status), &best, &pick);
	consider_owner(order, "cast", status_playing(g_cfg.cast_status), &best, &pick);
	consider_owner(order, "sonos", g_amp, &best, &pick);
	if (pick[0] != '\0')
		copy_trunc(owner, ownersz, pick);
	else
		copy_trunc(owner, ownersz, g_amp ? "sonos" : "");
}

static int sonos_may_take(void)
{
	char order[96];
	char owner[16];

	load_order(order, sizeof order);
	current_owner(owner, sizeof owner);
	if (strcmp(owner, "sonos") == 0)
		return 1;
	return priority_may_take(order, owner, "sonos");
}

static const char *owner_status_path(const char *owner)
{
	if (strcmp(owner, "cast") == 0)
		return g_cfg.cast_status;
	if (strcmp(owner, "airplay") == 0)
		return g_cfg.airplay_status;
	return NULL;
}

static void apply_output_policy(void)
{
	if (g_wait_owner[0] != '\0') {
		zp100d_cmd("set_mute 1"); /* previous owner still writing the sink */
		return;
	}
	zp100d_cmd(g_playing && !sink_is_null() ? "set_mute 0" : "set_mute 1");
}

static void save_amp_state(void)
{
	char json[1536];

	g_saved_mute = 0;
	g_saved_input[0] = '\0';
	if (zp100d_status(json, sizeof json) != 0)
		return;
	g_saved_mute = json_true(json, "mute") ? 1 : 0;
	copy_trunc(g_saved_input, sizeof g_saved_input,
		   json_str_eq(json, "input", "linein") ? "linein" : "sendspin");
}

static void take_amp(void)
{
	char owner[16];

	if (!g_amp)
		save_amp_state();
	current_owner(owner, sizeof owner);
	if (strcmp(owner, "sendspin") == 0) {
		zp100d_cmd("audio_active 0");
	} else if (strcmp(owner, "cast") == 0 || strcmp(owner, "airplay") == 0 ||
		   strcmp(owner, "linein") == 0) {
		zp100d_cmd("set_mute 1");
		zp100d_cmd("audio_active 0");
		if (owner_status_path(owner) != NULL) {
			/* Cast/AirPlay stop once they see our playing=1. */
			copy_trunc(g_wait_owner, sizeof g_wait_owner, owner);
			g_wait_deadline_ms = now_ms() + SN_YIELD_WAIT_MS;
		}
	}
	if ((g_playing && !sink_is_null()) || strcmp(owner, "linein") == 0)
		zp100d_cmd("set_input sendspin");
	apply_output_policy();
	zp100d_cmd("audio_active 1");
	g_amp = 1;
}

static void release_amp(void)
{
	if (g_amp) {
		zp100d_cmd("audio_active 0");
		if (g_saved_input[0] != '\0') {
			char cmd[32];

			sfmt(cmd, sizeof cmd, "set_input %s", g_saved_input);
			zp100d_cmd(cmd);
		}
		if (g_saved_mute >= 0)
			zp100d_cmd(g_saved_mute ? "set_mute 1" : "set_mute 0");
	}
	g_amp = 0;
	g_saved_mute = -1;
	g_saved_input[0] = '\0';
	g_wait_owner[0] = '\0';
}

/* --------------------------------------------------------------- network */

static int local_ip_towards(const struct sockaddr_in *peer, char *out, size_t outsz)
{
	struct sockaddr_in me;
	socklen_t len = sizeof me;
	int fd;

	if (g_cfg.advertise_ip[0] != '\0') {
		copy_trunc(out, outsz, g_cfg.advertise_ip);
		return 0;
	}
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (const struct sockaddr *)peer, sizeof *peer) != 0 ||
	    getsockname(fd, (struct sockaddr *)&me, &len) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (inet_ntop(AF_INET, &me.sin_addr, out, (socklen_t)outsz) == NULL)
		return -1;
	return 0;
}

static int default_ip(char *out, size_t outsz)
{
	struct sockaddr_in g;

	memset(&g, 0, sizeof g);
	g.sin_family = AF_INET;
	g.sin_port = htons(1900);
	inet_pton(AF_INET, SN_SSDP_GROUP, &g.sin_addr);
	return local_ip_towards(&g, out, outsz);
}

static int send_all(int fd, const char *buf, size_t n)
{
	while (n > 0) {
		ssize_t w = send(fd, buf, n, MSG_NOSIGNAL);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				struct pollfd p = { fd, POLLOUT, 0 };

				if (poll(&p, 1, 2000) <= 0)
					return -1;
				continue;
			}
			return -1;
		}
		buf += w;
		n -= (size_t)w;
	}
	return 0;
}

static int connect_timeout(const char *host, int port, int timeout_ms)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	char portstr[8];
	int fd = -1;
	int flags;

	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	sfmt(portstr, sizeof portstr, "%d", port);
	if (getaddrinfo(host, portstr, &hints, &res) != 0 || res == NULL)
		return -1;
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		goto out;
	flags = fcntl(fd, F_GETFL, 0);
	(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
		struct pollfd p = { fd, POLLOUT, 0 };
		int err = 0;
		socklen_t el = sizeof err;

		if (errno != EINPROGRESS || poll(&p, 1, timeout_ms) <= 0 ||
		    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
			close(fd);
			fd = -1;
			goto out;
		}
	}
	(void)fcntl(fd, F_SETFL, flags);
out:
	freeaddrinfo(res);
	return fd;
}

/* ------------------------------------------------------------- documents */

static void zone_group_state(char *out, size_t outsz)
{
	char ip[64] = "0.0.0.0";
	char name[SN_NAME_MAX * 6 + 1];

	(void)default_ip(ip, sizeof ip);
	sonos_xml_escape(g_name, name, sizeof name);
	sfmt(out, outsz,
		 "<ZoneGroupState><ZoneGroups><ZoneGroup Coordinator=\"%s\" ID=\"%s:1\">"
		 "<ZoneGroupMember UUID=\"%s\" Location=\"http://%s:%d/xml/device_description.xml\" "
		 "ZoneName=\"%s\" Icon=\"x-rincon-roomicon:living\" Configuration=\"1\" "
		 "SoftwareVersion=\"%s\" MinCompatibleVersion=\"14.0-00000\" "
		 "LegacyCompatibleVersion=\"14.0-00000\" BootSeq=\"%u\" WirelessMode=\"0\" "
		 "HasConfiguredSSID=\"0\" ChannelFreq=\"2412\" BehindWifiExtender=\"0\" "
		 "WifiEnabled=\"1\" Orientation=\"0\" SecureRegState=\"3\" IdleState=\"%d\" "
		 "MoreInfo=\"\"/></ZoneGroup></ZoneGroups><VanishedDevices></VanishedDevices>"
		 "</ZoneGroupState>",
		 g_udn, g_udn, g_udn, ip, g_cfg.port, name, SN_SW_VERSION, g_bootseq,
		 g_playing ? 0 : 1);
}

static size_t service_list(char *out, size_t outsz, int media_renderer)
{
	size_t o = 0;
	int i;

	for (i = 0; i < SN_NSVCS; i++) {
		int n;

		if (k_svcs[i].media_renderer != media_renderer)
			continue;
		n = sfmt(out + o, outsz - o,
			     "<service><serviceType>urn:schemas-upnp-org:service:%s:1</serviceType>"
			     "<serviceId>urn:upnp-org:serviceId:%s</serviceId>"
			     "<controlURL>%s/Control</controlURL><eventSubURL>%s/Event</eventSubURL>"
			     "<SCPDURL>/xml/%s1.xml</SCPDURL></service>",
			     k_svcs[i].name, k_svcs[i].name, k_svcs[i].base, k_svcs[i].base,
			     k_svcs[i].name);
		if (n < 0 || (size_t)n >= outsz - o)
			break;
		o += (size_t)n;
	}
	return o;
}

static void device_description(char *out, size_t outsz)
{
	char name[SN_NAME_MAX * 6 + 1];
	char root_svcs[2048];
	char mr_svcs[2048];

	sonos_xml_escape(g_name, name, sizeof name);
	service_list(root_svcs, sizeof root_svcs, 0);
	service_list(mr_svcs, sizeof mr_svcs, 1);
	sfmt(out, outsz,
		 "<?xml version=\"1.0\" encoding=\"utf-8\" ?>\n"
		 "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
		 "<specVersion><major>1</major><minor>0</minor></specVersion>"
		 "<device><deviceType>urn:schemas-upnp-org:device:ZonePlayer:1</deviceType>"
		 "<friendlyName>%s - ZP100</friendlyName>"
		 "<manufacturer>Sonos, Inc.</manufacturer>"
		 "<manufacturerURL>http://www.sonos.com</manufacturerURL>"
		 "<modelNumber>ZP100</modelNumber>"
		 "<modelDescription>Project Phoenix ZP100 (unofficial firmware)</modelDescription>"
		 "<modelName>Sonos ZP100</modelName>"
		 "<softwareVersion>%s</softwareVersion><hardwareVersion>1.1.1.1-1</hardwareVersion>"
		 "<serialNum>%s:0</serialNum><UDN>uuid:%s</UDN>"
		 "<roomName>%s</roomName><displayName>ZP100</displayName><zoneType>2</zoneType>"
		 "<serviceList>%s</serviceList>"
		 "<deviceList><device>"
		 "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
		 "<friendlyName>%s - ZP100 Media Renderer</friendlyName>"
		 "<manufacturer>Sonos, Inc.</manufacturer><modelNumber>ZP100</modelNumber>"
		 "<modelName>Sonos ZP100</modelName><UDN>uuid:%s_MR</UDN>"
		 "<serviceList>%s</serviceList></device></deviceList>"
		 "</device></root>\n",
		 name, SN_SW_VERSION, g_serial, g_udn, name, root_svcs, name, g_udn, mr_svcs);
}

static const char *var_type(const char *var)
{
	if (strcmp(var, "Volume") == 0)
		return "ui2";
	if (strcmp(var, "Mute") == 0)
		return "boolean";
	if (strcmp(var, "A_ARG_TYPE_InstanceID") == 0 || strcmp(var, "NumberOfTracks") == 0 ||
	    strcmp(var, "CurrentTrack") == 0)
		return "ui4";
	if (strcmp(var, "RelativeCounterPosition") == 0 || strcmp(var, "AbsoluteCounterPosition") == 0)
		return "i4";
	return "string";
}

/* Append s to out at *o (bounded). */
static void cat(char *out, size_t outsz, size_t *o, const char *s)
{
	size_t n = strlen(s);

	if (*o + n >= outsz)
		n = outsz - 1 - *o;
	memcpy(out + *o, s, n);
	*o += n;
	out[*o] = '\0';
}

static void scpd(int svc, char *out, size_t outsz)
{
	char vars[48][48];
	int nvars = 0;
	size_t o = 0;
	char tmp[256];
	int i, k;

	out[0] = '\0';
	cat(out, outsz, &o, "<?xml version=\"1.0\" encoding=\"utf-8\" ?>\n"
			    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
			    "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>");
	for (i = 0; i < SN_NACTS; i++) {
		const char *p;

		if (k_acts[i].svc != svc)
			continue;
		sfmt(tmp, sizeof tmp, "<action><name>%s</name><argumentList>", k_acts[i].name);
		cat(out, outsz, &o, tmp);
		p = k_acts[i].args;
		while (*p != '\0') {
			char item[128];
			char *f1;
			char *f2;
			const char *end = strchr(p, ',');
			size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

			if (len >= sizeof item)
				len = sizeof item - 1;
			memcpy(item, p, len);
			item[len] = '\0';
			p += len + (end != NULL ? 1 : 0);
			f1 = strchr(item, ':');
			f2 = f1 != NULL ? strchr(f1 + 1, ':') : NULL;
			if (f2 == NULL)
				continue;
			*f1++ = '\0';
			*f2++ = '\0';
			sfmt(tmp, sizeof tmp,
				 "<argument><name>%s</name><direction>%s</direction>"
				 "<relatedStateVariable>%s</relatedStateVariable></argument>",
				 f1, item[0] == 'o' ? "out" : "in", f2);
			cat(out, outsz, &o, tmp);
			for (k = 0; k < nvars && strcmp(vars[k], f2) != 0; k++)
				;
			if (k == nvars && nvars < 48)
				copy_trunc(vars[nvars++], sizeof vars[0], f2);
		}
		cat(out, outsz, &o, "</argumentList></action>");
	}
	cat(out, outsz, &o, "</actionList><serviceStateTable>");
	if (svc == SVC_AVT || svc == SVC_RC) {
		cat(out, outsz, &o, "<stateVariable sendEvents=\"yes\"><name>LastChange</name>"
				    "<dataType>string</dataType></stateVariable>");
	}
	for (k = 0; k < nvars; k++) {
		sfmt(tmp, sizeof tmp,
			 "<stateVariable sendEvents=\"%s\"><name>%s</name><dataType>%s</dataType></stateVariable>",
			 (svc == SVC_ZGT && strcmp(vars[k], "ZoneGroupState") == 0) ||
				 (svc == SVC_DP && strcmp(vars[k], "ZoneName") == 0) ? "yes" : "no",
			 vars[k], var_type(vars[k]));
		cat(out, outsz, &o, tmp);
	}
	cat(out, outsz, &o, "</serviceStateTable></scpd>\n");
}

/* ---------------------------------------------------------------- events */

static void lastchange_avt(char *out, size_t outsz)
{
	char inner[SN_URI_MAX * 3 + 512];
	char uri[SN_URI_MAX * 6];

	sonos_xml_escape(g_uri, uri, sizeof uri);
	sfmt(inner, sizeof inner,
		 "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">"
		 "<TransportState val=\"%s\"/><CurrentPlayMode val=\"NORMAL\"/>"
		 "<NumberOfTracks val=\"%d\"/><CurrentTrack val=\"%d\"/>"
		 "<CurrentTrackURI val=\"%s\"/><AVTransportURI val=\"%s\"/>"
		 "</InstanceID></Event>",
		 g_transport, g_uri[0] ? 1 : 0, g_uri[0] ? 1 : 0, uri, uri);
	sonos_xml_escape(inner, out, outsz);
}

static void lastchange_rc(char *out, size_t outsz)
{
	char inner[512];

	sfmt(inner, sizeof inner,
		 "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\">"
		 "<Volume channel=\"Master\" val=\"%d\"/><Mute channel=\"Master\" val=\"%d\"/>"
		 "</InstanceID></Event>",
		 hw_volume(), hw_mute());
	sonos_xml_escape(inner, out, outsz);
}

static void event_body(int svc, char *out, size_t outsz)
{
	static char val[SN_RESP_MAX];
	char zgs[4096];
	char name[SN_NAME_MAX * 6 + 1];

	val[0] = '\0';
	switch (svc) {
	case SVC_AVT:
		lastchange_avt(val, sizeof val);
		sfmt(out, outsz, "<e:property><LastChange>%s</LastChange></e:property>", val);
		break;
	case SVC_RC:
		lastchange_rc(val, sizeof val);
		sfmt(out, outsz, "<e:property><LastChange>%s</LastChange></e:property>", val);
		break;
	case SVC_ZGT:
		zone_group_state(zgs, sizeof zgs);
		sonos_xml_escape(zgs, val, sizeof val);
		sfmt(out, outsz, "<e:property><ZoneGroupState>%s</ZoneGroupState></e:property>", val);
		break;
	default:
		sonos_xml_escape(g_name, name, sizeof name);
		sfmt(out, outsz, "<e:property><ZoneName>%s</ZoneName></e:property>", name);
		break;
	}
}

static void send_event(struct sub *s)
{
	static char props[SN_RESP_MAX];
	static char msg[SN_RESP_MAX + 1024];
	char body_hdr[64] = "<?xml version=\"1.0\"?>";
	int fd;
	int n;
	size_t blen;

	event_body(s->svc, props, sizeof props);
	blen = strlen(body_hdr) + strlen(props) +
	       strlen("<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\"></e:propertyset>");
	n = sfmt(msg, sizeof msg,
		     "NOTIFY %s HTTP/1.1\r\nHOST: %s:%d\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
		     "NT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %s\r\nSEQ: %u\r\n"
		     "CONTENT-LENGTH: %zu\r\nConnection: close\r\n\r\n"
		     "%s<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">%s</e:propertyset>",
		     s->path, s->host, s->port, s->sid, s->seq, blen, body_hdr, props);
	if (n < 0 || (size_t)n >= sizeof msg)
		return;
	s->seq++;
	fd = connect_timeout(s->host, s->port, 500);
	if (fd < 0)
		return;
	(void)send_all(fd, msg, (size_t)n);
	close(fd);
}

static void notify_svc(int svc)
{
	long long now = now_ms();
	int i;

	for (i = 0; i < SN_MAX_SUBS; i++) {
		if (!g_subs[i].used)
			continue;
		if (g_subs[i].expires < now) {
			g_subs[i].used = 0;
			continue;
		}
		if (g_subs[i].svc == svc)
			send_event(&g_subs[i]);
	}
}

static void set_transport(const char *state)
{
	if (strcmp(g_transport, state) == 0)
		return;
	copy_trunc(g_transport, sizeof g_transport, state);
	write_status();
	notify_svc(SVC_AVT);
	notify_svc(SVC_ZGT); /* IdleState */
}

/* -------------------------------------------------------------- playback */

static int parse_http_url(const char *url, char *host, size_t hostsz, int *port, char *path,
			  size_t pathsz)
{
	const char *p;
	const char *slash;
	const char *colon;
	size_t hl;

	if (strncmp(url, "http://", 7) != 0)
		return -1;
	p = url + 7;
	slash = strchr(p, '/');
	hl = slash != NULL ? (size_t)(slash - p) : strlen(p);
	colon = memchr(p, ':', hl);
	*port = 80;
	if (colon != NULL) {
		*port = atoi(colon + 1);
		hl = (size_t)(colon - p);
	}
	if (hl == 0 || hl >= hostsz || *port <= 0 || *port > 65535)
		return -1;
	memcpy(host, p, hl);
	host[hl] = '\0';
	copy_trunc(path, pathsz, slash != NULL ? slash : "/");
	return 0;
}

/* GET url; on 200 return the socket positioned after the headers. */
static int http_open(const char *url_in)
{
	char url[SN_URI_MAX];
	int hop;

	copy_trunc(url, sizeof url, url_in);
	for (hop = 0; hop < 4; hop++) {
		char host[256];
		char path[SN_URI_MAX];
		char req[SN_URI_MAX + 512];
		char hdr[4096];
		size_t got = 0;
		int port;
		int fd;
		int code;

		if (parse_http_url(url, host, sizeof host, &port, path, sizeof path) != 0)
			return -1;
		fd = connect_timeout(host, port, 10000);
		if (fd < 0)
			return -1;
		sfmt(req, sizeof req,
			 "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: zp100-sonos\r\n"
			 "Icy-MetaData: 0\r\nConnection: close\r\n\r\n", path, host);
		if (send_all(fd, req, strlen(req)) != 0) {
			close(fd);
			return -1;
		}
		/* Read one byte at a time up to the blank line so the body stays unread. */
		while (got + 1 < sizeof hdr) {
			struct pollfd pf = { fd, POLLIN, 0 };
			ssize_t r;

			if (poll(&pf, 1, 10000) <= 0)
				break;
			r = read(fd, hdr + got, 1);
			if (r <= 0)
				break;
			got++;
			hdr[got] = '\0';
			if (got >= 4 && strcmp(hdr + got - 4, "\r\n\r\n") == 0)
				break;
		}
		hdr[got] = '\0';
		if (sscanf(hdr, "%*s %d", &code) != 1 && strncmp(hdr, "ICY 200", 7) != 0) {
			close(fd);
			return -1;
		}
		if (strncmp(hdr, "ICY 200", 7) == 0 || code == 200)
			return fd;
		close(fd);
		if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
			char *loc = strcasestr(hdr, "\nLocation:");
			char *e;

			if (loc == NULL)
				return -1;
			loc += 10;
			while (*loc == ' ')
				loc++;
			e = strpbrk(loc, "\r\n");
			if (e != NULL)
				*e = '\0';
			copy_trunc(url, sizeof url, loc);
			continue;
		}
		return -1;
	}
	return -1;
}

static uint32_t le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t le16(const unsigned char *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

/* Play a PCM WAV file to sink, paced at its byte rate. */
static int play_wav(const char *media, const char *sink)
{
	unsigned char h[12];
	unsigned char ch[8];
	unsigned char buf[4096];
	uint32_t rate = 0;
	uint32_t bps;
	uint16_t chans = 0;
	uint16_t bits = 0;
	long data_len = -1;
	FILE *in;
	struct pcm_out out;

	in = fopen(media, "rb");
	if (in == NULL)
		return SN_CHILD_FETCH;
	if (fread(h, 1, 12, in) != 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) {
		fclose(in);
		return SN_CHILD_FORMAT;
	}
	while (fread(ch, 1, 8, in) == 8) {
		uint32_t len = le32(ch + 4);

		if (memcmp(ch, "fmt ", 4) == 0 && len >= 16) {
			unsigned char f[16];

			if (fread(f, 1, 16, in) != 16)
				break;
			if (le16(f) != 1) {
				fclose(in);
				return SN_CHILD_FORMAT;
			}
			chans = le16(f + 2);
			rate = le32(f + 4);
			bits = le16(f + 14);
			if (len > 16 && fseek(in, (long)(len - 16 + (len & 1)), SEEK_CUR) != 0)
				break;
		} else if (memcmp(ch, "data", 4) == 0) {
			data_len = (long)len;
			break;
		} else if (fseek(in, (long)(len + (len & 1)), SEEK_CUR) != 0) {
			break;
		}
	}
	if (data_len < 0 || rate == 0 || chans == 0 || (bits != 16 && bits != 24 && bits != 8)) {
		fclose(in);
		return SN_CHILD_FORMAT;
	}
	if (pcm_out_open(&out, sink, 1) != 0) {
		fclose(in);
		return SN_CHILD_SINK;
	}
	bps = rate * chans * (bits / 8u);
	while (data_len > 0) {
		size_t want = sizeof buf;
		size_t n;
		struct timespec ts;
		unsigned long long ns;

		if ((long)want > data_len)
			want = (size_t)data_len;
		n = fread(buf, 1, want, in);
		if (n == 0)
			break;
		if (pcm_out_write(&out, buf, n, rate, chans, bits) != 0) {
			fclose(in);
			pcm_out_close(&out);
			return SN_CHILD_SINK;
		}
		data_len -= (long)n;
		if (!pcm_out_paced(&out))
			continue; /* the DSP device blocks at its own rate */
		ns = (n * 1000000000ull) / bps;
		ts.tv_sec = (time_t)(ns / 1000000000ull);
		ts.tv_nsec = (long)(ns % 1000000000ull);
		while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
			;
	}
	fclose(in);
	pcm_out_close(&out);
	return SN_CHILD_OK;
}

static void normalise_uri(const char *in, char *out, size_t outsz)
{
	if (strncmp(in, "x-rincon-mp3radio://", 20) == 0) {
		sfmt(out, outsz, "http://%s", in + 20);
		return;
	}
	if (strncmp(in, "aac://", 6) == 0) {
		sfmt(out, outsz, "http://%s", in + 6);
		return;
	}
	copy_trunc(out, outsz, in);
}

static void child_main(const char *uri, int null_sink)
{
	char url[SN_URI_MAX];
	char sink[SN_PATH_MAX];
	unsigned char buf[4096];
	long total = 0;
	int fd;
	FILE *out;

	signal(SIGTERM, SIG_DFL);
	normalise_uri(uri, url, sizeof url);
	if (strncmp(url, "http://", 7) != 0)
		_exit(SN_CHILD_URI);
	fd = http_open(url);
	if (fd < 0)
		_exit(SN_CHILD_FETCH);
	if (null_sink) {
		/* No hardware output yet: proving the stream answers is enough. */
		struct pollfd p = { fd, POLLIN, 0 };

		if (poll(&p, 1, 10000) <= 0 || read(fd, buf, sizeof buf) <= 0)
			_exit(SN_CHILD_FETCH);
		close(fd);
		_exit(SN_CHILD_OK);
	}
	out = fopen(g_cfg.media, "wb");
	if (out == NULL)
		_exit(SN_CHILD_FETCH);
	for (;;) {
		struct pollfd p = { fd, POLLIN, 0 };
		ssize_t n;

		if (poll(&p, 1, 15000) <= 0)
			break;
		n = read(fd, buf, sizeof buf);
		if (n <= 0)
			break;
		total += n;
		if (total > SN_MEDIA_MAX || fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
			fclose(out);
			unlink(g_cfg.media);
			_exit(SN_CHILD_FORMAT); /* too big: a stream, not a file */
		}
	}
	close(fd);
	fclose(out);
	load_sink(sink, sizeof sink);
	{
		int rc = play_wav(g_cfg.media, sink);

		unlink(g_cfg.media);
		_exit(rc);
	}
}

static void kill_child(void)
{
	int waited;

	if (g_child <= 0)
		return;
	(void)kill(g_child, SIGCONT);
	(void)kill(g_child, SIGTERM);
	for (waited = 0; waited < 1000; waited += 50) {
		if (waitpid(g_child, NULL, WNOHANG) == g_child)
			break;
		(void)poll(NULL, 0, 50);
	}
	if (waited >= 1000) {
		(void)kill(g_child, SIGKILL);
		(void)waitpid(g_child, NULL, 0);
	}
	g_child = 0;
	g_child_stopped = 0;
	unlink(g_cfg.media);
}

static void stop_playback(const char *state, const char *err)
{
	kill_child();
	g_playing = 0;
	release_amp();
	copy_trunc(g_error, sizeof g_error, err != NULL ? err : "");
	if (state != NULL)
		copy_trunc(g_transport, sizeof g_transport, state);
	write_status();
	notify_svc(SVC_AVT);
	notify_svc(SVC_ZGT);
}

/* 0 ok, else a UPnP error code for the fault. */
static int start_playback(void)
{
	pid_t pid;

	if (g_uri[0] == '\0')
		return 701;
	if (!sonos_may_take()) {
		set_error("lower_priority");
		return 701;
	}
	if (g_child > 0 && g_child_stopped) {
		/* resume from pause */
		(void)kill(g_child, SIGCONT);
		g_child_stopped = 0;
	} else if (g_child <= 0 || g_child_null_sink) {
		kill_child();
		g_child_null_sink = sink_is_null();
		pid = fork();
		if (pid < 0) {
			set_error("fork_failed");
			return 701;
		}
		if (pid == 0) {
			int i;

			for (i = 3; i < 256; i++)
				close(i);
			child_main(g_uri, g_child_null_sink);
		}
		g_child = pid;
	}
	g_playing = 1;
	copy_trunc(g_error, sizeof g_error, "");
	take_amp();
	set_transport("PLAYING");
	write_status();
	return 0;
}

static void reap_child(void)
{
	int st;
	pid_t r;
	int code;

	if (g_child <= 0)
		return;
	r = waitpid(g_child, &st, WNOHANG);
	if (r != g_child)
		return;
	g_child = 0;
	code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	if (code == SN_CHILD_OK && g_child_null_sink)
		return; /* reachable; hold PLAYING with no output */
	if (code == SN_CHILD_OK) {
		stop_playback("STOPPED", "");
		return;
	}
	stop_playback("STOPPED", code == SN_CHILD_URI ? "unsupported_uri" :
				 code == SN_CHILD_FORMAT ? "unsupported_format" :
				 code == SN_CHILD_SINK ? "sink_failed" : "fetch_failed");
	logmsg("playback ended: %s", g_error);
}

static void poll_priority(void)
{
	if (g_wait_owner[0] != '\0') {
		const char *path = owner_status_path(g_wait_owner);

		if (path == NULL || !status_playing(path) || now_ms() >= g_wait_deadline_ms) {
			g_wait_owner[0] = '\0';
			if (g_amp)
				apply_output_policy();
		}
	}
	if (g_amp && !sonos_may_take()) {
		logmsg("a higher-priority source took the amp");
		stop_playback("STOPPED", "");
	}
}

/* ------------------------------------------------------------------ SOAP */

static void soap_reply(int fd, const char *svc, const char *action, const char *args)
{
	static char body[SN_RESP_MAX + 1024];
	char hdr[512];
	int n;

	n = sfmt(body, sizeof body,
		     "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
		     "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
		     "<u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">%s</u:%sResponse>"
		     "</s:Body></s:Envelope>",
		     action, svc, args, action);
	if (n < 0 || (size_t)n >= sizeof body)
		n = (int)strlen(body);
	sfmt(hdr, sizeof hdr,
		 "HTTP/1.1 200 OK\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
		 "CONTENT-LENGTH: %d\r\nSERVER: %s\r\nConnection: close\r\n\r\n", n, SN_SERVER);
	if (send_all(fd, hdr, strlen(hdr)) == 0)
		(void)send_all(fd, body, (size_t)n);
}

static void soap_fault(int fd, int code, const char *desc)
{
	char body[1024];
	char hdr[256];
	int n;

	n = sfmt(body, sizeof body,
		     "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
		     "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><s:Fault>"
		     "<faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
		     "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</errorCode>"
		     "<errorDescription>%s</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>",
		     code, desc);
	sfmt(hdr, sizeof hdr,
		 "HTTP/1.1 500 Internal Server Error\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
		 "CONTENT-LENGTH: %d\r\nSERVER: %s\r\nConnection: close\r\n\r\n", n, SN_SERVER);
	if (send_all(fd, hdr, strlen(hdr)) == 0)
		(void)send_all(fd, body, (size_t)n);
}

static void handle_soap(int fd, const char *path, const char *headers, const char *body)
{
	static char args[SN_RESP_MAX];
	static char esc[SN_RESP_MAX];
	char svc[32];
	char action[48];
	char val[SN_URI_MAX];
	char ip[64] = "0.0.0.0";
	char name[SN_NAME_MAX * 6 + 1];
	int i;

	if (sonos_soap_parse(headers, svc, sizeof svc, action, sizeof action) != 0) {
		soap_fault(fd, 401, "Invalid Action");
		return;
	}
	for (i = 0; i < SN_NSVCS; i++) {
		char ctl[96];

		sfmt(ctl, sizeof ctl, "%s/Control", k_svcs[i].base);
		if (strcmp(k_svcs[i].name, svc) == 0 && strcmp(path, ctl) == 0)
			break;
	}
	if (i == SN_NSVCS) {
		soap_fault(fd, 401, "Invalid Action");
		return;
	}
	args[0] = '\0';
	sonos_xml_escape(g_name, name, sizeof name);

	if (strcmp(action, "SetAVTransportURI") == 0) {
		if (sonos_xml_arg(body, "CurrentURI", val, sizeof val) != 0) {
			soap_fault(fd, 402, "Invalid Args");
			return;
		}
		if (g_child > 0)
			kill_child();
		if (g_playing) {
			g_playing = 0;
			release_amp();
		}
		copy_trunc(g_uri, sizeof g_uri, val);
		if (sonos_xml_arg(body, "CurrentURIMetaData", g_meta, sizeof g_meta) != 0)
			g_meta[0] = '\0';
		copy_trunc(g_error, sizeof g_error, "");
		set_transport(g_uri[0] ? "STOPPED" : "NO_MEDIA_PRESENT");
		notify_svc(SVC_AVT);
		logmsg("uri set: %s", g_uri);
	} else if (strcmp(action, "Play") == 0) {
		int rc = start_playback();

		if (rc != 0) {
			soap_fault(fd, rc, g_uri[0] ? "Lower priority than the active source" :
						      "No media");
			return;
		}
	} else if (strcmp(action, "Pause") == 0) {
		if (g_child > 0 && !g_child_null_sink) {
			(void)kill(g_child, SIGSTOP);
			g_child_stopped = 1;
		}
		g_playing = 0;
		release_amp();
		set_transport("PAUSED_PLAYBACK");
	} else if (strcmp(action, "Stop") == 0) {
		stop_playback(g_uri[0] ? "STOPPED" : "NO_MEDIA_PRESENT", "");
	} else if (strcmp(action, "GetTransportInfo") == 0) {
		sfmt(args, sizeof args,
			 "<CurrentTransportState>%s</CurrentTransportState>"
			 "<CurrentTransportStatus>%s</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>",
			 g_transport, g_error[0] ? "ERROR_OCCURRED" : "OK");
	} else if (strcmp(action, "GetPositionInfo") == 0) {
		sonos_xml_escape(g_uri, esc, sizeof esc);
		sfmt(args, sizeof args,
			 "<Track>%d</Track><TrackDuration>0:00:00</TrackDuration><TrackMetaData></TrackMetaData>"
			 "<TrackURI>%s</TrackURI><RelTime>0:00:00</RelTime><AbsTime>NOT_IMPLEMENTED</AbsTime>"
			 "<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>",
			 g_uri[0] ? 1 : 0, esc);
	} else if (strcmp(action, "GetMediaInfo") == 0) {
		static char meta[SN_META_MAX * 2];

		sonos_xml_escape(g_uri, esc, sizeof esc);
		sonos_xml_escape(g_meta, meta, sizeof meta);
		sfmt(args, sizeof args,
			 "<NrTracks>%d</NrTracks><MediaDuration></MediaDuration><CurrentURI>%s</CurrentURI>"
			 "<CurrentURIMetaData>%s</CurrentURIMetaData><NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
			 "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
			 "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>",
			 g_uri[0] ? 1 : 0, esc, meta);
	} else if (strcmp(action, "GetTransportSettings") == 0) {
		sfmt(args, sizeof args, "<PlayMode>NORMAL</PlayMode><RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>");
	} else if (strcmp(action, "GetVolume") == 0) {
		sfmt(args, sizeof args, "<CurrentVolume>%d</CurrentVolume>", hw_volume());
	} else if (strcmp(action, "SetVolume") == 0) {
		char cmd[32];
		int v;

		if (sonos_xml_arg(body, "DesiredVolume", val, sizeof val) != 0 || val[0] == '\0') {
			soap_fault(fd, 402, "Invalid Args");
			return;
		}
		v = atoi(val);
		if (v < 0)
			v = 0;
		if (v > 100)
			v = 100;
		sfmt(cmd, sizeof cmd, "set_volume %d", v);
		zp100d_cmd(cmd);
		notify_svc(SVC_RC);
	} else if (strcmp(action, "GetMute") == 0) {
		sfmt(args, sizeof args, "<CurrentMute>%d</CurrentMute>", hw_mute());
	} else if (strcmp(action, "SetMute") == 0) {
		if (sonos_xml_arg(body, "DesiredMute", val, sizeof val) != 0) {
			soap_fault(fd, 402, "Invalid Args");
			return;
		}
		zp100d_cmd(strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0 ? "set_mute 1" : "set_mute 0");
		notify_svc(SVC_RC);
	} else if (strcmp(action, "GetZoneAttributes") == 0) {
		sfmt(args, sizeof args,
			 "<CurrentZoneName>%s</CurrentZoneName><CurrentIcon>x-rincon-roomicon:living</CurrentIcon>"
			 "<CurrentConfiguration>1</CurrentConfiguration>", name);
	} else if (strcmp(action, "GetZoneInfo") == 0) {
		char macu[18];
		size_t k;

		(void)default_ip(ip, sizeof ip);
		for (k = 0; k < sizeof macu - 1 && g_mac[k]; k++)
			macu[k] = (g_mac[k] >= 'a' && g_mac[k] <= 'f') ? (char)(g_mac[k] - 32) : g_mac[k];
		macu[k] = '\0';
		sfmt(args, sizeof args,
			 "<SerialNumber>%s:0</SerialNumber><SoftwareVersion>%s</SoftwareVersion>"
			 "<DisplaySoftwareVersion>Project Phoenix</DisplaySoftwareVersion>"
			 "<HardwareVersion>1.1.1.1-1</HardwareVersion><IPAddress>%s</IPAddress>"
			 "<MACAddress>%s</MACAddress><CopyrightInfo>Project Phoenix</CopyrightInfo>"
			 "<ExtraInfo></ExtraInfo><HTAudioIn>0</HTAudioIn><Flags>0</Flags>",
			 g_serial, SN_SW_VERSION, ip, macu);
	} else if (strcmp(action, "GetHouseholdID") == 0) {
		sfmt(args, sizeof args, "<CurrentHouseholdID>Sonos_PP_%s</CurrentHouseholdID>", g_udn + 7);
	} else if (strcmp(action, "GetLEDState") == 0) {
		sfmt(args, sizeof args, "<CurrentLEDState>On</CurrentLEDState>");
	} else if (strcmp(action, "GetZoneGroupState") == 0) {
		char zgs[4096];

		zone_group_state(zgs, sizeof zgs);
		sonos_xml_escape(zgs, esc, sizeof esc);
		sfmt(args, sizeof args, "<ZoneGroupState>%s</ZoneGroupState>", esc);
	} else if (strcmp(action, "GetZoneGroupAttributes") == 0) {
		sfmt(args, sizeof args,
			 "<CurrentZoneGroupName>%s</CurrentZoneGroupName><CurrentZoneGroupID>%s:1</CurrentZoneGroupID>"
			 "<CurrentZonePlayerUUIDsInGroup>%s</CurrentZonePlayerUUIDsInGroup>"
			 "<CurrentMuseHouseholdId></CurrentMuseHouseholdId>",
			 name, g_udn, g_udn);
	}
	soap_reply(fd, svc, action, args);
}

/* ------------------------------------------------------------------ HTTP */

static void http_send(int fd, int code, const char *reason, const char *ctype, const char *body,
		      const char *extra)
{
	char hdr[768];
	size_t blen = body != NULL ? strlen(body) : 0;

	sfmt(hdr, sizeof hdr,
		 "HTTP/1.1 %d %s\r\nCONTENT-TYPE: %s\r\nCONTENT-LENGTH: %zu\r\nSERVER: %s\r\n%s"
		 "Connection: close\r\n\r\n",
		 code, reason, ctype, blen, SN_SERVER, extra != NULL ? extra : "");
	if (send_all(fd, hdr, strlen(hdr)) == 0 && blen > 0)
		(void)send_all(fd, body, blen);
}

static const char *hdr_val(const char *headers, const char *name, char *out, size_t outsz)
{
	size_t nl = strlen(name);
	const char *p = headers;

	out[0] = '\0';
	while ((p = strchr(p, '\n')) != NULL) {
		p++;
		if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
			const char *v = p + nl + 1;
			const char *e;

			while (*v == ' ' || *v == '\t')
				v++;
			e = strpbrk(v, "\r\n");
			if (e == NULL)
				e = v + strlen(v);
			if ((size_t)(e - v) >= outsz)
				e = v + outsz - 1;
			memcpy(out, v, (size_t)(e - v));
			out[e - v] = '\0';
			return out;
		}
	}
	return NULL;
}

static void handle_subscribe(int fd, const char *method, const char *path, const char *headers,
			     const struct sockaddr_in *peer)
{
	char sid[64];
	char cb[512];
	char extra[256];
	int svc;
	int i;

	(void)peer;
	for (svc = 0; svc < SN_NSVCS; svc++) {
		char ev[96];

		sfmt(ev, sizeof ev, "%s/Event", k_svcs[svc].base);
		if (strcmp(path, ev) == 0)
			break;
	}
	if (svc == SN_NSVCS) {
		http_send(fd, 404, "Not Found", "text/plain", "", NULL);
		return;
	}
	if (strcmp(method, "UNSUBSCRIBE") == 0) {
		if (hdr_val(headers, "SID", sid, sizeof sid) != NULL) {
			for (i = 0; i < SN_MAX_SUBS; i++)
				if (g_subs[i].used && strcmp(g_subs[i].sid, sid) == 0)
					g_subs[i].used = 0;
		}
		http_send(fd, 200, "OK", "text/plain", "", NULL);
		return;
	}
	if (hdr_val(headers, "SID", sid, sizeof sid) != NULL && sid[0] != '\0') {
		/* renewal */
		for (i = 0; i < SN_MAX_SUBS; i++) {
			if (g_subs[i].used && strcmp(g_subs[i].sid, sid) == 0) {
				g_subs[i].expires = now_ms() + SN_SUB_TIMEOUT_S * 1000LL;
				sfmt(extra, sizeof extra, "SID: %s\r\nTIMEOUT: Second-%d\r\n", sid,
					 SN_SUB_TIMEOUT_S);
				http_send(fd, 200, "OK", "text/plain", "", extra);
				return;
			}
		}
		http_send(fd, 412, "Precondition Failed", "text/plain", "", NULL);
		return;
	}
	if (hdr_val(headers, "CALLBACK", cb, sizeof cb) == NULL) {
		http_send(fd, 412, "Precondition Failed", "text/plain", "", NULL);
		return;
	}
	{
		char *s = strstr(cb, "<http://");
		char *e;
		char url[512];
		struct sub *sub = NULL;
		long long now = now_ms();

		if (s == NULL || (e = strchr(s, '>')) == NULL) {
			http_send(fd, 412, "Precondition Failed", "text/plain", "", NULL);
			return;
		}
		*e = '\0';
		copy_trunc(url, sizeof url, s + 1);
		for (i = 0; i < SN_MAX_SUBS; i++) {
			if (!g_subs[i].used || g_subs[i].expires < now) {
				sub = &g_subs[i];
				break;
			}
		}
		if (sub == NULL) {
			/* replace the oldest */
			sub = &g_subs[0];
			for (i = 1; i < SN_MAX_SUBS; i++)
				if (g_subs[i].expires < sub->expires)
					sub = &g_subs[i];
		}
		memset(sub, 0, sizeof *sub);
		if (parse_http_url(url, sub->host, sizeof sub->host, &sub->port, sub->path,
				   sizeof sub->path) != 0) {
			http_send(fd, 412, "Precondition Failed", "text/plain", "", NULL);
			return;
		}
		sub->used = 1;
		sub->svc = svc;
		sub->seq = 0;
		sub->expires = now + SN_SUB_TIMEOUT_S * 1000LL;
		sfmt(sub->sid, sizeof sub->sid, "uuid:%s_sub%010u", g_udn, ++g_sid_counter);
		sfmt(extra, sizeof extra, "SID: %s\r\nTIMEOUT: Second-%d\r\n", sub->sid,
			 SN_SUB_TIMEOUT_S);
		http_send(fd, 200, "OK", "text/plain", "", extra);
		send_event(sub); /* initial event */
	}
}

static void handle_request(int fd, char *req, size_t len, const struct sockaddr_in *peer)
{
	static char doc[SN_RESP_MAX];
	char method[16];
	char path[256];
	char *body;
	int i;

	(void)len;
	if (sscanf(req, "%15s %255s", method, path) != 2) {
		http_send(fd, 400, "Bad Request", "text/plain", "", NULL);
		return;
	}
	body = strstr(req, "\r\n\r\n");
	body = body != NULL ? body + 4 : req + strlen(req);
	if (strcmp(method, "GET") == 0) {
		if (strcmp(path, "/status/zp") == 0) {
			char ip[64] = "0.0.0.0";
			char name[SN_NAME_MAX * 6 + 1];

			(void)default_ip(ip, sizeof ip);
			sonos_xml_escape(g_name, name, sizeof name);
			sfmt(doc, sizeof doc,
			     "<?xml version=\"1.0\" ?><ZPSupportInfo><ZPInfo><ZoneName>%s</ZoneName>"
			     "<ZoneIcon>x-rincon-roomicon:living</ZoneIcon><Configuration>1</Configuration>"
			     "<LocalUID>%s</LocalUID><SerialNumber>%s:0</SerialNumber>"
			     "<SoftwareVersion>%s</SoftwareVersion><BuildType>release</BuildType>"
			     "<SWGen>1</SWGen><HardwareVersion>1.1.1.1-1</HardwareVersion>"
			     "<IPAddress>%s</IPAddress><MACAddress>%s</MACAddress>"
			     "<HouseholdControlID>Sonos_PP_%s</HouseholdControlID>"
			     "<ExtraInfo>Project Phoenix</ExtraInfo></ZPInfo></ZPSupportInfo>\n",
			     name, g_udn, g_serial, SN_SW_VERSION, ip, g_mac, g_udn + 7);
			http_send(fd, 200, "OK", "text/xml; charset=\"utf-8\"", doc, NULL);
			return;
		}
		if (strcmp(path, "/xml/device_description.xml") == 0) {
			device_description(doc, sizeof doc);
			http_send(fd, 200, "OK", "text/xml; charset=\"utf-8\"", doc, NULL);
			return;
		}
		for (i = 0; i < SN_NSVCS; i++) {
			char p[96];

			sfmt(p, sizeof p, "/xml/%s1.xml", k_svcs[i].name);
			if (strcmp(path, p) == 0) {
				scpd(i, doc, sizeof doc);
				http_send(fd, 200, "OK", "text/xml; charset=\"utf-8\"", doc, NULL);
				return;
			}
		}
		http_send(fd, 404, "Not Found", "text/plain", "", NULL);
		return;
	}
	if (strcmp(method, "POST") == 0) {
		handle_soap(fd, path, req, body);
		return;
	}
	if (strcmp(method, "SUBSCRIBE") == 0 || strcmp(method, "UNSUBSCRIBE") == 0) {
		handle_subscribe(fd, method, path, req, peer);
		return;
	}
	http_send(fd, 405, "Method Not Allowed", "text/plain", "", NULL);
}

/* 1 when buf holds the headers and the whole Content-Length body. */
static int request_complete(const char *buf, size_t n)
{
	const char *end = memmem(buf, n, "\r\n\r\n", 4);
	char cl[32];
	size_t hdr;

	if (end == NULL)
		return 0;
	hdr = (size_t)(end - buf) + 4;
	if (hdr_val(buf, "CONTENT-LENGTH", cl, sizeof cl) == NULL)
		return 1;
	return n >= hdr + (size_t)strtoul(cl, NULL, 10);
}

static void client_close(struct client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
	c->len = 0;
}

static void client_read(struct client *c)
{
	struct sockaddr_in peer;
	socklen_t pl = sizeof peer;
	ssize_t n;

	n = read(c->fd, c->buf + c->len, sizeof c->buf - 1 - c->len);
	if (n <= 0) {
		client_close(c);
		return;
	}
	c->len += (size_t)n;
	c->buf[c->len] = '\0';
	if (request_complete(c->buf, c->len) || c->len >= sizeof c->buf - 1) {
		memset(&peer, 0, sizeof peer);
		(void)getpeername(c->fd, (struct sockaddr *)&peer, &pl);
		handle_request(c->fd, c->buf, c->len, &peer);
		client_close(c);
	}
}

/* ------------------------------------------------------------------ SSDP */

static void ssdp_send(int fd, const struct sockaddr_in *to, const char *msg)
{
	(void)sendto(fd, msg, strlen(msg), 0, (const struct sockaddr *)to, sizeof *to);
}

static void ssdp_reply_one(int fd, const struct sockaddr_in *to, const char *st)
{
	char ip[64];
	char usn[160];
	char msg[1024];

	if (local_ip_towards(to, ip, sizeof ip) != 0)
		return;
	if (strncmp(st, "uuid:", 5) == 0)
		sfmt(usn, sizeof usn, "uuid:%s", g_udn);
	else
		sfmt(usn, sizeof usn, "uuid:%s::%s", g_udn, st);
	sfmt(msg, sizeof msg,
		 "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age = 1800\r\nEXT:\r\n"
		 "LOCATION: http://%s:%d/xml/device_description.xml\r\nSERVER: %s\r\n"
		 "ST: %s\r\nUSN: %s\r\nX-RINCON-BOOTSEQ: %u\r\nX-RINCON-HOUSEHOLD: Sonos_PP_%s\r\n\r\n",
		 ip, g_cfg.port, SN_SERVER, st, usn, g_bootseq, g_udn + 7);
	ssdp_send(fd, to, msg);
}

static void ssdp_handle(int fd)
{
	char buf[2048];
	char st[160];
	struct sockaddr_in from;
	socklen_t fl = sizeof from;
	ssize_t n;

	n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
	if (n <= 0)
		return;
	buf[n] = '\0';
	if (!sonos_ssdp_match(buf, (size_t)n, g_udn, st, sizeof st))
		return;
	if (getenv("SONOS_DEBUG") != NULL)
		logmsg("ssdp: %s from %s:%d", st, inet_ntoa(from.sin_addr), ntohs(from.sin_port));
	if (strcmp(st, "ssdp:all") == 0) {
		char uuid[64];

		sfmt(uuid, sizeof uuid, "uuid:%s", g_udn);
		ssdp_reply_one(fd, &from, "upnp:rootdevice");
		ssdp_reply_one(fd, &from, uuid);
		ssdp_reply_one(fd, &from, "urn:schemas-upnp-org:device:ZonePlayer:1");
		return;
	}
	ssdp_reply_one(fd, &from, st);
}

static void ssdp_notify(int fd, int alive)
{
	static const char *const nts[] = {
		"upnp:rootdevice", "urn:schemas-upnp-org:device:ZonePlayer:1", NULL
	};
	struct sockaddr_in g;
	char ip[64] = "0.0.0.0";
	char msg[1024];
	char uuid[64];
	int i;

	memset(&g, 0, sizeof g);
	g.sin_family = AF_INET;
	g.sin_port = htons((uint16_t)g_cfg.ssdp_port);
	inet_pton(AF_INET, SN_SSDP_GROUP, &g.sin_addr);
	if (default_ip(ip, sizeof ip) != 0)
		return;
	sfmt(uuid, sizeof uuid, "uuid:%s", g_udn);
	for (i = -1; nts[i + 1] != NULL || i == -1; i++) {
		const char *nt = i < 0 ? uuid : nts[i];
		char usn[160];

		if (i < 0)
			copy_trunc(usn, sizeof usn, uuid);
		else
			sfmt(usn, sizeof usn, "%s::%s", uuid, nt);
		if (alive)
			sfmt(msg, sizeof msg,
				 "NOTIFY * HTTP/1.1\r\nHOST: %s:1900\r\nCACHE-CONTROL: max-age = 1800\r\n"
				 "LOCATION: http://%s:%d/xml/device_description.xml\r\nNT: %s\r\n"
				 "NTS: ssdp:alive\r\nSERVER: %s\r\nUSN: %s\r\nX-RINCON-BOOTSEQ: %u\r\n"
				 "X-RINCON-HOUSEHOLD: Sonos_PP_%s\r\n\r\n",
				 SN_SSDP_GROUP, ip, g_cfg.port, nt, SN_SERVER, usn, g_bootseq, g_udn + 7);
		else
			sfmt(msg, sizeof msg,
				 "NOTIFY * HTTP/1.1\r\nHOST: %s:1900\r\nNT: %s\r\nNTS: ssdp:byebye\r\n"
				 "USN: %s\r\n\r\n", SN_SSDP_GROUP, nt, usn);
		ssdp_send(fd, &g, msg);
	}
}

static int open_ssdp(void)
{
	struct sockaddr_in a;
	struct ip_mreq mr;
	int one = 1;
	unsigned char ttl = 4;
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)g_cfg.ssdp_port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
		close(fd);
		return -1;
	}
	memset(&mr, 0, sizeof mr);
	inet_pton(AF_INET, SN_SSDP_GROUP, &mr.imr_multiaddr);
	mr.imr_interface.s_addr = htonl(INADDR_ANY);
	/* No multicast route (e.g. a test netns) is not fatal: unicast still works. */
	(void)setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr);
	(void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	return fd;
}

static int open_http(void)
{
	struct sockaddr_in a;
	int one = 1;
	int fd;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)g_cfg.port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	(void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	return fd;
}

/* ------------------------------------------------------------------ main */

static void load_paths(void)
{
	copy_trunc(g_cfg.conf, sizeof g_cfg.conf, env_or("SONOS_CONF", "/jffs/pp-settings/sonos.conf"));
	copy_trunc(g_cfg.cast_conf, sizeof g_cfg.cast_conf, env_or("CAST_CONF", "/jffs/pp-settings/cast.conf"));
	copy_trunc(g_cfg.priority, sizeof g_cfg.priority, env_or("PRIORITY_CONF", "/jffs/pp-settings/priority.conf"));
	copy_trunc(g_cfg.sendspin_conf, sizeof g_cfg.sendspin_conf, env_or("SENDSPIN_CONF", "/jffs/pp-settings/sendspin.conf"));
	copy_trunc(g_cfg.status, sizeof g_cfg.status, env_or("SONOS_STATUS", "/var/run/zp100-sonos.status"));
	copy_trunc(g_cfg.pidfile, sizeof g_cfg.pidfile, env_or("SONOS_PIDFILE", "/var/run/zp100-sonos.pid"));
	copy_trunc(g_cfg.media, sizeof g_cfg.media, env_or("SONOS_MEDIA", "/tmp/zp100-sonos.media"));
	copy_trunc(g_cfg.zp_sock, sizeof g_cfg.zp_sock, env_or("ZP100D_SOCK", "/var/run/zp100d.sock"));
	copy_trunc(g_cfg.cast_status, sizeof g_cfg.cast_status, env_or("CAST_STATUS", "/var/run/zp100-cast.status"));
	copy_trunc(g_cfg.airplay_status, sizeof g_cfg.airplay_status, env_or("AIRPLAY_STATUS", "/var/run/zp100-airplay.status"));
	copy_trunc(g_cfg.sendspin_status, sizeof g_cfg.sendspin_status, env_or("SENDSPIN_STATUS", "/var/run/zp100-sendspin.status"));
	copy_trunc(g_cfg.advertise_ip, sizeof g_cfg.advertise_ip, env_or("SONOS_ADVERTISE_IP", ""));
	g_cfg.port = atoi(env_or("SONOS_PORT", "1400"));
	g_cfg.ssdp_port = atoi(env_or("SONOS_SSDP_PORT", "1900"));
	if (g_cfg.port <= 0 || g_cfg.port > 65535)
		g_cfg.port = 1400;
	if (g_cfg.ssdp_port <= 0 || g_cfg.ssdp_port > 65535)
		g_cfg.ssdp_port = 1900;
}

int main(void)
{
	char name_now[SN_NAME_MAX + 1];
	long long next_notify;
	long long next_poll = 0;
	int ssdp_fd;
	int http_fd;
	int i;
	FILE *pf;

	load_paths();
	if (!conf_enabled())
		return 0;
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	load_mac();
	load_name(g_name, sizeof g_name);
	g_bootseq = (unsigned)(time(NULL) & 0xffff) | 1u;
	for (i = 0; i < SN_MAX_CLIENTS; i++)
		g_clients[i].fd = -1;

	http_fd = open_http();
	if (http_fd < 0) {
		logmsg("listen %d failed", g_cfg.port);
		set_error("listen_failed");
		return 1;
	}
	ssdp_fd = open_ssdp();
	if (ssdp_fd < 0) {
		logmsg("ssdp bind %d failed", g_cfg.ssdp_port);
		set_error("ssdp_failed");
		close(http_fd);
		return 1;
	}
	pf = fopen(g_cfg.pidfile, "w");
	if (pf != NULL) {
		fprintf(pf, "%d\n", (int)getpid());
		fclose(pf);
	}
	g_status_running = 1;
	set_error("");
	logmsg("zp100-sonos listening on %d as %s (%s)", g_cfg.port, g_name, g_udn);
	ssdp_notify(ssdp_fd, 1);
	next_notify = now_ms() + 1000; /* repeat once soon, then every minute */

	while (!g_stop) {
		struct pollfd pfd[2 + SN_MAX_CLIENTS];
		int map[2 + SN_MAX_CLIENTS];
		int nfds = 0;
		long long now;

		pfd[nfds].fd = ssdp_fd;
		pfd[nfds].events = POLLIN;
		map[nfds++] = -1;
		pfd[nfds].fd = http_fd;
		pfd[nfds].events = POLLIN;
		map[nfds++] = -2;
		for (i = 0; i < SN_MAX_CLIENTS; i++) {
			if (g_clients[i].fd < 0)
				continue;
			pfd[nfds].fd = g_clients[i].fd;
			pfd[nfds].events = POLLIN;
			map[nfds++] = i;
		}
		if (poll(pfd, (nfds_t)nfds, 250) < 0 && errno != EINTR)
			break;
		for (i = 0; i < nfds; i++) {
			if (!(pfd[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			if (map[i] == -1) {
				ssdp_handle(ssdp_fd);
			} else if (map[i] == -2) {
				int cfd = accept(http_fd, NULL, NULL);
				int k;

				if (cfd < 0)
					continue;
				for (k = 0; k < SN_MAX_CLIENTS && g_clients[k].fd >= 0; k++)
					;
				if (k == SN_MAX_CLIENTS) {
					close(cfd);
					continue;
				}
				g_clients[k].fd = cfd;
				g_clients[k].len = 0;
				g_clients[k].deadline = now_ms() + 5000;
			} else {
				client_read(&g_clients[map[i]]);
			}
		}
		now = now_ms();
		for (i = 0; i < SN_MAX_CLIENTS; i++) {
			if (g_clients[i].fd >= 0 && now > g_clients[i].deadline)
				client_close(&g_clients[i]);
		}
		reap_child();
		if (now >= next_poll) {
			next_poll = now + 500;
			poll_priority();
			load_name(name_now, sizeof name_now);
			if (strcmp(name_now, g_name) != 0) {
				copy_trunc(g_name, sizeof g_name, name_now);
				logmsg("name changed to %s", g_name);
				notify_svc(SVC_DP);
				notify_svc(SVC_ZGT);
			}
		}
		if (now >= next_notify) {
			ssdp_notify(ssdp_fd, 1);
			next_notify = now + SN_NOTIFY_EVERY_MS;
		}
	}

	stop_playback(NULL, "");
	ssdp_notify(ssdp_fd, 0);
	close(ssdp_fd);
	close(http_fd);
	for (i = 0; i < SN_MAX_CLIENTS; i++)
		client_close(&g_clients[i]);
	g_status_running = 0;
	g_playing = 0;
	write_status();
	unlink(g_cfg.status);
	unlink(g_cfg.pidfile);
	logmsg("zp100-sonos stopped");
	return 0;
}
