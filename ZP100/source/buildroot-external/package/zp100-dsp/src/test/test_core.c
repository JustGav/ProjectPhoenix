// SPDX-License-Identifier: GPL-2.0
/*
 * Host test for the ZP100 DSP protocol core against a simulated DSP.
 *
 * The simulator models the C54x HPI-8 (HPIA pre-increment on writes,
 * post-increment on reads), HPI boot (writing 0x7f starts the DSP, which then
 * writes 9 to 0x406), the mailbox (DSPINT -> 0x400 |= 0x80, result in 0x405)
 * and a DSP that plays output-queue chunks at a limited rate and answers
 * each with a 0x81 result entry, as the stock firmware does.
 *
 *   test_core [zp100-dsp.bin]   optional real file from zp100-dsp-extract.py
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "zp100_dsp_core.h"
#include "zp100_dsp_eq_code.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---------- simulated DSP ---------- */
static struct {
	u16 mem[65536];
	u16 hpia, hpic;
	int boot_pending, booted;
	u16 cmdlog[64][5];
	int ncmd;
	u8 *played;
	size_t nplayed, cap;
	int chunk_errors;
} S;

static u16 sim_rd(void *hw, unsigned int reg)
{
	u16 v;

	(void)hw;
	switch (reg) {
	case ZDSP_HPID_INC: v = S.mem[S.hpia]; S.hpia++; return v;
	case ZDSP_HPID: return S.mem[S.hpia];
	case ZDSP_HPIA: return S.hpia;
	default: return S.hpic;
	}
}

/* A DSP held in reset: the bus floats high. */
static u16 dead_rd(void *hw, unsigned int reg)
{
	(void)hw;
	(void)reg;
	return 0xffff;
}

static void sim_wr(void *hw, unsigned int reg, u16 v)
{
	(void)hw;
	switch (reg) {
	case ZDSP_HPIA: S.hpia = v; break;
	case ZDSP_HPID_INC:
		S.hpia++;
		S.mem[S.hpia] = v;
		if (S.hpia == ZDSP_ENTRY_VECTOR && v && !S.booted)
			S.boot_pending = 1;
		break;
	case ZDSP_HPID: S.mem[S.hpia] = v; break;
	case ZDSP_HPIC:
		S.hpic = v & 0x0303;
		if ((v & 0x0004) && S.booted && S.ncmd < 64) {
			u16 c = S.mem[0x400];
			int i;

			S.cmdlog[S.ncmd][0] = c;
			for (i = 0; i < 4; i++)
				S.cmdlog[S.ncmd][i + 1] = S.mem[0x401 + i];
			S.ncmd++;
			S.mem[0x405] = (u16)~c;
			S.mem[0x400] = c | 0x80;
		}
		break;
	}
}

static int q_put(u16 q, const u16 e[4])
{
	u16 rd = S.mem[q], wr = S.mem[q + 1], m = S.mem[q + 2];

	if (((wr + 1) & m) == rd)
		return -1;
	memcpy(&S.mem[q + 3 + (wr & m) * 4], e, 8);
	S.mem[q + 1] = (wr + 1) & m;
	return 0;
}

/* Play up to budget words of queued output. */
static void sim_step(unsigned int budget)
{
	u16 q, qr, sp, ep;

	if (S.boot_pending) {
		S.boot_pending = 0;
		S.booted = 1;
		S.mem[ZDSP_SYS_FLAG] = ZDSP_SYS_READY;
	}
	if (!S.booted)
		return;
	q = S.mem[0x40c];
	qr = S.mem[0x40d];
	sp = S.mem[0x410];
	ep = S.mem[0x411];
	while (S.mem[q] != S.mem[q + 1]) {
		u16 m = S.mem[q + 2], rd = S.mem[q];
		u16 *e = &S.mem[q + 3 + (rd & m) * 4];
		u16 res[4] = { ZDSP_ENT_OUT_DONE, e[1], e[2], 0 };
		unsigned int words = e[2] / 2, i;

		if (words > budget)
			break;
		if (e[0] != ZDSP_ENT_OUT || e[1] < sp || e[1] + words > ep || e[2] > ZDSP_CHUNK_MAX || (e[2] & 1))
			S.chunk_errors++;
		if (S.nplayed + e[2] > S.cap) {
			S.cap = (S.nplayed + e[2]) * 2;
			S.played = realloc(S.played, S.cap);
		}
		for (i = 0; i < words; i++) {
			S.played[S.nplayed++] = S.mem[e[1] + i] & 0xff;
			S.played[S.nplayed++] = S.mem[e[1] + i] >> 8;
		}
		if (q_put(qr, res) != 0)
			break;
		S.mem[q] = (rd + 1) & m;
		budget -= words;
	}
}

static void sim_reset(void)
{
	free(S.played);
	memset(&S, 0, sizeof(S));
}

/* ---------- helpers ---------- */
static size_t put16(u8 *p, size_t off, u16 v)
{
	p[off] = v & 0xff;
	p[off + 1] = v >> 8;
	return off + 2;
}

