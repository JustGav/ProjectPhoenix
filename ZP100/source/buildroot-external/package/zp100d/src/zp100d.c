/*
 * zp100d.c — Sonos ZP100 ("Rincon", SH-4) M16 MCU & audio control daemon
 *
 * Implements the ZPXL v1 framed protocol matching emu/mock-m16.py and hw-soc's
 * verified audiodev.o M16 command set:
 *   cmds: 7 (any fault), 9 (amp fault), 10 (thermal), 12 (amp mute),
 *         15 (buttons: 0x1 Vol+, 0x2 Vol-, 0x4 Mute), 16 (codec mute),
 *         17/18/38 (CS42416 volume), 27 (status bits: 0x100 amp_pwr,
 *         0x200 amp_mute, 0x800 sub, 0x1000 line-in), 28 (amp power),
 *         30 (temps), 33 (overload).
 *
 * Exposes a line-oriented JSON UNIX domain control socket (/var/run/zp100d.sock)
 * and a built-in client mode (--ctl) for CGI/CLI callers.
 *
 * Two M16 link protocols:
 *   zpxl   - emulator-only framing (mock-m16.py), used for tcp:// and UNIX
 *            socket links.
 *   rincon - the stock Sonos link on the real board (/dev/ttySC1, 38400 8N1; measured on the bench),
 *            recovered from audiodev.o audioctl_scif_* / transmit_chars /
 *            receive_chars:
 *              host drives RTS# low (and CTS# high for the M16, low for the
 *              R8) via TIOCMSET RTS[|DTR]; kernel patch 0024 maps the lines;
 *              MCU answers 0xC0 (clear to send);
 *              host sends [n+1][cmd][n data bytes, MSB first];
 *              MCU answers [hdr][hdr&0x3f data bytes, LSB first], where
 *              hdr bit 7 marks a valid result;
 *              host releases the lines (TIOCMSET 0).
 *            0x7F from the MCU at any time means "event pending" (buttons).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define ZPXL_VER        1
#define ZPXL_T_REQ      0x01
#define ZPXL_T_RSP      0x02
#define ZPXL_T_EVT      0x03
#define ZPXL_HDR_LEN    8
#define ZPXL_MAX_PL     256

#define KEY_VOLUP       0x01
#define KEY_VOLDOWN     0x02
#define KEY_MUTE        0x04

/* Mute key: a short press mutes, a hold of this long switches the amp. */
#define MUTE_HOLD_MS    1500
/* An amp switched off by hand comes back on for a source only when that source
 * has been silent for this long, so the next track does not wake it. */
#define NEW_PLAY_GAP_MS 10000

#define ST_AMP_PWR      0x0100
#define ST_AMP_MUTE     0x0200
#define ST_SUB          0x0800
#define ST_LINEIN       0x1000

#define M16_PROTO_ZPXL    0
#define M16_PROTO_RINCON  1

/* Stock Sonos M16/R8 link (see header comment). */
/* The stock driver passes 9600 to set_termios_cflag, but on the bench the M16
 * answers a select with 0xC0 at 38400 (it reads as 0xFE at 9600). */
#define RC_BAUD           B38400
#define RC_GO             0xC0
#define RC_ATTN           0x7F
#define RC_HDR_VALID      0x80
#define RC_HDR_LEN        0x3F
#define RC_TGT_R8         0
#define RC_TGT_M16        1
#define RC_MAX_DATA       8
#define RC_MAX_REPLY      64
#define RC_GO_TIMEOUT_MS  60
#define RC_REPLY_TIMEOUT_MS 120
#define RC_FAIL_DISCONNECT 5
/* Non-tty links (host tests) carry line changes in-band: RC_LINE_MARK, mctrl. */
#define RC_LINE_MARK      0xFE

#define RC_R8_VERSION     3
#define RC_R8_KEYS_NOW    4    /* keys held right now, active-low; cmd 15 queues the changes */
#define RC_R8_KEYS        15
#define RC_R8_LED         17   /* 8-step pattern; stock anacapad: 0 off, 1 white, 4 orange */
#define RC_LED_WHITE      1
#define RC_LED_ORANGE     4
#define RC_M16_FAULT      9
#define RC_M16_THERMAL    10
#define RC_M16_AMP_MUTE   12
#define RC_M16_CODEC_MUTE 16
/* CS42416 DAC volume, 3 bytes [channel][attenuation hi][lo] in 0.5 dB steps;
 * channels 0-2 are DAC registers 0x0F-0x11 (bench, 2026-12-23). */
#define RC_M16_CODEC_VOL 18
#define RC_M16_STATUS     27
#define RC_M16_AMP_PWR    28
#define RC_M16_VERSION    29
#define RC_M16_TEMP       30
#define RC_M16_OVLD       33

static volatile sig_atomic_t g_stop = 0;
static int g_proto = M16_PROTO_ZPXL;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* ---------- ZPXL v1 framing (CRC-16/CCITT-FALSE, poly 0x1021, init 0xFFFF) ---------- */
static uint16_t crc16_ccitt(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFF;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i] << 8;
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
		}
	}
	return crc;
}

typedef struct {
	uint8_t buf[2048];
	size_t len;
} zpxl_parser_t;

typedef struct {
	uint8_t type;
	uint8_t cmd;
	uint8_t seq;
	uint16_t len;
	uint8_t pl[ZPXL_MAX_PL];
} zpxl_frame_t;

static int zpxl_send(int fd, uint8_t type, uint8_t cmd, uint8_t seq,
                     const uint8_t *pl, uint16_t len)
{
	if (fd < 0 || len > ZPXL_MAX_PL) return -1;
	uint8_t frame[ZPXL_HDR_LEN + ZPXL_MAX_PL + 2];
	frame[0] = 'Z';
	frame[1] = 'P';
	frame[2] = ZPXL_VER;
	frame[3] = type;
	frame[4] = cmd;
	frame[5] = seq;
	frame[6] = (uint8_t)(len & 0xFF);
	frame[7] = (uint8_t)((len >> 8) & 0xFF);
	if (len && pl) memcpy(frame + 8, pl, len);
	uint16_t crc = crc16_ccitt(frame + 2, 6 + len);
	frame[8 + len]     = (uint8_t)(crc & 0xFF);
	frame[8 + len + 1] = (uint8_t)((crc >> 8) & 0xFF);

	size_t total = (size_t)(10 + len);
	size_t off = 0;
	while (off < total) {
		ssize_t w = write(fd, frame + off, total - off);
		if (w < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				struct pollfd pfd = { .fd = fd, .events = POLLOUT };
				if (poll(&pfd, 1, 500) > 0) continue;
			}
			return -1;
		}
		off += (size_t)w;
	}
	return 0;
}

static bool zpxl_pop(zpxl_parser_t *p, zpxl_frame_t *out)
{
	while (p->len >= 2) {
		size_t pos = 0;
		while (pos + 1 < p->len && !(p->buf[pos] == 'Z' && p->buf[pos + 1] == 'P')) pos++;
		if (pos > 0) {
			memmove(p->buf, p->buf + pos, p->len - pos);
			p->len -= pos;
		}
		if (p->len < ZPXL_HDR_LEN) return false;
		uint8_t ver = p->buf[2];
		uint16_t plen = (uint16_t)(p->buf[6] | (p->buf[7] << 8));
		if (ver != ZPXL_VER || plen > ZPXL_MAX_PL) {
			memmove(p->buf, p->buf + 2, p->len - 2);
			p->len -= 2;
			continue;
		}
		size_t total = (size_t)(ZPXL_HDR_LEN + plen + 2);
		if (p->len < total) return false;
		uint16_t got_crc = (uint16_t)(p->buf[ZPXL_HDR_LEN + plen] |
		                              (p->buf[ZPXL_HDR_LEN + plen + 1] << 8));
		uint16_t want_crc = crc16_ccitt(p->buf + 2, 6 + plen);
		if (got_crc != want_crc) {
			memmove(p->buf, p->buf + 2, p->len - 2);
			p->len -= 2;
			continue;
		}
		out->type = p->buf[3];
		out->cmd  = p->buf[4];
		out->seq  = p->buf[5];
		out->len  = plen;
		if (plen) memcpy(out->pl, p->buf + ZPXL_HDR_LEN, plen);
		memmove(p->buf, p->buf + total, p->len - total);
		p->len -= total;
		return true;
	}
	return false;
}

/* ---------- Daemon state ---------- */
typedef struct {
	int volume;           /* 0..100 */
	bool mute;
	bool amp_power;
	bool amp_mute;
	int fault;
	int thermal;
	int overload;
	bool auto_muted;
	int amp_temp_d10;     /* tenths of deg C */
	int cpu_temp_d10;
	bool sub_connected;
	bool sub_enabled;
	int crossover_hz;
	bool linein_connected;
	bool linein_passthrough;
	bool input_linein;    /* false=sendspin, true=linein */
	bool lineout_fixed;   /* false=variable, true=fixed */
	bool audio_playing;   /* SendSpin stream currently active */
	bool capture_active;  /* a SendSpin source is streaming the line-in */
	int standby_timeout_s; /* idle seconds before amp off; 0 disables */
	int64_t last_audio_ms;
	bool amp_held_off;    /* switched off by hand: only new playback wakes it */
	int64_t quiet_since_ms[3]; /* SendSpin/receivers, line-in, capture; 0 = active */
	uint8_t keymask;
	uint8_t prev_keymask;
	int64_t mute_down_ms; /* when the mute key went down */
	bool mute_hold_done;  /* this press already switched the amp */
	bool m16_connected;
	uint8_t seq;
	/* Real hardware (rincon) link state; raw values until bench-verified. */
	bool rc_is_tty;
	bool rc_attention;
	int rc_fail_count;
	bool hw_status_valid;
	uint32_t hw_status;
	bool hw_faults_valid;
	uint32_t hw_fault, hw_thermal, hw_overload;
	bool hw_temp_valid;
	uint32_t hw_temp;
	char m16_version[RC_MAX_REPLY + 1];
	char r8_version[RC_MAX_REPLY + 1];
	int64_t rc_next_keys_ms, rc_next_status_ms, rc_next_faults_ms;
	int64_t rc_next_temp_ms, rc_next_version_ms;
} zp100_state_t;