/* Synthetic firmware: sections at 0x80 (10), 0x2900 (300), 0x7f (1). */
static size_t make_fw(u8 *buf, int bad)
{
	size_t o = 16, cw0;
	u16 i;

	memcpy(buf, ZDSP_FW_MAGIC, 8);
	cw0 = o;
	o = put16(buf, o, 10); o = put16(buf, o, 0x80);
	for (i = 0; i < 10; i++) o = put16(buf, o, 0x1000 + i);
	if (bad == 2) { o = put16(buf, o, 4); o = put16(buf, o, 0x500); for (i = 0; i < 4; i++) o = put16(buf, o, i); }
	o = put16(buf, o, 300); o = put16(buf, o, 0x2900);
	for (i = 0; i < 300; i++) o = put16(buf, o, 0x5000 + i);
	if (bad != 1) { o = put16(buf, o, 1); o = put16(buf, o, 0x7f); o = put16(buf, o, 0x2900); }
	o = put16(buf, o, 0);
	{
		u32 cw = (u32)((o - cw0) / 2);

		buf[8] = cw & 0xff; buf[9] = (cw >> 8) & 0xff; buf[10] = 0; buf[11] = 0;
	}
	put16(buf, 12, ZDSP_VOL_TABLE);
	put16(buf, 14, ZDSP_LOUD_TABLE);
	for (i = 0; i < ZDSP_VOL_TABLE; i++) o = put16(buf, o, (u16)(0x7000 - i * 100));
	for (i = 0; i < ZDSP_LOUD_TABLE; i++) o = put16(buf, o, (u16)(0x100 + i));
	for (i = 0; i < ZDSP_LOUD_TABLE; i++) o = put16(buf, o, (u16)(0x200 + i));
	return o;
}

/* Bare code stream with the stock words the EQ patch checks. bad: 1 = wrong
 * hook word, 2 = a section inside the EQ region. */
static size_t make_eq_fw(u8 *buf, int bad)
{
	size_t o = 0;
	u16 i;

	o = put16(buf, o, 8); o = put16(buf, o, 0x301e);
	o = put16(buf, o, 0xf274); o = put16(buf, o, 0x32ed); o = put16(buf, o, 0xf020); o = put16(buf, o, 0x27f8);
	o = put16(buf, o, bad == 1 ? 0x7624 : ZDSP_EQ_HOOK_W0); o = put16(buf, o, ZDSP_EQ_HOOK_W1);
	o = put16(buf, o, 0x7624); o = put16(buf, o, 0x26fc);
	o = put16(buf, o, 4); o = put16(buf, o, 0x32ad);
	o = put16(buf, o, ZDSP_EQ_BIQUAD_W0); o = put16(buf, o, ZDSP_EQ_BIQUAD_W1); o = put16(buf, o, 0x69f8); o = put16(buf, o, 0x0001);
	if (bad == 2) { o = put16(buf, o, 4); o = put16(buf, o, 0x0340); for (i = 0; i < 4; i++) o = put16(buf, o, 0x1111); }
	o = put16(buf, o, 1); o = put16(buf, o, 0x7f); o = put16(buf, o, 0x2900);
	o = put16(buf, o, 0);
	return o;
}

static int boot(struct zdsp *z, const struct zdsp_fw *fw)
{
	int i, guard;

	if (zdsp_load(z, fw) != 0)
		return -1;
	for (guard = 0; guard < 10 && zdsp_sys_flag(z) != ZDSP_SYS_READY; guard++)
		sim_step(0);
	if (guard == 10)
		return -2;
	for (i = 0; i < 3; i++) {
		u16 r = 0;

		zdsp_mbox_start(z, &zdsp_boot_cmds[i]);
		if (!zdsp_mbox_done(z, &r) || r != (u16)~zdsp_boot_cmds[i].cmd)
			return -3;
	}
	return 0;
}

/* Level of frequency f in x, in dB relative to a full-scale sine. */
static double tone_db(const s16 *x, int n, double f)
{
	double re = 0, im = 0, sum = 0;
	int i;

	for (i = 0; i < n; i++) {
		double w = 0.5 - 0.5 * cos(2 * M_PI * i / n), a = 2 * M_PI * f * i / 44100;

		re += w * x[i] * cos(a);
		im += w * x[i] * sin(a);
		sum += w;
	}
	return 20 * log10(2 * sqrt(re * re + im * im) / sum / 32768 + 1e-12);
}

#define WN 44100
static s16 wbuf[WN];

/* A second of a sine through the warmth stage, after half a second to settle. */
static void warm_sine(struct zdsp_warm *w, double f, double db)
{
	double a = 32767 * pow(10, db / 20);
	int i;

	for (i = -WN / 2; i < WN; i++) {
		s16 y = zdsp_warm_sample(w, 0, (s16)lrint(a * sin(2 * M_PI * f * i / 44100)));

		if (i >= 0)
			wbuf[i] = y;
	}
}

static u8 ring[16384];
static u8 fwbuf[8192];