static void m16_push_volume(int m16_fd, zp100_state_t *s);
static void m16_push_mute_and_amp(int m16_fd, zp100_state_t *s);
static void handle_buttons(int m16_fd, zp100_state_t *s, uint8_t km);
static void check_mute_hold(int m16_fd, zp100_state_t *s);

static int64_t monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---------- Stock Sonos M16/R8 link ("rincon") ---------- */
static int rc_write_all(int fd, const uint8_t *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		ssize_t w = write(fd, buf + off, n - off);
		if (w < 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				struct pollfd pfd = { .fd = fd, .events = POLLOUT };
				if (poll(&pfd, 1, 200) > 0) continue;
			}
			return -1;
		}
		off += (size_t)w;
	}
	return 0;
}

/* Request (RTS[|DTR]) or release (0) the MCU select lines. */
static void rc_lines(int fd, zp100_state_t *s, int mctrl)
{
	if (s->rc_is_tty) {
		static bool warned;
		if (ioctl(fd, TIOCMSET, &mctrl) != 0 && !warned) {
			warned = true;
			fprintf(stderr, "zp100d: TIOCMSET failed: %s (kernel patch 0024 missing?)\n",
			        strerror(errno));
		}
	} else {
		uint8_t mark[2] = { RC_LINE_MARK, (uint8_t)mctrl };
		(void)rc_write_all(fd, mark, sizeof(mark));
	}
}

/* Next byte from the MCU, or -1 once deadline_ms passes. */
static int rc_getc(int fd, int64_t deadline_ms)
{
	for (;;) {
		uint8_t b;
		ssize_t r = read(fd, &b, 1);
		if (r == 1) return b;
		if (r == 0) return -1;
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
		int64_t left = deadline_ms - monotonic_ms();
		if (left <= 0) return -1;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, (int)left) < 0 && errno != EINTR) return -1;
	}
}

/* Discard stale input, noting any 0x7F "event pending" bytes. */
static void rc_drain(int fd, zp100_state_t *s)
{
	uint8_t tmp[64];
	ssize_t r;

	while ((r = read(fd, tmp, sizeof(tmp))) > 0) {
		for (ssize_t i = 0; i < r; i++)
			if (tmp[i] == RC_ATTN) s->rc_attention = true;
	}
}

/*
 * One transfer. wire[] holds the n data bytes in wire order (MSB first).
 * Returns the reply header (bit 7 = valid, low 6 bits = length) or -1.
 */
static int rc_xfer(int fd, zp100_state_t *s, int target, uint8_t cmd,
                   const uint8_t *wire, int n, uint8_t *out, int outcap, int *outlen)
{
	uint8_t frame[2 + RC_MAX_DATA];
	int hdr = -1;
	int c, len;
	int64_t deadline;

	if (outlen) *outlen = 0;
	if (fd < 0 || n < 0 || n > RC_MAX_DATA) return -1;
	rc_drain(fd, s);
	rc_lines(fd, s, TIOCM_RTS | (target == RC_TGT_M16 ? TIOCM_DTR : 0));

	deadline = monotonic_ms() + RC_GO_TIMEOUT_MS;
	for (;;) {
		c = rc_getc(fd, deadline);
		if (c < 0) goto done;
		if (c == RC_GO) break;
		if (c == RC_ATTN) s->rc_attention = true;
	}

	frame[0] = (uint8_t)(n + 1);
	frame[1] = cmd;
	if (n) memcpy(frame + 2, wire, (size_t)n);
	if (rc_write_all(fd, frame, (size_t)n + 2) != 0) goto done;

	deadline = monotonic_ms() + RC_REPLY_TIMEOUT_MS;
	do {
		c = rc_getc(fd, deadline);
		if (c < 0) goto done;
		if (c == RC_ATTN) s->rc_attention = true;
	} while (c == RC_ATTN);
	len = c & RC_HDR_LEN;
	for (int i = 0; i < len; i++) {
		int b = rc_getc(fd, deadline);
		if (b < 0) goto done;
		if (out && i < outcap) out[i] = (uint8_t)b;
	}
	if (outlen) *outlen = len < outcap ? len : outcap;
	hdr = c;
done:
	rc_lines(fd, s, 0);
	if (hdr < 0) {
		if (++s->rc_fail_count >= RC_FAIL_DISCONNECT) s->m16_connected = false;
	} else {
		s->rc_fail_count = 0;
		s->m16_connected = true;
	}
	return hdr;
}

static uint32_t rc_le(const uint8_t *b, int n)
{
	uint32_t v = 0;
	for (int i = n - 1; i >= 0; i--) v = (v << 8) | b[i];
	return v;
}

/* Command with a small integer argument sent MSB first; returns header. */
static int rc_cmd(int fd, zp100_state_t *s, int target, uint8_t cmd,
                  uint32_t arg, int nbytes, uint32_t *value)
{
	uint8_t wire[4], out[RC_MAX_REPLY];
	int olen = 0, hdr;

	for (int i = 0; i < nbytes; i++)
		wire[i] = (uint8_t)(arg >> (8 * (nbytes - 1 - i)));
	hdr = rc_xfer(fd, s, target, cmd, wire, nbytes, out, (int)sizeof(out), &olen);
	if (value) *value = (hdr >= 0 && (hdr & RC_HDR_VALID)) ? rc_le(out, olen > 4 ? 4 : olen) : 0;
	return hdr;
}

static void rc_query_string(int fd, zp100_state_t *s, int target, uint8_t cmd,
                            char *dst, size_t dstsz)
{
	uint8_t out[RC_MAX_REPLY];
	int olen = 0;
	int hdr = rc_xfer(fd, s, target, cmd, NULL, 0, out, (int)sizeof(out), &olen);

	if (hdr < 0 || !(hdr & RC_HDR_VALID) || olen <= 0) return;
	size_t n = 0;
	for (int i = 0; i < olen && n + 1 < dstsz; i++) {
		if (out[i] == 0) break;
		dst[n++] = (out[i] >= 0x20 && out[i] < 0x7f) ? (char)out[i] : '?';
	}
	dst[n] = '\0';
}

/*
 * zp100_dsp driver lifecycle. CS1 waits on the DSP's HRDY with no timeout,
 * so any HPI access while the DSP is stopped freezes the SH-4. Whenever the
 * M16 may stop the DSP (amp power-off / standby, DSP reset) the driver is
 * told to stop first; on amp power-on the DSP is reset, enabled and booted
 * again. Path overridable for tests.
 */
static bool g_dsp_stopped;

static const char *dsp_proc_path(void)
{
	const char *p = getenv("ZP100_DSP_PROC");
	return (p && p[0]) ? p : "/proc/driver/audio/dsp";
}

static int dsp_proc_cmd(const char *cmd)
{
	int fd = open(dsp_proc_path(), O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0) return -1;	/* driver not loaded */
	n = write(fd, cmd, strlen(cmd));
	close(fd);
	return n == (ssize_t)strlen(cmd) ? 0 : -1;
}

static void dsp_quiesce(void)
{
	if (!g_dsp_stopped && dsp_proc_cmd("stop") == 0)
		g_dsp_stopped = true;
}

static void dsp_restart(int fd, zp100_state_t *s)
{
	if (!g_dsp_stopped) return;
	g_dsp_stopped = false;
	rc_cmd(fd, s, RC_TGT_M16, 19, 0, 0, NULL);	/* audioctl_dsp_reset */
	usleep(20000);
	rc_cmd(fd, s, RC_TGT_M16, 20, 0, 0, NULL);	/* audioctl_dsp_enable */
	usleep(5000);
	if (dsp_proc_cmd("boot") != 0)
		fprintf(stderr, "zp100d: DSP reboot failed (see /proc/driver/audio/dsp)\n");
}

/*
 * Line-in monitor: while line-in is the selected input and connected, the DSP
 * driver copies each captured block straight to the output ("monitor 1"),
 * the shortest path to the DAC; other sources wait. Re-sent every few
 * seconds (harmless while on) so a reloaded driver picks it up again.
 */
static int g_mon_sent = -1;
static int64_t g_mon_next_ms;

static void dsp_sync_monitor(const zp100_state_t *s, int64_t now)
{
	int want = (s->input_linein && s->linein_connected && !g_dsp_stopped) ? 1 : 0;

	if (want == g_mon_sent && now < g_mon_next_ms) return;
	g_mon_next_ms = now + 5000;
	if (dsp_proc_cmd(want ? "monitor 1" : "monitor 0") == 0) {
		if (want != g_mon_sent)
			fprintf(stderr, "zp100d: line-in monitor %s\n", want ? "on" : "off");
		g_mon_sent = want;
	}
}

static void rc_set_led(int fd, zp100_state_t *s, uint8_t colour);

static void rc_push_mute_and_amp(int fd, zp100_state_t *s, bool eff_mute)
{
	uint8_t am = eff_mute ? 1 : 0;

	/* Link down: rc_tick() re-asserts the state once the M16 answers. */
	if (!s->m16_connected) return;

	if (!s->amp_power) {
		/* Mute first, then power down; the DSP driver stops before either */
		dsp_quiesce();
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_AMP_MUTE, am, 1, NULL);
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_AMP_PWR, 0, 1, NULL);
	} else {
		/* Power up first, then bring the DSP back, then set mute */
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_AMP_PWR, 1, 1, NULL);
		dsp_restart(fd, s);
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_AMP_MUTE, am, 1, NULL);
	}
	for (uint32_t ch = 0; ch < 3; ch++) {
		uint32_t cm = eff_mute ? 1 : ((ch == 2 && !s->sub_enabled) ? 1 : 0);
		/* audioctl_codec_mute: data = (channel << 8) | mute, MSB first */
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_CODEC_MUTE, (ch << 8) | cm, 2, NULL);
		/*
		 * The M16 powers up with these DAC channels at -40 dB (0x50) and only
		 * the host raises them, so without this the speaker is 40 dB quiet at
		 * any volume. Volume itself is done in the DSP (command 22); the DAC
		 * stays at 0 dB. Sent with every amp/mute push, which also runs when
		 * the M16 link comes back, so an M16 reset cannot leave it at -40 dB.
		 */
		rc_cmd(fd, s, RC_TGT_M16, RC_M16_CODEC_VOL, ch << 16, 3, NULL);
	}
	/* Front LED: solid white while the amp is in standby, solid orange while it is on. */
	rc_set_led(fd, s, s->amp_power ? RC_LED_ORANGE : RC_LED_WHITE);
}

/* zpevt_poll: R8 cmd 15 -> [1][keymask lo][keymask hi] while events queue. */
static void rc_poll_keys(int fd, zp100_state_t *s)
{
	for (int i = 0; i < 8; i++) {
		uint8_t out[RC_MAX_REPLY];
		int olen = 0;
		int hdr = rc_xfer(fd, s, RC_TGT_R8, RC_R8_KEYS, NULL, 0, out, (int)sizeof(out), &olen);

		if (hdr < 0 || (hdr & 0x1f) != 3 || olen < 3 || out[0] != 1) break;
		/* R8 keys are active-low: idle reads 0x7 and a held key clears its bit
		 * (stock keypad_process_keymask treats bit == 0 as pressed). */
		handle_buttons(fd, s, (uint8_t)(~out[1] & 0x07));
	}
}

static void rc_poll_status(int fd, zp100_state_t *s)
{
	uint32_t v;
	int hdr = rc_cmd(fd, s, RC_TGT_M16, RC_M16_STATUS, 0, 0, &v);

	if (hdr < 0 || !(hdr & RC_HDR_VALID)) return;
	s->hw_status_valid = true;
	s->hw_status = v;
	/* Raw bits; audiodev.o applies its swdet/linedet overrides to 0x800/0x1000. */
	s->sub_connected = (v & ST_SUB) != 0;
	s->linein_connected = (v & ST_LINEIN) != 0;
}

static void rc_poll_faults(int fd, zp100_state_t *s)
{
	uint32_t f, t, o;
	int h1 = rc_cmd(fd, s, RC_TGT_M16, RC_M16_FAULT, 0, 0, &f);
	int h2 = rc_cmd(fd, s, RC_TGT_M16, RC_M16_THERMAL, 0, 0, &t);
	int h3 = rc_cmd(fd, s, RC_TGT_M16, RC_M16_OVLD, 0, 0, &o);

	if (h1 < 0 || h2 < 0 || h3 < 0) return;
	if (!(h1 & h2 & h3 & RC_HDR_VALID)) return;
	/* Meaning of these values is not yet bench-verified: report, don't act. */
	s->hw_faults_valid = true;
	s->hw_fault = f;
	s->hw_thermal = t;
	s->hw_overload = o;
}

static void rc_poll_temp(int fd, zp100_state_t *s)
{
	uint32_t v;
	int hdr = rc_cmd(fd, s, RC_TGT_M16, RC_M16_TEMP, 0, 0, &v);

	if (hdr < 0 || !(hdr & RC_HDR_VALID)) return;
	s->hw_temp_valid = true;
	s->hw_temp = v;
}

/* Front-panel LED: R8 cmd 17 takes 8 pattern steps; all the same = solid. */
static void rc_set_led(int fd, zp100_state_t *s, uint8_t colour)
{
	uint8_t pat[8], out[RC_MAX_REPLY];
	int olen = 0;

	memset(pat, colour, sizeof(pat));
	(void)rc_xfer(fd, s, RC_TGT_R8, RC_R8_LED, pat, (int)sizeof(pat), out, (int)sizeof(out), &olen);
}

static void rc_tick(int fd, zp100_state_t *s)
{
	int64_t now = monotonic_ms();

	if (fd < 0) return;
	if (!s->m16_connected) {
		/* Probe with the version query; back off while nothing answers. */
		if (now < s->rc_next_version_ms) return;
		s->rc_next_version_ms = now + 5000;
		rc_query_string(fd, s, RC_TGT_M16, RC_M16_VERSION, s->m16_version, sizeof(s->m16_version));
		if (!s->m16_connected) return;
		rc_query_string(fd, s, RC_TGT_R8, RC_R8_VERSION, s->r8_version, sizeof(s->r8_version));
		/* Fresh link: re-assert amp/mute state, which also sets the front LED
		 * (the R8 flashes white on its own until told otherwise). */
		m16_push_mute_and_amp(fd, s);
		s->rc_next_keys_ms = s->rc_next_status_ms = s->rc_next_faults_ms = s->rc_next_temp_ms = now;
		return;
	}
	if (s->rc_attention || now >= s->rc_next_keys_ms) {
		s->rc_attention = false;
		rc_poll_keys(fd, s);
		s->rc_next_keys_ms = now + 250;
	}
	check_mute_hold(fd, s);
	if (now >= s->rc_next_status_ms) {
		rc_poll_status(fd, s);
		s->rc_next_status_ms = now + 1000;
	}
	if (now >= s->rc_next_faults_ms) {
		rc_poll_faults(fd, s);
		s->rc_next_faults_ms = now + 5000;
	}
	if (now >= s->rc_next_temp_ms) {
		rc_poll_temp(fd, s);
		s->rc_next_temp_ms = now + 10000;
	}
}

/* Debug: m16_raw <m16|r8> <cmd> [byte ...] (bytes in wire order). */
static void rc_ctl_raw(int fd, zp100_state_t *s, const char *line, char *resp, size_t rcap)
{
	char buf[256], *save = NULL, *tok;
	uint8_t wire[RC_MAX_DATA], out[RC_MAX_REPLY];
	int n = 0, olen = 0, target, hdr;
	long cmd;

	if (g_proto != M16_PROTO_RINCON || fd < 0) {
		snprintf(resp, rcap, "{\"ok\":false,\"error\":\"rincon_link_unavailable\"}\n");
		return;
	}
	snprintf(buf, sizeof(buf), "%s", line);
	strtok_r(buf, " \t\r\n", &save);
	tok = strtok_r(NULL, " \t\r\n", &save);
	if (!tok || (strcmp(tok, "m16") != 0 && strcmp(tok, "r8") != 0)) {
		snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_target\"}\n");
		return;
	}
	target = strcmp(tok, "m16") == 0 ? RC_TGT_M16 : RC_TGT_R8;
	tok = strtok_r(NULL, " \t\r\n", &save);
	cmd = tok ? strtol(tok, NULL, 0) : -1;
	if (cmd < 0 || cmd > 255) {
		snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_cmd\"}\n");
		return;
	}
	while ((tok = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
		long b = strtol(tok, NULL, 0);
		if (n >= RC_MAX_DATA || b < 0 || b > 255) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_data\"}\n");
			return;
		}
		wire[n++] = (uint8_t)b;
	}
	hdr = rc_xfer(fd, s, target, (uint8_t)cmd, wire, n, out, (int)sizeof(out), &olen);
	if (hdr < 0) {
		snprintf(resp, rcap, "{\"ok\":false,\"error\":\"timeout\"}\n");
		return;
	}
	size_t off = (size_t)snprintf(resp, rcap, "{\"ok\":true,\"hdr\":%d,\"valid\":%s,\"data\":[",
	                              hdr, (hdr & RC_HDR_VALID) ? "true" : "false");
	for (int i = 0; i < olen && off + 8 < rcap; i++)
		off += (size_t)snprintf(resp + off, rcap - off, "%s%u", i ? "," : "", out[i]);
	if (off + 4 < rcap) snprintf(resp + off, rcap - off, "]}\n");
}

static bool linein_playing(const zp100_state_t *s)
{
	return s->input_linein && s->linein_connected;
}

static bool audio_is_playing(const zp100_state_t *s)
{
	return s->audio_playing || linein_playing(s);
}

static const char *input_playing_name(const zp100_state_t *s)
{
	if (s->input_linein && s->linein_connected) return "linein";
	if (s->audio_playing) return "sendspin";
	return "idle";
}

static int standby_remaining_s(const zp100_state_t *s)
{
	int64_t elapsed;
	if (s->standby_timeout_s <= 0 || audio_is_playing(s) || s->capture_active || !s->amp_power) return 0;
	elapsed = (monotonic_ms() - s->last_audio_ms) / 1000;
	if (elapsed >= s->standby_timeout_s) return 0;
	return s->standby_timeout_s - (int)elapsed;
}

static void mark_audio_activity(zp100_state_t *s)
{
	s->last_audio_ms = monotonic_ms();
}

static void wake_amp_for_audio(int m16_fd, zp100_state_t *s)
{
	mark_audio_activity(s);
	if (!s->amp_power) {
		s->amp_power = true;
		m16_push_mute_and_amp(m16_fd, s);
	}
}

/* The amp switched by hand: the mute key held down, or the dashboard and API. */
static void set_amp_by_hand(int m16_fd, zp100_state_t *s, bool on)
{
	s->amp_power = on;
	s->amp_held_off = !on;
	if (on) mark_audio_activity(s);
	m16_push_mute_and_amp(m16_fd, s);
}

/* True when a source has just started after NEW_PLAY_GAP_MS of silence. */
static bool new_playback(zp100_state_t *s)
{
	const bool active[3] = { s->audio_playing, linein_playing(s), s->capture_active };
	int64_t now = monotonic_ms();
	bool fresh = false;

	for (int i = 0; i < 3; i++) {
		if (!active[i]) {
			if (s->quiet_since_ms[i] == 0) s->quiet_since_ms[i] = now;
		} else if (s->quiet_since_ms[i] != 0) {
			if (now - s->quiet_since_ms[i] >= NEW_PLAY_GAP_MS) fresh = true;
			s->quiet_since_ms[i] = 0;
		}
	}
	return fresh;
}