int main(int argc, char **argv)
{
	struct zdsp z;
	struct zdsp_fw fw;
	char err[64];
	size_t n;
	int i;

	/* --- firmware parsing --- */
	n = make_fw(fwbuf, 0);
	CHECK(zdsp_fw_parse(fwbuf, n, &fw, err, sizeof(err)) == 0, "parse good: %s", err);
	CHECK(fw.sections == 3 && fw.load_words == 311, "sections %u words %u", fw.sections, fw.load_words);
	n = make_fw(fwbuf, 1);
	CHECK(zdsp_fw_parse(fwbuf, n, &fw, err, sizeof(err)) != 0, "missing entry vector accepted");
	n = make_fw(fwbuf, 2);
	CHECK(zdsp_fw_parse(fwbuf, n, &fw, err, sizeof(err)) != 0, "comm-area overlap accepted");
	n = make_fw(fwbuf, 0);
	CHECK(zdsp_fw_parse(fwbuf, n - 10, &fw, err, sizeof(err)) != 0, "truncated accepted");
	CHECK(zdsp_fw_parse(fwbuf + 16, 2 * (10 + 2 + 300 + 2 + 3 + 1), &fw, err, sizeof(err)) == 0,
	      "bare stream rejected: %s", err);

	/* --- boot --- */
	sim_reset();
	zdsp_init(&z, NULL, sim_rd, sim_wr, ring, sizeof(ring));
	n = make_fw(fwbuf, 0);
	zdsp_fw_parse(fwbuf, n, &fw, err, sizeof(err));
	zdsp_fw_tables(&z, &fw);
	CHECK(z.have_tables && z.vol_table[1] == 0x7000 - 100 && z.kb[60] == 0x200 + 60, "tables");
	CHECK(boot(&z, &fw) == 0, "boot");
	CHECK(S.mem[0x40c] == 0x414 && S.mem[0x40d] == 0x457 && S.mem[0x40e] == 0x49a &&
	      S.mem[0x40f] == 0x4dd && S.mem[0x410] == 0x520 && S.mem[0x411] == 0x1920, "param block");
	CHECK(S.mem[0x80] == 0x1000 && S.mem[0x89] == 0x1009 && S.mem[0x2900] == 0x5000 &&
	      S.mem[0x2a2b] == 0x5000 + 299 && S.mem[0x7f] == 0x2900, "code download");
	CHECK(S.mem[0x416] == 15 && S.mem[0x459] == 15 && S.mem[0x49c] == 15 && S.mem[0x4df] == 15, "queue masks");
	CHECK(S.ncmd == 3 && S.cmdlog[0][0] == 6 && S.cmdlog[0][1] == 16 && S.cmdlog[0][2] == 0x2800 &&
	      S.cmdlog[0][3] == 0x1800 && S.cmdlog[1][0] == 4 && S.cmdlog[1][1] == 1 && S.cmdlog[1][2] == 1 &&
	      S.cmdlog[2][0] == 8, "boot commands");
	CHECK(S.mem[0x400] == 0, "mailbox cleared after completion");
	CHECK(zdsp_sys_flag(&z) == 0, "sys flag cleared");

	/* --- volume (stock volume_loudness_table) --- */
	{
		struct zdsp_cmd c[3];
		int nc;

		z.bass = 5; z.treble = -3;
		nc = zdsp_set_volume(&z, 100, 1, c);
		CHECK(nc == 3 && c[0].cmd == 15 && c[0].arg[0] == 0 && c[0].arg[1] == 5 &&
		      c[1].cmd == 15 && c[1].arg[0] == 1 && c[1].arg[1] == (u16)-3, "tone with volume");
		CHECK(c[2].cmd == 22 && c[2].arg[0] == z.vol_table[112] && c[2].arg[1] == 1 &&
		      c[2].arg[2] == z.ka[50] && c[2].arg[3] == z.kb[50], "volume command");
		nc = zdsp_set_volume(&z, 100, 1, c);
		CHECK(nc == 1 && c[0].cmd == 22, "unchanged tone not resent");
		nc = zdsp_set_volume(&z, -12, 0, c);	/* full volume: no boost */
		CHECK(z.max_effect == 0 && nc == 2 && c[0].arg[0] == 0 && c[0].arg[1] == 0 &&
		      c[1].arg[0] == z.vol_table[0] && c[1].arg[2] == z.ka[0], "max effect at full volume");
		nc = zdsp_set_volume(&z, 500, 0, c);
		CHECK(z.vol_idx == 192 && c[nc - 1].arg[0] == z.vol_table[192] && c[nc - 1].arg[2] == z.ka[60], "clamp high");
		nc = zdsp_set_volume(&z, 8, 0, c);	/* idx 20 -> max effect 4 */
		CHECK(z.max_effect == 4 && z.dsp_bass == 4, "partial max effect");
		nc = zdsp_set_tone(&z, 0, 99, c);
		CHECK(z.bass == 10 && z.dsp_bass == 4 && nc == 0, "tone clamped, capped, not resent");
		for (i = 0; i < nc; i++)
			zdsp_mbox_start(&z, &c[i]);
		zdsp_fw_tables(&z, NULL);
		CHECK(!z.have_tables && z.vol_table[0] == 32767 && z.vol_table[12] > 16000 &&
		      z.vol_table[12] < 16800 && z.vol_table[192] == 0, "fallback table %u", z.vol_table[12]);
		zdsp_fw_tables(&z, &fw);
	}

	/* --- streaming: random writes and random DSP pace --- */
	{
		size_t total = 3u << 20, wrote = 0;
		u8 *src = malloc(total);
		unsigned int seed = 12345, rounds = 0;

		for (n = 0; n < total; n++) {
			seed = seed * 1103515245u + 12345u;
			src[n] = (u8)(seed >> 16);
		}
		while ((S.nplayed < total) && rounds < 2000000) {
			rounds++;
			seed = seed * 1103515245u + 12345u;
			if (wrote < total && (seed & 3)) {
				size_t want = ((seed >> 8) % 6000) & ~1u;
				u8 *p;
				u32 span;

				while (want && wrote < total) {
					span = zdsp_ring_wspan(&z, &p);
					if (!span)
						break;
					if (span > want) span = (u32)want;
					if (span > total - wrote) span = (u32)(total - wrote);
					span &= ~1u;
					if (!span) break;
					memcpy(p, src + wrote, span);
					zdsp_ring_commit(&z, span);
					wrote += span;
					want -= span;
				}
			}
			zdsp_service(&z);
			sim_step((seed >> 12) % 3000);
			if (zdsp_dsp_buffered(&z) > ZDSP_OUTBUF_WORDS) {
				CHECK(0, "buffered %u > buffer", zdsp_dsp_buffered(&z));
				break;
			}
		}
		zdsp_service(&z);
		CHECK(S.nplayed == total, "played %zu of %zu", S.nplayed, total);
		CHECK(S.nplayed == total && memcmp(S.played, src, total) == 0, "played data differs");
		CHECK(S.chunk_errors == 0, "%d bad chunks", S.chunk_errors);
		CHECK(z.st.chunks > 1000 && z.st.done_entries == z.st.chunks, "chunks %u done %u",
		      z.st.chunks, z.st.done_entries);
		CHECK(zdsp_dsp_buffered(&z) == 0 && zdsp_ring_fill(&z) == 0 && !z.full, "drained");
		/* Small writes while the DSP is stalled fill the 16-entry queue. */
		{
			size_t base = S.nplayed;
			int k;

			for (k = 0; k < 20; k++) {
				u8 *p;

				zdsp_ring_wspan(&z, &p);
				memset(p, k, 64);
				zdsp_ring_commit(&z, 64);
				zdsp_service(&z);
			}
			CHECK(z.st.ocq_full > 0 && zdsp_ring_fill(&z) == 5 * 64, "queue full: %u, fill %u",
			      z.st.ocq_full, zdsp_ring_fill(&z));
			for (k = 0; k < 10; k++) {
				sim_step(100000);
				zdsp_service(&z);
			}
			CHECK(S.nplayed == base + 20 * 64 && S.played[base + 19 * 64] == 19, "queue-full recovery");
		}
		printf("stream: %zu bytes in %u chunks, %u rounds, ocq_full %u\n",
		       total, z.st.chunks, rounds, z.st.ocq_full);
		free(src);
	}

	/* --- input requests are acknowledged --- */
	{
		u16 e[4] = { ZDSP_ENT_IN, 0x3000, 64, 7 }, r[4];

		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		CHECK(z.st.in_acks == 1, "input ack");
		CHECK(zdsp_cq_get(&z, ZDSP_Q_ICQ_RES, r) == 0 && r[0] == 0x83 && r[1] == 0x3000 &&
		      r[2] == 64 && r[3] == 0, "input ack entry");
	}

	/* --- line-in: capture ring and monitor --- */
	{
		static u8 cap[4096];
		u16 e[4] = { ZDSP_ENT_IN, 0x3000, 64, 0 }, r[4];
		u32 k, before, credit = 0, i, settled = 0;
		u8 *p;
		int clean = 1;

		for (k = 0; k < 200 && zdsp_out_pending(&z); k++) {
			sim_step(100000);
			zdsp_service(&z);
		}
		CHECK(zdsp_out_pending(&z) == 0, "drained before line-in");
		while (zdsp_cq_get(&z, ZDSP_Q_ICQ_RES, r) == 0)
			;
		zdsp_cap_init(&z, cap, sizeof(cap));
		for (k = 0; k < 32; k++)
			S.mem[0x3000 + k] = (u16)(0x1100 + k);

		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		CHECK(zdsp_cap_fill(&z) == 0 && z.st.in_bytes == 0, "copied with capture off");

		z.cap_on = 1;
		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		k = zdsp_cap_rspan(&z, &p);
		CHECK(k == 64 && p[0] == 0x00 && p[1] == 0x11 && p[62] == 31 && p[63] == 0x11, "capture bytes");
		zdsp_cap_consume(&z, k);
		CHECK(zdsp_cap_fill(&z) == 0 && z.st.in_last == 64, "capture consume");
		CHECK(zdsp_cq_get(&z, ZDSP_Q_ICQ_RES, r) == 0 && r[0] == 0x83 && r[3] == 0, "capture still acked");

		e[2] = 63;
		q_put(ZDSP_Q_ICQ, e);
		e[2] = ZDSP_IN_MAX + 2;
		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		CHECK(z.st.in_bad == 2 && zdsp_cap_fill(&z) == 0, "bad input lengths");

		e[2] = 64;
		for (k = 0; k < 70; k++) {
			q_put(ZDSP_Q_ICQ, e);
			if (k % 8 == 7)
				zdsp_service(&z);
		}
		zdsp_service(&z);
		CHECK(zdsp_cap_fill(&z) == 4096 && z.st.in_overruns == 6, "capture overrun: fill %u overruns %u",
		      zdsp_cap_fill(&z), z.st.in_overruns);
		zdsp_cap_flush(&z);
		z.cap_on = 0;

		/* Another source's audio is queued: the monitor drops it. */
		k = zdsp_ring_wspan(&z, &p);
		memset(p, 0xee, k < 1000 ? k : 1000);
		zdsp_ring_commit(&z, k < 1000 ? k : 1000);
		zdsp_monitor(&z, 1, 256, 512);
		CHECK(zdsp_ring_fill(&z) == 0 && z.mon_on, "monitor drops queued audio");
		before = S.nplayed;
		for (k = 0; k < 32; k++)
			S.mem[0x3000 + k] = (u16)(0x2200 + k);
		for (k = 0; k < 3; k++) {
			q_put(ZDSP_Q_ICQ, e);
			zdsp_service(&z);
		}
		CHECK(zdsp_dsp_buffered(&z) == 0 && zdsp_ring_fill(&z) == 192, "monitor holds until primed");
		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		CHECK(zdsp_ring_fill(&z) == 0 && zdsp_dsp_buffered(&z) == 128, "monitor starts at prime");
		for (k = 0; k < 5; k++) {
			q_put(ZDSP_Q_ICQ, e);
			zdsp_service(&z);
		}
		CHECK(zdsp_out_pending(&z) == 512 && z.st.mon_drops == 1, "monitor target: pending %u drops %u",
		      zdsp_out_pending(&z), z.st.mon_drops);

		/* Steady state: the DSP plays a block per block captured. */
		for (k = 0; k < 400; k++) {
			size_t was = S.nplayed;

			credit += 32;
			sim_step(credit);
			credit -= (u32)(S.nplayed - was) / 2;
			zdsp_service(&z);
			q_put(ZDSP_Q_ICQ, e);
			zdsp_service(&z);
			if (k == 99)
				settled = z.st.mon_drops;
		}
		/* Starting at the target it sheds a few blocks, then none. */
		CHECK(z.st.mon_drops == settled && settled <= 8 && z.st.mon_underruns == 0,
		      "monitor steady: drops %u (%u settling) underruns %u", z.st.mon_drops, settled, z.st.mon_underruns);
		CHECK(zdsp_out_pending(&z) <= 512, "monitor delay bounded: %u", zdsp_out_pending(&z));
		CHECK(S.nplayed - before >= 380 * 64 && S.played[before] == 0x00 && S.played[before + 1] == 0x22,
		      "monitor played the line-in: %zu", S.nplayed - before);
		for (i = before; i < S.nplayed; i++)
			if (S.played[i] == 0xee)
				clean = 0;
		CHECK(clean, "other source played during the monitor");

		/* Input stops: it runs dry, then primes again. */
		for (k = 0; k < 20; k++) {
			sim_step(100000);
			zdsp_service(&z);
		}
		CHECK(z.st.mon_underruns == 1 && z.mon_hold && zdsp_out_pending(&z) == 0, "monitor underrun");
		for (k = 0; k < 3; k++) {
			q_put(ZDSP_Q_ICQ, e);
			zdsp_service(&z);
		}
		CHECK(zdsp_dsp_buffered(&z) == 0, "monitor primes again");

		/* Capture and monitor together. */
		z.cap_on = 1;
		q_put(ZDSP_Q_ICQ, e);
		zdsp_service(&z);
		CHECK(zdsp_cap_fill(&z) == 64 && zdsp_out_pending(&z) == 256, "capture with monitor: %u %u",
		      zdsp_cap_fill(&z), zdsp_out_pending(&z));
		k = zdsp_cap_rspan(&z, &p);
		CHECK(p[1] == 0x22, "capture with monitor bytes");
		zdsp_monitor(&z, 0, 0, 0);
		zdsp_cap_flush(&z);
		z.cap_on = 0;
		CHECK(!z.mon_on, "monitor off");
		for (k = 0; k < 20; k++) {
			sim_step(100000);
			zdsp_service(&z);
		}
		CHECK(zdsp_out_pending(&z) == 0, "plays out after the monitor");
		printf("line-in: %u bytes in, %u monitor drops, %u underruns\n",
		       z.st.in_bytes, z.st.mon_drops, z.st.mon_underruns);
	}

	/* --- port check fails when nothing answers --- */
	{
		struct zdsp z2;
		static u8 r2[4096];

		zdsp_init(&z2, NULL, dead_rd, sim_wr, r2, sizeof(r2));
		CHECK(zdsp_load(&z2, &fw) == -ENODEV, "dead bus not detected");
	}

	/* --- band EQ patch --- */
	{
		static u8 eqfw[256];
		static const s16 flat[ZDSP_EQ_BANDS][ZDSP_EQ_COEFS] = {
			{ 16384, -32000, 15700, 32000, -15700 }, { 1, 2, 3, 4, 5 }, { 6, 7, 8, 9, 10 },
			{ 11, 12, 13, 14, 15 }, { 16, 17, 18, 19, 20 } };
		u8 on[ZDSP_EQ_BANDS] = { 1, 0, 1 }, none[ZDSP_EQ_BANDS] = { 0 };
		struct zdsp z3;
		struct zdsp_fw efw;
		size_t elen;
		unsigned int k;
		int bad;

		for (bad = 1; bad <= 2; bad++) {
			elen = make_eq_fw(eqfw, bad);
			CHECK(zdsp_fw_parse(eqfw, elen, &efw, err, sizeof(err)) == 0, "eq fw parse: %s", err);
			CHECK(!zdsp_eq_patch_ok(&efw), "eq patch accepted a bad firmware (%d)", bad);
			sim_reset();
			zdsp_init(&z3, NULL, sim_rd, sim_wr, ring, sizeof(ring));
			z3.eq_patch = 1;
			CHECK(boot(&z3, &efw) == 0 && !z3.eq_installed, "eq installed on a bad firmware (%d)", bad);
			CHECK(bad != 1 || (S.mem[ZDSP_EQ_HOOK] == 0x7624 && S.mem[ZDSP_EQ_CODE_ADDR] == 0),
			      "bad firmware was patched");
		}

		elen = make_eq_fw(eqfw, 0);
		CHECK(zdsp_fw_parse(eqfw, elen, &efw, err, sizeof(err)) == 0, "eq fw parse: %s", err);
		CHECK(zdsp_eq_patch_ok(&efw), "eq patch refused the matching firmware");

		/* Off: the stock words load unchanged. */
		sim_reset();
		zdsp_init(&z3, NULL, sim_rd, sim_wr, ring, sizeof(ring));
		CHECK(boot(&z3, &efw) == 0 && !z3.eq_installed, "eq installed with eq_patch 0");
		CHECK(S.mem[ZDSP_EQ_HOOK] == ZDSP_EQ_HOOK_W0 && S.mem[ZDSP_EQ_HOOK + 1] == ZDSP_EQ_HOOK_W1,
		      "hook changed with eq_patch 0");

		/* Bands set before boot are written at load. */
		sim_reset();
		memset(S.mem + ZDSP_EQ_REGION, 0xa5, 2 * (ZDSP_EQ_REGION_END - ZDSP_EQ_REGION));
		zdsp_init(&z3, NULL, sim_rd, sim_wr, ring, sizeof(ring));
		z3.eq_patch = 1;
		zdsp_set_eq(&z3, on, flat);
		CHECK(zdsp_eq_stages(&z3) == 0, "stages before boot");
		CHECK(boot(&z3, &efw) == 0 && z3.eq_installed, "eq not installed");
		CHECK(S.mem[ZDSP_EQ_HOOK] == 0xf073 && S.mem[ZDSP_EQ_HOOK + 1] == ZDSP_EQ_CODE_ADDR, "hook not patched");
		CHECK(S.mem[ZDSP_EQ_HOOK + 2] == 0x7624, "word after the hook changed");
		for (k = 0; k < ARRAY_SIZE(zdsp_eq_code); k++)
			CHECK(S.mem[ZDSP_EQ_CODE_ADDR + k] == zdsp_eq_code[k], "eq code word %u", k);
		CHECK(S.mem[ZDSP_EQ_CODE_ADDR + 1] == ZDSP_EQ_SAVE && S.mem[ZDSP_EQ_CODE_ADDR + 3] == ZDSP_EQ_DESC,
		      "eq code addresses do not match the driver");
		CHECK(zdsp_eq_stages(&z3) == 4, "stages %d", zdsp_eq_stages(&z3));
		CHECK(S.mem[ZDSP_EQ_DESC + 0] == ZDSP_EQ_BUF_L && S.mem[ZDSP_EQ_DESC + 1] == ZDSP_EQ_STATE &&
		      S.mem[ZDSP_EQ_DESC + 2] == ZDSP_EQ_COEF, "stage 0");
		CHECK(S.mem[ZDSP_EQ_DESC + 3] == ZDSP_EQ_BUF_R && S.mem[ZDSP_EQ_DESC + 4] == ZDSP_EQ_STATE_AT(1) &&
		      S.mem[ZDSP_EQ_DESC + 5] == ZDSP_EQ_COEF, "stage 1");
		CHECK(S.mem[ZDSP_EQ_DESC + 6] == ZDSP_EQ_BUF_L && S.mem[ZDSP_EQ_DESC + 7] == ZDSP_EQ_STATE_AT(4) &&
		      S.mem[ZDSP_EQ_DESC + 8] == ZDSP_EQ_COEF + 10, "stage 2 (band 2)");
		CHECK(S.mem[ZDSP_EQ_DESC + 12] == 0, "end mark");
		CHECK(S.mem[ZDSP_EQ_COEF] == 16384 && S.mem[ZDSP_EQ_COEF + 1] == (u16)-32000 &&
		      S.mem[ZDSP_EQ_COEF + 10] == 6 && S.mem[ZDSP_EQ_COEF + 14] == 10, "coefficients");
		for (k = 0; k < ZDSP_EQ_STAGES; k++)
			CHECK(S.mem[ZDSP_EQ_STATE_AT(k)] == 0 && S.mem[ZDSP_EQ_STATE_AT(k) + 7] == 0 &&
			      ZDSP_EQ_STATE_AT(k) % 8 == 0, "state %u cleared and aligned", k);
		CHECK(ZDSP_EQ_STATE_AT(2) + 8 <= ZDSP_EQ_CODE_ADDR &&
		      ZDSP_EQ_CODE_ADDR + ARRAY_SIZE(zdsp_eq_code) <= ZDSP_EQ_STATE_AT(3) &&
		      ZDSP_EQ_STATE_AT(ZDSP_EQ_STAGES - 1) + 8 <= ZDSP_EQ_REGION_END &&
		      ZDSP_EQ_REGION_END <= ZDSP_PARAM_BASE &&
		      ZDSP_EQ_DESC + 3 * ZDSP_EQ_STAGES + 1 <= ZDSP_EQ_COEF &&
		      ZDSP_EQ_COEF + ZDSP_EQ_COEFS * ZDSP_EQ_BANDS <= ZDSP_EQ_STATE, "EQ layout overlaps");

		/* Live change, then all off. */
		on[0] = 0; on[4] = 1;
		zdsp_set_eq(&z3, on, flat);
		CHECK(zdsp_eq_stages(&z3) == 4 && S.mem[ZDSP_EQ_DESC + 1] == ZDSP_EQ_STATE_AT(4) &&
		      S.mem[ZDSP_EQ_DESC + 4] == ZDSP_EQ_STATE_AT(5) && S.mem[ZDSP_EQ_DESC + 7] == ZDSP_EQ_STATE_AT(8) &&
		      S.mem[ZDSP_EQ_DESC + 12] == 0, "live change");
		{	/* all ten bands: 20 stages, end mark, code and mailbox block intact */
			u8 all[ZDSP_EQ_BANDS];
			u16 par = S.mem[ZDSP_PARAM_BASE];

			memset(all, 1, sizeof(all));
			zdsp_set_eq(&z3, all, flat);
			CHECK(zdsp_eq_stages(&z3) == 20 && S.mem[ZDSP_EQ_DESC + 58] == ZDSP_EQ_STATE_AT(19) &&
			      S.mem[ZDSP_EQ_DESC + 59] == ZDSP_EQ_COEF + 45 && S.mem[ZDSP_EQ_DESC + 60] == 0, "ten bands");
			for (k = 0; k < ARRAY_SIZE(zdsp_eq_code); k++)
				CHECK(S.mem[ZDSP_EQ_CODE_ADDR + k] == zdsp_eq_code[k], "ten bands hit code word %u", k);
			CHECK(S.mem[ZDSP_PARAM_BASE] == par, "ten bands hit the parameter block");
		}
		zdsp_set_eq(&z3, none, flat);
		CHECK(zdsp_eq_stages(&z3) == 0 && S.mem[ZDSP_EQ_DESC] == 0, "all bands off");

		/* A DSP reboot keeps the bands. */
		zdsp_set_eq(&z3, on, flat);
		S.booted = 0;
		CHECK(boot(&z3, &efw) == 0 && zdsp_eq_stages(&z3) == 4 && S.mem[ZDSP_EQ_DESC + 6] == ZDSP_EQ_BUF_L,
		      "bands after reboot");
	}

	/* --- valve warmth: the values zp100d sends for mc275w --- */
	{
		struct zdsp w;
		double f0, h2, h3, h2q, lo, alias = -200;
		int k, peak = 0, busy = 0, same = 1;
		u32 seed = 1;

		zdsp_init(&w, NULL, sim_rd, sim_wr, ring, sizeof(ring));
		zdsp_set_warm(&w, 205, 98, 328);
		CHECK(w.warm.on, "warm on");
		warm_sine(&w.warm, 1000, 0);
		f0 = tone_db(wbuf, WN, 1000);
		h2 = tone_db(wbuf, WN, 2000) - f0;
		h3 = tone_db(wbuf, WN, 3000) - f0;
		CHECK(f0 > -1 && f0 < 0, "warm level %.2f dB", f0);
		CHECK(h2 > -34 && h2 < -31, "warm 2nd harmonic %.1f dB", h2);
		CHECK(h3 > -47 && h3 < -43, "warm 3rd harmonic %.1f dB", h3);
		for (k = 0; k < WN; k++)
			peak = abs(wbuf[k]) > peak ? abs(wbuf[k]) : peak;
		CHECK(peak < 32767, "warm clips a full-scale sine: %d", peak);
		warm_sine(&w.warm, 1000, -20);
		h2q = tone_db(wbuf, WN, 2000) - tone_db(wbuf, WN, 1000);
		CHECK(h2q < h2 - 18 && h2q > h2 - 22, "warm 2nd harmonic does not follow the level: %.1f dB", h2q);
		warm_sine(&w.warm, 40, 0);
		lo = tone_db(wbuf, WN, 120) - tone_db(wbuf, WN, 40);
		CHECK(lo > h3 + 6, "warm bass 3rd harmonic %.1f dB", lo);
		/* 15 kHz: 2f folds to 14.1 kHz, 3f to 900 Hz. */
		warm_sine(&w.warm, 15000, 0);
		alias = fmax(tone_db(wbuf, WN, 14100), tone_db(wbuf, WN, 900));
		CHECK(alias < -55, "warm aliasing %.1f dB", alias);
		printf("warmth: level %.2f dB, 1 kHz 2nd %.1f 3rd %.1f dB, at -20 dB 2nd %.1f dB, 40 Hz 3rd %.1f dB, 15 kHz aliases %.1f dB\n",
		       f0, h2, h3, h2q, lo, alias);
		/* Silence after music is silence. */
		for (k = 0; k < 20 * 44100; k++) {
			s16 y = zdsp_warm_sample(&w.warm, 0, 0);

			if (k > 10 * 44100 && y)
				busy++;
		}
		CHECK(busy == 0, "warm noise in silence: %d samples", busy);
		/* The largest factors with full-scale noise: no wrap-around. */
		zdsp_set_warm(&w, 9999, 9999, 9999);
		CHECK(w.warm.k2 == ZDSP_WARM_MAX && w.warm.k3 == ZDSP_WARM_MAX3, "warm clamp");
		for (k = 0; k < 2000000; k++) {
			s16 x, y;

			seed = seed * 1103515245u + 12345u;
			x = (seed >> 28) & 1 ? 32767 : -32768;
			y = zdsp_warm_sample(&w.warm, 1, x);
			if ((x > 0) != (y > 0))
				same = 0;
		}
		CHECK(same, "warm wraps around");

		/* In the output path: channels keep apart, and off is bit-exact. */
		for (k = 0; k < 2; k++) {
			u8 *p;
			u32 i, bad = 0, right = 0, changed = 0;

			sim_reset();
			zdsp_init(&w, NULL, sim_rd, sim_wr, ring, sizeof(ring));
			n = make_fw(fwbuf, 0);
			zdsp_fw_parse(fwbuf, n, &fw, err, sizeof(err));
			CHECK(boot(&w, &fw) == 0, "warm boot");
			zdsp_set_warm(&w, k ? 0 : 205, k ? 0 : 98, k ? 0 : 328);
			for (i = 0; i < 2000; i++) {
				s16 v = (s16)(20000 * sin(i * 0.1));

				zdsp_ring_wspan(&w, &p);
				p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = p[3] = 0;
				zdsp_ring_commit(&w, 4);
				zdsp_service(&w);
				sim_step(100000);
			}
			CHECK(S.nplayed == 8000, "warm played %zu", S.nplayed);
			for (i = 0; i < S.nplayed / 4; i++) {
				s16 v = (s16)(20000 * sin(i * 0.1)), l = (s16)(S.played[4 * i] | S.played[4 * i + 1] << 8);

				right |= S.played[4 * i + 2] | S.played[4 * i + 3];
				changed += l != v;
				bad += abs(l - v) > 3000;
			}
			CHECK(right == 0 && bad == 0, "warm channels mixed up");
			CHECK(k ? changed == 0 : changed > 1000, "warm %s: %u samples changed", k ? "off" : "on", changed);
		}
	}

	/* --- real extracted file --- */
	if (argc > 1) {
		FILE *f = fopen(argv[1], "rb");
		static u8 real[65536];
		size_t len = f ? fread(real, 1, sizeof(real), f) : 0;

		if (f)
			fclose(f);
		CHECK(len > 0, "cannot read %s", argv[1]);
		if (len) {
			int rc = zdsp_fw_parse(real, len, &fw, err, sizeof(err));

			CHECK(rc == 0, "real parse: %s", err);
			CHECK(fw.sections == 12 && fw.load_words == 4349, "real: %u sections %u words",
			      fw.sections, fw.load_words);
			sim_reset();
			zdsp_init(&z, NULL, sim_rd, sim_wr, ring, sizeof(ring));
			zdsp_fw_tables(&z, &fw);
			CHECK(z.have_tables && z.vol_table[0] == 0x7fff && z.vol_table[12] == 0x4000 &&
			      z.vol_table[192] == 0, "real tables");
			CHECK(zdsp_eq_patch_ok(&fw), "real file: EQ patch does not match");
			z.eq_patch = 1;
			CHECK(boot(&z, &fw) == 0, "real boot in simulator");
			CHECK(z.eq_installed && S.mem[ZDSP_EQ_HOOK] == 0xf073, "real file: EQ not installed");
			CHECK(S.mem[0x7f] != 0, "entry vector written");
			printf("real file: %u sections, %u words, entry 0x%04x\n", fw.sections, fw.load_words, S.mem[0x7f]);
		}
	}

	sim_reset();
	if (fails) {
		printf("%d check(s) failed\n", fails);
		return 1;
	}
	printf("ALL_ZP100_DSP_CORE_TESTS_PASSED\n");
	return 0;
}