static void check_standby(int m16_fd, zp100_state_t *s)
{
	int64_t idle_s;
	if (new_playback(s)) s->amp_held_off = false;
	if (s->amp_held_off) return;
	/* The DSP stops with the amp, so a line-in capture keeps both awake. */
	if (audio_is_playing(s) || s->capture_active) {
		wake_amp_for_audio(m16_fd, s);
		return;
	}
	if (s->standby_timeout_s <= 0 || !s->amp_power) return;
	idle_s = (monotonic_ms() - s->last_audio_ms) / 1000;
	if (idle_s >= s->standby_timeout_s) {
		s->amp_power = false;
		m16_push_mute_and_amp(m16_fd, s);
	}
}

static void state_init(zp100_state_t *s)
{
	memset(s, 0, sizeof(*s));
	s->volume = 35;
	s->mute = false;
	s->amp_power = true;
	s->amp_mute = false;
	s->sub_enabled = true;
	s->crossover_hz = 80;
	s->amp_temp_d10 = 300;
	s->cpu_temp_d10 = 350;
	s->standby_timeout_s = 300;
	s->last_audio_ms = monotonic_ms();
	for (int i = 0; i < 3; i++) s->quiet_since_ms[i] = s->last_audio_ms;
}

static uint8_t vol_to_codec(int vol)
{
	if (vol < 0) vol = 0;
	if (vol > 100) vol = 100;
	return (uint8_t)((vol * 255 + 50) / 100);
}

/*
 * DSP volume. On the ZP100 volume is a DSP gain, as in stock audiodev.o:
 * the zp100_dsp driver takes stock units (-12 = 0 dB, 0.5 dB steps, 180 =
 * silent). This ABI must match package/zp100-dsp/src/zp100_dsp.h.
 */
#define ZP100_DSP_DEV "/dev/dsp_dev"
struct zp100_dsp_volume { int32_t vol; int32_t loudness; };
#define ZP100_DSP_SET_VOLUME _IOW('Z', 22, struct zp100_dsp_volume)

static int32_t ui_to_dsp_vol(int v)
{
	if (v <= 0) return 180;
	if (v > 100) v = 100;
	return -12 + ((100 - v) * 6 + 2) / 5;	/* 100 -> 0 dB, 50 -> -30 dB, 1 -> -60 dB */
}

static void dsp_read_profile(int32_t *bass, int32_t *treble, int32_t *loudness);

/*
 * The 2nd argument of DSP command 22 is never 0 in stock: anacapad sends 1, or 2
 * with its loudness flag set. With 0 the DSP's tone and loudness stage stays
 * off, so bass/treble have no effect.
 */
static int dsp_push_volume(const zp100_state_t *s)
{
	int32_t bass, treble, loudness;
	struct zp100_dsp_volume dv;

	dsp_read_profile(&bass, &treble, &loudness);
	dv.vol = ui_to_dsp_vol(s->volume);
	dv.loudness = loudness ? 2 : 1;
	int fd = open(ZP100_DSP_DEV, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	int rc;

	if (fd < 0) return -1;
	rc = ioctl(fd, ZP100_DSP_SET_VOLUME, &dv);
	close(fd);
	return rc;
}

/*
 * Bass and treble, -10..10 (stock DSP command 15). The dashboard writes them to
 * dsp.conf through /cgi-bin/dsp, which then runs "dsp_sync". The driver keeps
 * them across a DSP reboot and caps boosts near full volume, as stock does.
 */
struct zp100_dsp_tone { int32_t which; int32_t value; };	/* 0 = bass, 1 = treble */
#define ZP100_DSP_SET_TONE _IOW('Z', 15, struct zp100_dsp_tone)

/*
 * Line-in on/off (the dashboard's Line In switch, and the Input selector): kept in
 * linein.conf as enabled=0|1 so it survives a restart. Off by default.
 */
static const char *linein_conf_path(void)
{
	const char *p = getenv("ZP100D_LINEIN_CONF");
	return (p && p[0]) ? p : "/jffs/pp-settings/linein.conf";
}

static bool linein_conf_load(void)
{
	FILE *f = fopen(linein_conf_path(), "r");
	char line[64];
	bool on = false;

	if (!f) return false;
	while (fgets(line, sizeof line, f))
		if (strncmp(line, "enabled=", 8) == 0)
			on = line[8] == '1';
	fclose(f);
	return on;
}

static void linein_conf_save(bool on)
{
	char tmp[256];
	FILE *f;

	if (linein_conf_load() == on && access(linein_conf_path(), F_OK) == 0) return;
	snprintf(tmp, sizeof tmp, "%s.new", linein_conf_path());
	f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "# Line-in on/off. Written by zp100d (dashboard Line In switch).\nenabled=%d\n", on ? 1 : 0);
	if (fflush(f) == 0 && fsync(fileno(f)) == 0 && fclose(f) == 0)
		rename(tmp, linein_conf_path());
	else
		unlink(tmp);
}

static const char *dsp_conf_path(void)
{
	const char *p = getenv("ZP100D_DSP_CONF");
	return (p && p[0]) ? p : "/jffs/pp-settings/dsp.conf";
}

static int32_t clamp_tone(long v)
{
	return v < -10 ? -10 : v > 10 ? 10 : (int32_t)v;
}

/* bass=, treble= and loudness= from dsp.conf; a missing file or line means flat, off. */
static void dsp_read_profile(int32_t *bass, int32_t *treble, int32_t *loudness)
{
	char line[96];
	FILE *f = fopen(dsp_conf_path(), "r");

	*bass = *treble = *loudness = 0;
	if (!f) return;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "bass=", 5) == 0)
			*bass = clamp_tone(strtol(line + 5, NULL, 10));
		else if (strncmp(line, "treble=", 7) == 0)
			*treble = clamp_tone(strtol(line + 7, NULL, 10));
		else if (strncmp(line, "loudness=", 9) == 0)
			*loudness = strtol(line + 9, NULL, 10) != 0;
	}
	fclose(f);
}

static int dsp_push_tone(int32_t bass, int32_t treble)
{
	struct zp100_dsp_tone t;
	int fd = open(ZP100_DSP_DEV, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	int rc;

	if (fd < 0) return -1;
	t.which = 0;
	t.value = bass;
	rc = ioctl(fd, ZP100_DSP_SET_TONE, &t);
	if (rc == 0) {
		t.which = 1;
		t.value = treble;
		rc = ioctl(fd, ZP100_DSP_SET_TONE, &t);
	}
	close(fd);
	return rc;
}

/*
 * Parametric EQ: peq1= .. peq5= in dsp.conf, each "freq:gain:q" (50..16000 Hz,
 * -15.0..15.0 dB, Q 0.3..10; gain 0 = off). processor= and dest= add the filters
 * of an amplifier and a speaker from dsp-voicing.conf. The DSP holds ten filters
 * in all (five with an older driver); the speaker's go in first. eq60= .. eq12k= (steps of 1.5 dB) are the fixed bands of older
 * profiles and set the same five filters.
 * Each filter is an RBJ peaking biquad that the zp100_dsp driver runs inside
 * the DSP after the stock tone stages (its EQ patch). The DSP's biquad takes Q14
 * coefficients {b0, b1, b2, -a1, -a2}. At low frequencies plain rounding to Q14
 * moves the peak a lot, so there the nearest coefficients are searched for the
 * best fit to the designed curve, with the DC gain kept at exactly 1. Even so,
 * the centre can only land near 55 * sqrt(n) Hz (55, 78, 95, 110, ...), which
 * is why 50 Hz is the lowest frequency. No libm. This ABI must match
 * package/zp100-dsp/src/zp100_dsp.h.
 */
#define ZP100_EQ_BANDS 5		/* the user's own, and all an older driver takes */
#define ZP100_EQ_TOTAL 10
struct zp100_dsp_eq { int32_t mask; int16_t coef[ZP100_EQ_BANDS][5]; };
struct zp100_dsp_eq10 { int32_t mask; int16_t coef[ZP100_EQ_TOTAL][5]; };
#define ZP100_DSP_SET_EQ _IOW('Z', 70, struct zp100_dsp_eq)
#define ZP100_DSP_SET_EQ10 _IOW('Z', 71, struct zp100_dsp_eq10)

/* Valve warmth (driver ABI, Q12 factors; ENOTTY on older drivers). */
struct zp100_dsp_warm { int32_t k2, k3, kl; };
#define ZP100_DSP_SET_WARM _IOW('Z', 72, struct zp100_dsp_warm)

#define EQ_FS 44100.0
#define EQ_FMIN 50
#define EQ_FMAX 16000
#define EQ_QMIN 0.3
#define EQ_QMAX 10.0
#define EQ_PI 3.14159265358979323846
#define EQ_ONE 16384

struct eq_filter { double f0, q; int tenths; };	/* gain in 0.1 dB, 0 = off */

/* The fixed bands of older profiles. */
static const struct { const char *key; double f0, q; } eq_old[ZP100_EQ_BANDS] = {
	{ "eq60=", 60, 0.7 }, { "eq250=", 250, 0.7 }, { "eq1k=", 1000, 0.7 },
	{ "eq4k=", 4000, 0.7 }, { "eq12k=", 12000, 1.0 },
};

/* sin(x) for 0 <= x <= pi. */
static double eq_sin(double x)
{
	double t, sum, x2;
	int k;

	if (x > EQ_PI / 2) x = EQ_PI - x;
	x2 = x * x;
	t = sum = x;
	for (k = 1; k < 10; k++) {
		t *= -x2 / ((2 * k) * (2 * k + 1));
		sum += t;
	}
	return sum;
}

static double eq_cos(double x)	/* 0 <= x <= pi */
{
	double y = EQ_PI / 2 - x;
	return y >= 0 ? eq_sin(y) : -eq_sin(-y);
}

/* |H(e^jw)|^2 for normalised b[3], a[3] (a[0] = 1). */
static double eq_mag2(const double *b, const double *a, double w)
{
	double c = eq_cos(w), sn = eq_sin(w), c2 = c * c - sn * sn, s2 = 2 * c * sn;
	double nr = b[0] + b[1] * c + b[2] * c2, ni = -(b[1] * sn + b[2] * s2);
	double dr = a[0] + a[1] * c + a[2] * c2, di = -(a[1] * sn + a[2] * s2);

	return (nr * nr + ni * ni) / (dr * dr + di * di);
}

static void eq_design(double f0, double q, int tenths, double *b, double *a)
{
	double A = 1, w = 2 * EQ_PI * f0 / EQ_FS, al = eq_sin(w) / (2 * q), c = eq_cos(w), a0;
	int i, n = tenths < 0 ? -tenths : tenths;

	for (i = 0; i < n; i++)
		A *= 1.0057730630017383;	/* 10^(0.1/40): A = 10^(dB/40) */
	if (tenths < 0) A = 1 / A;
	a0 = 1 + al / A;
	b[0] = (1 + al * A) / a0; b[1] = -2 * c / a0; b[2] = (1 - al * A) / a0;
	a[0] = 1; a[1] = -2 * c / a0; a[2] = (1 - al / A) / a0;
}

static int eq_fits16(long v) { return v >= -32768 && v <= 32767; }

static long eq_round(double v) { return v < 0 ? -(long)(-v + 0.5) : (long)(v + 0.5); }

/* Q14 coefficients for one filter; 0 if they do not fit (a strong, wide boost up high). */
static int eq_filter_coef(const struct eq_filter *p, int16_t out[5])
{
	double b[3], a[3], qb[3], qa[3], grid_w[25], tgt[25], best = 1e30;
	long rb0, rb2, ra1, ra2, best_c[5];
	int n = 0, k, d1, d2, e0, e2, span;
	double f0 = p->f0, up = p->q > 1.5 ? 1.0594630943592953 : 1.189207115002721;	/* 2^(1/12), 2^(1/4) */

	eq_design(f0, p->q, p->tenths, b, a);
	rb0 = eq_round(b[0] * EQ_ONE); rb2 = eq_round(b[2] * EQ_ONE);
	ra1 = eq_round(-a[1] * EQ_ONE); ra2 = eq_round(-a[2] * EQ_ONE);
	for (k = -12; k <= 12; k++) {
		double f = f0, m = k < 0 ? 1 / up : up;
		int j;

		for (j = 0; j < (k < 0 ? -k : k); j++) f *= m;
		if (f < 10 || f > 20000) continue;
		grid_w[n] = 2 * EQ_PI * f / EQ_FS;
		tgt[n] = eq_mag2(b, a, grid_w[n]);
		n++;
	}
	span = f0 < 500 ? 1 : 0;
	best_c[0] = rb0; best_c[2] = rb2; best_c[3] = ra1; best_c[4] = ra2;
	best_c[1] = (EQ_ONE - ra1 - ra2) - rb0 - rb2;
	for (d1 = -4 * span; d1 <= 4 * span; d1++)
	for (d2 = -4 * span; d2 <= 4 * span; d2++)
	for (e0 = -3 * span; e0 <= 3 * span; e0++)
	for (e2 = -3 * span; e2 <= 3 * span; e2++) {
		long c0 = rb0 + e0, c2 = rb2 + e2, c3 = ra1 + d1, c4 = ra2 + d2;
		long c1 = (EQ_ONE - c3 - c4) - c0 - c2;	/* DC gain exactly 1 */
		double worst = 1;

		/* Poles inside the unit circle: |a2| < 1, |a1| < 1 + a2. */
		qa[0] = 1; qa[1] = -(double)c3 / EQ_ONE; qa[2] = -(double)c4 / EQ_ONE;
		if (qa[2] >= 1 || qa[2] <= -1 || (qa[1] < 0 ? -qa[1] : qa[1]) >= 1 + qa[2])
			continue;
		qb[0] = (double)c0 / EQ_ONE; qb[1] = (double)c1 / EQ_ONE; qb[2] = (double)c2 / EQ_ONE;
		for (k = 0; k < n && worst < best; k++) {
			double r = eq_mag2(qb, qa, grid_w[k]) / tgt[k];

			if (r < 1) r = 1 / r;
			if (r > worst) worst = r;
		}
		if (worst < best) {
			best = worst;
			best_c[0] = c0; best_c[1] = c1; best_c[2] = c2; best_c[3] = c3; best_c[4] = c4;
		}
	}
	for (k = 0; k < 5; k++) {
		if (!eq_fits16(best_c[k])) return 0;
		out[k] = (int16_t)best_c[k];
	}
	return 1;
}

/* "freq:gain:q" into p. Anything malformed or out of range turns the filter off. */
static void eq_parse(const char *v, struct eq_filter *p)
{
	char *e;
	double f, g, q;

	p->f0 = 1000; p->q = 1; p->tenths = 0;
	f = strtod(v, &e);
	if (e == v || *e != ':') return;
	v = e + 1;
	g = strtod(v, &e);
	if (e == v || *e != ':') return;
	v = e + 1;
	q = strtod(v, &e);
	if (e == v || (*e && *e != '\n' && *e != '\r')) return;
	if (!(f >= EQ_FMIN && f <= EQ_FMAX && g >= -15 && g <= 15 && q >= EQ_QMIN && q <= EQ_QMAX))
		return;
	p->f0 = f; p->q = q; p->tenths = (int)eq_round(g * 10);
}

static void dsp_read_eq(struct eq_filter flt[ZP100_EQ_BANDS])
{
	char line[96];
	FILE *f = fopen(dsp_conf_path(), "r");
	int b;

	for (b = 0; b < ZP100_EQ_BANDS; b++) {
		flt[b].f0 = eq_old[b].f0; flt[b].q = eq_old[b].q; flt[b].tenths = 0;
	}
	if (!f) return;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "peq", 3) == 0 && line[3] >= '1' && line[3] < '1' + ZP100_EQ_BANDS && line[4] == '=')
			eq_parse(line + 5, &flt[line[3] - '1']);
		for (b = 0; b < ZP100_EQ_BANDS; b++) {
			size_t n = strlen(eq_old[b].key);

			if (strncmp(line, eq_old[b].key, n) == 0) {
				flt[b].f0 = eq_old[b].f0; flt[b].q = eq_old[b].q;
				flt[b].tenths = 15 * clamp_tone(strtol(line + n, NULL, 10));
			}
		}
	}
	fclose(f);
}

#define EQ_VOICE_MAX 4

/* The filters of "kind|id|label|f:g:q f:g:q ..." in dsp-voicing.conf; the number found. */
static int eq_voice(const char *kind, const char *id, struct eq_filter out[EQ_VOICE_MAX])
{
	const char *path = getenv("ZP100D_DSP_VOICING");
	char line[256], *k, *i, *v, *t, *sp;
	FILE *f = fopen(path && path[0] ? path : "/etc/dsp-voicing.conf", "r");
	int n = 0;

	if (!f) return 0;
	while (n == 0 && fgets(line, sizeof(line), f)) {
		k = line;
		if (*k == '#' || !(i = strchr(k, '|'))) continue;
		*i++ = 0;
		if (!(v = strchr(i, '|'))) continue;
		*v++ = 0;
		if (strcmp(k, kind) != 0 || strcmp(i, id) != 0 || !(v = strchr(v, '|'))) continue;
		if ((t = strchr(v + 1, '|'))) *t = 0;	/* the warmth field is eq_warm()'s */
		for (t = strtok_r(v + 1, " \r\n", &sp); t && n < EQ_VOICE_MAX; t = strtok_r(NULL, " \r\n", &sp)) {
			eq_parse(t, &out[n]);
			if (out[n].tenths) n++;
		}
	}
	fclose(f);
	return n;
}

/*
 * The 5th field of a proc line, "h2:h3:low": per cent of 2nd and 3rd harmonic
 * at full scale, and of 3rd harmonic from the output transformer in the deep
 * bass. For y = x + a x^2 the 2nd harmonic is a/2, for b x^3 the 3rd is b/4.
 */
static void eq_warm(const char *id, struct zp100_dsp_warm *w)
{
	const char *path = getenv("ZP100D_DSP_VOICING");
	char line[256], key[40], *p;
	double h2, h3, low;
	size_t n;
	int k;
	FILE *f = fopen(path && path[0] ? path : "/etc/dsp-voicing.conf", "r");

	memset(w, 0, sizeof(*w));
	if (!f) return;
	n = (size_t)snprintf(key, sizeof(key), "proc|%s|", id);
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, n) != 0) continue;
		for (p = line, k = 0; p && k < 4; k++)
			if ((p = strchr(p, '|'))) p++;
		if (p && sscanf(p, "%lf:%lf:%lf", &h2, &h3, &low) == 3 &&
		    h2 >= 0 && h2 <= 3 && h3 >= 0 && h3 <= 3 && low >= 0 && low <= 3) {
			w->k2 = (int32_t)eq_round(h2 / 100 * 2 * 4096);
			w->k3 = (int32_t)eq_round(h3 / 100 * 4 * 4096);
			w->kl = (int32_t)eq_round(low / 100 * 4 * 4096);
		}
		break;
	}
	fclose(f);
}

struct eq_result { const char *warm; struct zp100_dsp_warm wk; int used, skipped, full; char processor[24], dest[24]; };

/*
 * Speaker, amplifier, then the user's filters, to the DSP. "ok", "unsupported"
 * (the DSP program has no EQ, or an old driver) or "unavailable". skipped/full:
 * bit n = the user's filter n+1 is left out because its coefficients do not
 * fit / because the DSP has no filter left.
 */
static const char *dsp_push_eq(const struct eq_filter user[ZP100_EQ_BANDS], struct eq_result *r)
{
	struct eq_filter v[2 * EQ_VOICE_MAX];
	struct zp100_dsp_eq10 e;
	struct zp100_dsp_eq old;
	char line[96];
	int b, n, fd, rc, err, slot[ZP100_EQ_BANDS];
	FILE *f = fopen(dsp_conf_path(), "r");

	memset(&e, 0, sizeof(e));
	memset(r, 0, sizeof(*r));
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (strncmp(line, "processor=", 10) == 0)
			snprintf(r->processor, sizeof(r->processor), "%.23s", line + 10);
		else if (strncmp(line, "dest=", 5) == 0)
			snprintf(r->dest, sizeof(r->dest), "%.23s", line + 5);
	}
	if (f) fclose(f);
	n = eq_voice("dest", r->dest, v);
	n += eq_voice("proc", r->processor, v + n);
	for (b = 0; b < n; b++)
		if (r->used < ZP100_EQ_TOTAL && eq_filter_coef(&v[b], e.coef[r->used])) r->used++;
	for (b = 0; b < ZP100_EQ_BANDS; b++) {
		int16_t c[5];

		slot[b] = -1;
		if (user[b].tenths == 0) continue;
		if (!eq_filter_coef(&user[b], c)) r->skipped |= 1 << b;
		else if (r->used == ZP100_EQ_TOTAL) r->full |= 1 << b;
		else {
			memcpy(e.coef[r->used], c, sizeof(c));
			slot[b] = r->used++;
		}
	}
	if (r->used < ZP100_EQ_TOTAL)	/* a filter that did not fit may have left a trace */
		memset(e.coef[r->used], 0, sizeof(e.coef[0]) * (size_t)(ZP100_EQ_TOTAL - r->used));
	e.mask = (1 << r->used) - 1;
	eq_warm(r->processor, &r->wk);
	r->warm = "unavailable";
	fd = open(ZP100_DSP_DEV, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return "unavailable";
	if (ioctl(fd, ZP100_DSP_SET_WARM, &r->wk) == 0)
		r->warm = r->wk.k2 || r->wk.k3 || r->wk.kl ? "on" : "off";
	else if (errno == ENOTTY)
		r->warm = "unsupported";
	rc = ioctl(fd, ZP100_DSP_SET_EQ10, &e);
	err = errno;
	if (rc != 0 && err == ENOTTY) {	/* older driver: the first five */
		old.mask = e.mask & ((1 << ZP100_EQ_BANDS) - 1);
		memcpy(old.coef, e.coef, sizeof(old.coef));
		for (b = 0; b < ZP100_EQ_BANDS; b++)
			if (slot[b] >= ZP100_EQ_BANDS) r->full |= 1 << b;
		if (r->used > ZP100_EQ_BANDS) r->used = ZP100_EQ_BANDS;
		rc = ioctl(fd, ZP100_DSP_SET_EQ, &old);
		err = errno;
	}
	close(fd);
	if (rc == 0) return "ok";
	return (err == EOPNOTSUPP || err == ENOTTY) ? "unsupported" : "unavailable";
}

static void m16_push_volume(int m16_fd, zp100_state_t *s)
{
	(void)dsp_push_volume(s);
	if (m16_fd < 0) return;
	/* Real hardware: volume is the DSP's job; rc_push_mute_and_amp() holds the
	 * CS42416 DAC at 0 dB. */
	if (g_proto == M16_PROTO_RINCON) return;
	uint8_t cv = vol_to_codec(s->volume);
	for (uint8_t ch = 0; ch < 3; ch++) {
		uint8_t pl[2] = { ch, cv };
		zpxl_send(m16_fd, ZPXL_T_REQ, 18, ++s->seq, pl, 2);
	}
}

static void m16_push_mute_and_amp(int m16_fd, zp100_state_t *s)
{
	if (m16_fd < 0) return;
	bool eff_mute = s->mute || s->auto_muted || !s->amp_power;
	s->amp_mute = eff_mute;
	if (g_proto == M16_PROTO_RINCON) {
		rc_push_mute_and_amp(m16_fd, s, eff_mute);
		return;
	}
	uint8_t pwr = s->amp_power ? 1 : 0;
	uint8_t am  = eff_mute ? 1 : 0;
	if (!s->amp_power) {
		/* Mute first, then power down */
		zpxl_send(m16_fd, ZPXL_T_REQ, 12, ++s->seq, &am, 1);
		zpxl_send(m16_fd, ZPXL_T_REQ, 28, ++s->seq, &pwr, 1);
	} else {
		/* Power up first, then set mute */
		zpxl_send(m16_fd, ZPXL_T_REQ, 28, ++s->seq, &pwr, 1);
		zpxl_send(m16_fd, ZPXL_T_REQ, 12, ++s->seq, &am, 1);
	}
	for (uint8_t ch = 0; ch < 3; ch++) {
		uint8_t cm = eff_mute ? 1 : ((ch == 2 && !s->sub_enabled) ? 1 : 0);
		uint8_t pl[2] = { ch, cm };
		zpxl_send(m16_fd, ZPXL_T_REQ, 16, ++s->seq, pl, 2);
	}
}

static void handle_buttons(int m16_fd, zp100_state_t *s, uint8_t km)
{
	uint8_t pressed = (uint8_t)(km & ~s->prev_keymask);
	uint8_t released = (uint8_t)(~km & s->prev_keymask);
	s->prev_keymask = km;
	s->keymask = km;

	if (pressed & KEY_VOLUP) {
		s->volume += 5;
		if (s->volume > 100) s->volume = 100;
		if (s->mute && !s->auto_muted) s->mute = false;
		m16_push_volume(m16_fd, s);
		m16_push_mute_and_amp(m16_fd, s);
	}
	if (pressed & KEY_VOLDOWN) {
		s->volume -= 5;
		if (s->volume < 0) s->volume = 0;
		m16_push_volume(m16_fd, s);
	}
	/* Mute acts on release: only then is it known not to be a hold. */
	if (pressed & KEY_MUTE) {
		s->mute_down_ms = monotonic_ms();
		s->mute_hold_done = false;
	}
	if ((released & KEY_MUTE) && !s->mute_hold_done) {
		s->mute = !s->mute;
		m16_push_mute_and_amp(m16_fd, s);
	}
}

/* The mute key held for MUTE_HOLD_MS: switch the amp, without waiting for the release. */
static void check_mute_hold(int m16_fd, zp100_state_t *s)
{
	bool on = !s->amp_power;

	if (!(s->keymask & KEY_MUTE) || s->mute_hold_done) return;
	if (monotonic_ms() - s->mute_down_ms < MUTE_HOLD_MS) return;
	if (g_proto == M16_PROTO_RINCON) {
		/* Ask the R8 what is held now, so a lost release cannot switch the amp. */
		uint8_t out[RC_MAX_REPLY];
		int olen = 0;
		int hdr = rc_xfer(m16_fd, s, RC_TGT_R8, RC_R8_KEYS_NOW, NULL, 0, out, (int)sizeof(out), &olen);

		if (hdr < 0 || !(hdr & RC_HDR_VALID) || olen < 1) return;
		handle_buttons(m16_fd, s, (uint8_t)(~out[0] & 0x07));
		if (!(s->keymask & KEY_MUTE)) return;
	}
	s->mute_hold_done = true;
	/* Switched on at the speaker means sound is wanted: do not come back muted. */
	if (on) s->mute = false;
	fprintf(stderr, "zp100d: mute key held, amp %s\n", on ? "on" : "off");
	set_amp_by_hand(m16_fd, s, on);
}

static void check_fault_automute(int m16_fd, zp100_state_t *s)
{
	bool any = (s->fault || s->thermal || s->overload);
	if (any && !s->auto_muted) {
		s->auto_muted = true;
		m16_push_mute_and_amp(m16_fd, s);
	} else if (!any && s->auto_muted) {
		s->auto_muted = false;
		m16_push_mute_and_amp(m16_fd, s);
	}
}

static void handle_m16_frame(int m16_fd, zp100_state_t *s, const zpxl_frame_t *f)
{
	if (f->type != ZPXL_T_RSP && f->type != ZPXL_T_EVT) return;
	switch (f->cmd) {
	case 9:
		if (f->len >= 1) { s->fault = f->pl[0]; check_fault_automute(m16_fd, s); }
		break;
	case 10:
		if (f->len >= 1) { s->thermal = f->pl[0]; check_fault_automute(m16_fd, s); }
		break;
	case 33:
		if (f->len >= 1) { s->overload = f->pl[0]; check_fault_automute(m16_fd, s); }
		break;
	case 15:
		if (f->len >= 2) {
			uint16_t rep = (uint16_t)(f->pl[0] | (f->pl[1] << 8));
			if ((rep & 0x1F) == 3) {
				handle_buttons(m16_fd, s, (uint8_t)((rep >> 8) & 0x1F));
			}
		}
		break;
	case 27:
		if (f->len >= 2) {
			uint16_t bits = (uint16_t)(f->pl[0] | (f->pl[1] << 8));
			s->sub_connected = (bits & ST_SUB) != 0;
			s->linein_connected = (bits & ST_LINEIN) != 0;
			s->amp_power = (bits & ST_AMP_PWR) != 0;
			s->amp_mute = (bits & ST_AMP_MUTE) != 0;
		}
		break;
	case 30:
		if (f->len >= 4) {
			s->amp_temp_d10 = (int16_t)(f->pl[0] | (f->pl[1] << 8));
			s->cpu_temp_d10 = (int16_t)(f->pl[2] | (f->pl[3] << 8));
		}
		break;
	default:
		break;
	}
}

static void json_escape(const char *in, char *out, size_t cap)
{
	size_t n = 0;
	for (; *in && n + 2 < cap; in++) {
		if (*in == '"' || *in == '\\') out[n++] = '\\';
		out[n++] = *in;
	}
	out[n] = '\0';
}

static void format_status_json(const zp100_state_t *s, char *out, size_t cap)
{
	size_t off;
	char m16v[2 * RC_MAX_REPLY + 1], r8v[2 * RC_MAX_REPLY + 1];
	char temp[16], ctemp[16];
	bool rincon = g_proto == M16_PROTO_RINCON;

	/* Real hardware temperature encoding is unverified: report null, raw below. */
	if (rincon) {
		snprintf(temp, sizeof(temp), "null");
		snprintf(ctemp, sizeof(ctemp), "null");
	} else {
		snprintf(temp, sizeof(temp), "%.1f", s->amp_temp_d10 / 10.0);
		snprintf(ctemp, sizeof(ctemp), "%.1f", s->cpu_temp_d10 / 10.0);
	}
	off = (size_t)snprintf(out, cap,
	         "{\"ok\":true,\"volume\":%d,\"mute\":%s,\"amp_power\":%s,\"amp_mute\":%s,"
	         "\"fault\":%d,\"thermal\":%d,\"overload\":%d,\"auto_muted\":%s,"
	         "\"amp_temp_c\":%s,\"cpu_temp_c\":%s,"
	         "\"sub_connected\":%s,\"sub_enabled\":%s,\"crossover_hz\":%d,"
	         "\"linein_connected\":%s,\"linein_passthrough\":%s,\"capture_active\":%s,"
	         "\"input\":\"%s\",\"playing\":%s,\"input_playing\":\"%s\","
	         "\"standby_timeout_s\":%d,\"standby_remaining_s\":%d,"
	         "\"lineout_mode\":\"%s\",\"keymask\":%u,\"m16_connected\":%s",
	         s->volume, s->mute ? "true" : "false",
	         s->amp_power ? "true" : "false", s->amp_mute ? "true" : "false",
	         s->fault, s->thermal, s->overload, s->auto_muted ? "true" : "false",
	         temp, ctemp,
	         s->sub_connected ? "true" : "false", s->sub_enabled ? "true" : "false",
	         s->crossover_hz,
	         s->linein_connected ? "true" : "false",
	         s->linein_passthrough ? "true" : "false",
	         s->capture_active ? "true" : "false",
	         s->input_linein ? "linein" : "sendspin",
	         audio_is_playing(s) ? "true" : "false",
	         input_playing_name(s),
	         s->standby_timeout_s, standby_remaining_s(s),
	         s->lineout_fixed ? "fixed" : "variable",
	         (unsigned)s->keymask, s->m16_connected ? "true" : "false");
	if (off >= cap) return;

	json_escape(s->m16_version, m16v, sizeof(m16v));
	json_escape(s->r8_version, r8v, sizeof(r8v));
	off += (size_t)snprintf(out + off, cap - off,
	         ",\"m16_proto\":\"%s\",\"hw_volume\":%s,"
	         "\"m16_version\":\"%s\",\"r8_version\":\"%s\"",
	         rincon ? "rincon" : "zpxl", rincon ? "false" : "true", m16v, r8v);
	if (off >= cap) return;
	if (rincon && s->hw_status_valid)
		off += (size_t)snprintf(out + off, cap - off, ",\"hw_status\":%u", (unsigned)s->hw_status);
	else
		off += (size_t)snprintf(out + off, cap - off, ",\"hw_status\":null");
	if (off >= cap) return;
	if (rincon && s->hw_faults_valid)
		off += (size_t)snprintf(out + off, cap - off,
		         ",\"hw_fault\":%u,\"hw_thermal\":%u,\"hw_overload\":%u",
		         (unsigned)s->hw_fault, (unsigned)s->hw_thermal, (unsigned)s->hw_overload);
	else
		off += (size_t)snprintf(out + off, cap - off,
		         ",\"hw_fault\":null,\"hw_thermal\":null,\"hw_overload\":null");
	if (off >= cap) return;
	if (rincon && s->hw_temp_valid)
		off += (size_t)snprintf(out + off, cap - off, ",\"hw_temp\":%u", (unsigned)s->hw_temp);
	else
		off += (size_t)snprintf(out + off, cap - off, ",\"hw_temp\":null");
	if (off >= cap) return;
	snprintf(out + off, cap - off, "}\n");
}

static void handle_ctl_cmd(int m16_fd, zp100_state_t *s, const char *line, char *resp, size_t rcap)
{
	char cmd[32] = {0}, arg[32] = {0};
	int n = sscanf(line, "%31s %31s", cmd, arg);
	if (n < 1) {
		snprintf(resp, rcap, "{\"ok\":false,\"error\":\"empty_command\"}\n");
		return;
	}
	if (strcmp(cmd, "status") == 0) {
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "m16_raw") == 0) {
		rc_ctl_raw(m16_fd, s, line, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_volume") == 0 && n == 2) {
		int v = atoi(arg);
		if (v < 0 || v > 100) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"volume_range\"}\n");
			return;
		}
		s->volume = v;
		m16_push_volume(m16_fd, s);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "dsp_power") == 0 && n == 2) {
		/* M16 holds the DSP reset line: cmd 19 = reset, 20 = enable (stock
		 * audioctl_dsp_reset / audioctl_dsp_enable, no data bytes). */
		int on = atoi(arg) != 0, hdr;
		if (g_proto != M16_PROTO_RINCON || m16_fd < 0) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"rincon_link_unavailable\"}\n");
			return;
		}
		if (!on)
			dsp_quiesce();	/* never reset the DSP under a running driver */
		hdr = rc_cmd(m16_fd, s, RC_TGT_M16, on ? 20 : 19, 0, 0, NULL);
		if (hdr < 0)
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"timeout\"}\n");
		else
			snprintf(resp, rcap, "{\"ok\":true,\"dsp_power\":%d,\"hdr\":%d}\n", on, hdr);
		return;
	}
	if (strcmp(cmd, "dsp_sync") == 0) {
		/* Volume and tone to the DSP: run by S55dsp after insmod, and by
		 * /cgi-bin/dsp after it saves bass/treble. */
		int32_t bass, treble, loudness;
		struct eq_filter flt[ZP100_EQ_BANDS];
		struct eq_result r;
		int b, ok;
		size_t off;
		const char *eq;

		dsp_read_profile(&bass, &treble, &loudness);
		dsp_read_eq(flt);
		ok = dsp_push_tone(bass, treble) == 0 && dsp_push_volume(s) == 0;
		eq = dsp_push_eq(flt, &r);
		off = (size_t)snprintf(resp, rcap, "{\"ok\":%s,%s\"bass\":%d,\"treble\":%d,\"loudness\":%d,"
			 "\"eq\":\"%s\",\"processor\":\"%s\",\"dest\":\"%s\",\"eq_used\":%d,\"eq_skipped\":%d,\"eq_full\":%d,"
			 "\"warm\":\"%s\",\"warm_k\":[%d,%d,%d],\"peq\":[",
			 ok ? "true" : "false", ok ? "" : "\"error\":\"dsp_unavailable\",",
			 (int)bass, (int)treble, (int)loudness, eq, r.processor, r.dest, r.used, r.skipped, r.full,
			 r.warm, (int)r.wk.k2, (int)r.wk.k3, (int)r.wk.kl);
		for (b = 0; b < ZP100_EQ_BANDS && off < rcap; b++)
			off += (size_t)snprintf(resp + off, rcap - off, "%s\"%.0f:%.1f:%.2f\"", b ? "," : "",
						flt[b].f0, flt[b].tenths / 10.0, flt[b].q);
		if (off < rcap) snprintf(resp + off, rcap - off, "]}\n");
		return;
	}
	if (strcmp(cmd, "set_mute") == 0 && n == 2) {
		s->mute = (atoi(arg) != 0);
		m16_push_mute_and_amp(m16_fd, s);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_amp") == 0 && n == 2) {
		set_amp_by_hand(m16_fd, s, atoi(arg) != 0);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_sub") == 0 && n == 2) {
		s->sub_enabled = (atoi(arg) != 0);
		m16_push_mute_and_amp(m16_fd, s);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_lineout") == 0 && n == 2) {
		if (strcmp(arg, "fixed") == 0) s->lineout_fixed = true;
		else if (strcmp(arg, "variable") == 0) s->lineout_fixed = false;
		else { snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_lineout\"}\n"); return; }
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_linein") == 0 && n == 2) {
		s->linein_passthrough = (atoi(arg) != 0);
		s->input_linein = s->linein_passthrough;
		linein_conf_save(s->input_linein);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_input") == 0 && n == 2) {
		if (strcmp(arg, "linein") == 0) {
			s->input_linein = true;
			s->linein_passthrough = true;
		} else if (strcmp(arg, "sendspin") == 0) {
			s->input_linein = false;
			s->linein_passthrough = false;
		} else {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_input\"}\n");
			return;
		}
		linein_conf_save(s->input_linein);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "set_standby") == 0 && n == 2) {
		int v = atoi(arg);
		if (v < 0 || v > 86400) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_standby\"}\n");
			return;
		}
		s->standby_timeout_s = v;
		mark_audio_activity(s);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "capture_active") == 0 && n == 2) {
		if (strcmp(arg, "0") != 0 && strcmp(arg, "1") != 0) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_capture_active\"}\n");
			return;
		}
		s->capture_active = (arg[0] == '1');
		if (s->capture_active) check_standby(m16_fd, s);
		else mark_audio_activity(s);
		format_status_json(s, resp, rcap);
		return;
	}
	if (strcmp(cmd, "audio_active") == 0 && n == 2) {
		if (strcmp(arg, "0") != 0 && strcmp(arg, "1") != 0) {
			snprintf(resp, rcap, "{\"ok\":false,\"error\":\"bad_audio_active\"}\n");
			return;
		}
		s->audio_playing = (arg[0] == '1');
		if (s->audio_playing) check_standby(m16_fd, s);
		else mark_audio_activity(s);
		format_status_json(s, resp, rcap);
		return;
	}
	snprintf(resp, rcap, "{\"ok\":false,\"error\":\"unknown_command\"}\n");
}

/* ---------- Transport helpers ---------- */
static int open_unix_server(const char *path)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0) return -1;
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	unlink(path);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int open_unix_client(const char *path)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int open_tcp_client(const char *spec)
{
	/* spec: "tcp://IP:PORT" */
	const char *p = spec + 6;
	const char *colon = strchr(p, ':');
	if (!colon) return -1;
	char host[64];
	size_t hlen = (size_t)(colon - p);
	if (hlen == 0 || hlen >= sizeof(host)) return -1;
	memcpy(host, p, hlen);
	host[hlen] = '\0';
	int port = atoi(colon + 1);
	if (port <= 0 || port > 65535) return -1;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) { close(fd); return -1; }
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
	fcntl(fd, F_SETFL, O_NONBLOCK);
	return fd;
}

static int open_serial(const char *path)
{
	int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) return -1;
	struct termios tio;
	if (tcgetattr(fd, &tio) == 0) {
		cfmakeraw(&tio);
		tio.c_cflag |= (CLOCAL | CREAD | CS8);
		tio.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
		cfsetispeed(&tio, RC_BAUD);
		cfsetospeed(&tio, RC_BAUD);
		tcsetattr(fd, TCSANOW, &tio);
	}
	return fd;
}

/* Built-in client mode: zp100d --ctl [--sock PATH] <cmd> [arg] */
static int run_ctl_client(const char *sock_path, int argc, char **argv)
{
	int fd = open_unix_client(sock_path);
	if (fd < 0) {
		printf("{\"ok\":false,\"error\":\"zp100d_unreachable\"}\n");
		return 1;
	}
	char req[256] = {0};
	size_t off = 0;
	for (int i = 0; i < argc && off + 2 < sizeof(req); i++) {
		off += (size_t)snprintf(req + off, sizeof(req) - off, "%s%s", i ? " " : "", argv[i]);
	}
	if (off + 1 < sizeof(req)) { req[off++] = '\n'; req[off] = '\0'; }
	if (write(fd, req, off) < 0) { close(fd); return 1; }

	char resp[4096];
	size_t got = 0;
	for (;;) {
		ssize_t r = read(fd, resp + got, sizeof(resp) - 1 - got);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		got += (size_t)r;
		if (got >= sizeof(resp) - 1) break;
	}
	close(fd);
	if (got == 0) return 1;
	resp[got] = '\0';
	fputs(resp, stdout);
	return 0;
}

static void poll_m16_once(int m16_fd, zp100_state_t *s)
{
	if (m16_fd < 0) return;
	/* Poll buttons (15), status bits (27), faults (9,10,33), temp (30) */
	static const uint8_t cmds[] = { 15, 27, 9, 10, 33, 30 };
	for (size_t i = 0; i < sizeof(cmds); i++) {
		zpxl_send(m16_fd, ZPXL_T_REQ, cmds[i], ++s->seq, NULL, 0);
	}
}

int main(int argc, char **argv)
{
	const char *sock_path = "/var/run/zp100d.sock";
	const char *m16_serial = NULL;
	const char *m16_unix_listen = NULL;
	const char *m16_unix_connect = NULL;
	const char *m16_proto = NULL;
	bool ctl_mode = false;

	int i = 1;
	while (i < argc) {
		if (strcmp(argv[i], "--ctl") == 0) { ctl_mode = true; i++; break; }
		else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) { sock_path = argv[i + 1]; i += 2; }
		else if (strcmp(argv[i], "--m16") == 0 && i + 1 < argc) { m16_serial = argv[i + 1]; i += 2; }
		else if (strcmp(argv[i], "--m16-unix-listen") == 0 && i + 1 < argc) { m16_unix_listen = argv[i + 1]; i += 2; }
		else if (strcmp(argv[i], "--m16-unix-connect") == 0 && i + 1 < argc) { m16_unix_connect = argv[i + 1]; i += 2; }
		else if (strcmp(argv[i], "--m16-proto") == 0 && i + 1 < argc) { m16_proto = argv[i + 1]; i += 2; }
		else {
			fprintf(stderr, "Usage: zp100d [--sock PATH] [--m16 DEV | --m16-unix-listen PATH | --m16-unix-connect PATH]\n"
			                "              [--m16-proto rincon|zpxl]\n"
			                "       zp100d [--sock PATH] --ctl <cmd> [arg]\n");
			return 2;
		}
	}

	/* Default: real serial device -> stock Sonos link; sockets -> emulator ZPXL. */
	if (m16_proto && strcmp(m16_proto, "rincon") == 0) g_proto = M16_PROTO_RINCON;
	else if (m16_proto && strcmp(m16_proto, "zpxl") == 0) g_proto = M16_PROTO_ZPXL;
	else if (m16_proto) { fprintf(stderr, "zp100d: bad --m16-proto %s\n", m16_proto); return 2; }
	else if (m16_serial && strncmp(m16_serial, "tcp://", 6) != 0) g_proto = M16_PROTO_RINCON;

	if (ctl_mode) {
		if (i >= argc) { fprintf(stderr, "zp100d --ctl requires a command\n"); return 2; }
		return run_ctl_client(sock_path, argc - i, argv + i);
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	int ctl_srv = open_unix_server(sock_path);
	if (ctl_srv < 0) {
		fprintf(stderr, "zp100d: cannot bind %s: %s\n", sock_path, strerror(errno));
		return 1;
	}

	int m16_srv = -1;
	int m16_fd = -1;
	if (m16_unix_listen) {
		m16_srv = open_unix_server(m16_unix_listen);
		if (m16_srv < 0) {
			fprintf(stderr, "zp100d: cannot bind m16 sock %s: %s\n", m16_unix_listen, strerror(errno));
			close(ctl_srv);
			return 1;
		}
	} else if (m16_unix_connect) {
		m16_fd = open_unix_client(m16_unix_connect);
		if (m16_fd >= 0) fcntl(m16_fd, F_SETFL, O_NONBLOCK);
	} else if (m16_serial) {
		if (strncmp(m16_serial, "tcp://", 6) == 0) {
			/* Retry briefly in case eth0/DHCP is still coming up */
			for (int tries = 0; tries < 20 && m16_fd < 0 && !g_stop; tries++) {
				m16_fd = open_tcp_client(m16_serial);
				if (m16_fd < 0) usleep(250000);
			}
		} else {
			m16_fd = open_serial(m16_serial);
		}
	}

	zp100_state_t st;
	state_init(&st);
	st.input_linein = st.linein_passthrough = linein_conf_load();
	zpxl_parser_t parser;
	memset(&parser, 0, sizeof(parser));

	if (g_proto == M16_PROTO_RINCON) {
		/*
		 * Real hardware: start in amp standby (audio_active wakes it) and
		 * report the link only once the M16 answers; rc_tick() probes it.
		 */
		st.amp_power = false;
		st.amp_mute = true;
		if (m16_fd >= 0) {
			st.rc_is_tty = isatty(m16_fd) != 0;
			rc_lines(m16_fd, &st, 0);
			usleep(20000);
			rc_drain(m16_fd, &st);
		}
	} else if (m16_fd >= 0) {
		st.m16_connected = true;
		m16_push_volume(m16_fd, &st);
		m16_push_mute_and_amp(m16_fd, &st);
	}

	while (!g_stop) {
		struct pollfd pfds[3];
		int nfds = 0;
		int idx_ctl = nfds++;
		pfds[idx_ctl].fd = ctl_srv;
		pfds[idx_ctl].events = POLLIN;

		int idx_m16_srv = -1;
		if (m16_srv >= 0) {
			idx_m16_srv = nfds++;
			pfds[idx_m16_srv].fd = m16_srv;
			pfds[idx_m16_srv].events = POLLIN;
		}

		int idx_m16 = -1;
		if (m16_fd >= 0) {
			idx_m16 = nfds++;
			pfds[idx_m16].fd = m16_fd;
			pfds[idx_m16].events = POLLIN;
		}

		int pr = poll(pfds, (nfds_t)nfds, 50);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		dsp_sync_monitor(&st, monotonic_ms());

		if (idx_m16_srv >= 0 && (pfds[idx_m16_srv].revents & POLLIN)) {
			int c = accept(m16_srv, NULL, NULL);
			if (c >= 0) {
				if (m16_fd >= 0) close(m16_fd);
				fcntl(c, F_SETFL, O_NONBLOCK);
				m16_fd = c;
				parser.len = 0;
				if (g_proto == M16_PROTO_RINCON) {
					st.rc_is_tty = false;
					st.m16_connected = false;
					st.rc_next_version_ms = 0;
				} else {
					st.m16_connected = true;
					m16_push_volume(m16_fd, &st);
					m16_push_mute_and_amp(m16_fd, &st);
				}
			}
		}

		if (idx_m16 >= 0 && g_proto == M16_PROTO_RINCON &&
		    (pfds[idx_m16].revents & (POLLIN | POLLHUP | POLLERR))) {
			/* Idle bytes from the MCU: only 0x7F (event pending) matters. */
			uint8_t tmp[64];
			ssize_t r = read(m16_fd, tmp, sizeof(tmp));
			if (r > 0) {
				for (ssize_t k = 0; k < r; k++)
					if (tmp[k] == RC_ATTN) st.rc_attention = true;
			} else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
				close(m16_fd);
				m16_fd = -1;
				st.m16_connected = false;
			}
		} else if (idx_m16 >= 0 && (pfds[idx_m16].revents & (POLLIN | POLLHUP | POLLERR))) {
			uint8_t tmp[512];
			ssize_t r = read(m16_fd, tmp, sizeof(tmp));
			if (r > 0) {
				if (parser.len + (size_t)r > sizeof(parser.buf)) parser.len = 0;
				memcpy(parser.buf + parser.len, tmp, (size_t)r);
				parser.len += (size_t)r;
				zpxl_frame_t fr;
				while (zpxl_pop(&parser, &fr)) {
					handle_m16_frame(m16_fd, &st, &fr);
				}
			} else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
				close(m16_fd);
				m16_fd = -1;
				st.m16_connected = false;
			}
		}

		if (pfds[idx_ctl].revents & POLLIN) {
			int c = accept(ctl_srv, NULL, NULL);
			if (c >= 0) {
				char line[256];
				ssize_t r = read(c, line, sizeof(line) - 1);
				if (r > 0) {
					line[r] = '\0';
					char resp[1536];
					handle_ctl_cmd(m16_fd, &st, line, resp, sizeof(resp));
					ssize_t ig = write(c, resp, strlen(resp));
					(void)ig;
				}
				close(c);
			}
		}

		if (g_proto == M16_PROTO_RINCON) {
			rc_tick(m16_fd, &st);
		} else if (pr == 0 && m16_fd >= 0) {
			poll_m16_once(m16_fd, &st);
		}
		if (g_proto != M16_PROTO_RINCON) check_mute_hold(m16_fd, &st);
		check_standby(m16_fd, &st);
	}

	if (m16_fd >= 0) close(m16_fd);
	if (m16_srv >= 0) { close(m16_srv); unlink(m16_unix_listen); }
	close(ctl_srv);
	unlink(sock_path);
	return 0;
}
