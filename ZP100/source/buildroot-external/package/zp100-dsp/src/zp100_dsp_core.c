// SPDX-License-Identifier: GPL-2.0
/*
 * ZP100 TI TMS320VC5402 DSP protocol core. See zp100_dsp_core.h.
 */
#include "zp100_dsp_core.h"

#ifndef __KERNEL__
#include <string.h>
#include <stdio.h>
#define zd_snprintf snprintf
#else
#include <linux/string.h>
#include <linux/kernel.h>
#define zd_snprintf snprintf
#endif

static inline u16 le16_at(const u8 *p, u32 word)
{
	return (u16)(p[2 * word] | (p[2 * word + 1] << 8));
}

void zdsp_init(struct zdsp *z, void *hw,
	       u16 (*rd)(void *hw, unsigned int reg),
	       void (*wr)(void *hw, unsigned int reg, u16 val),
	       u8 *ring, u32 ring_size)
{
	memset(z, 0, sizeof(*z));
	z->hw = hw;
	z->rd = rd;
	z->wr = wr;
	z->ring = ring;
	z->ring_size = ring_size;
	z->vol = 40;		/* -26 dB until zp100d sends the real volume */
	z->dsp_bass = z->dsp_treble = 0x7fff;	/* force the first tone send */
	z->ocq = ZDSP_Q_OCQ;
	z->ocq_res = ZDSP_Q_OCQ_RES;
	z->icq = ZDSP_Q_ICQ;
	z->icq_res = ZDSP_Q_ICQ_RES;
	z->sp = z->rp = z->wp = ZDSP_OUTBUF;
	z->ep = ZDSP_OUTBUF + ZDSP_OUTBUF_WORDS;
}

/* ---------- firmware ---------- */

int zdsp_fw_parse(const u8 *data, size_t len, struct zdsp_fw *fw,
		  char *err, size_t errlen)
{
	const u8 *code = data;
	u32 avail, w = 0, entry = 0, last_addr = 0;

	memset(fw, 0, sizeof(*fw));
	if (len >= ZDSP_FW_HDR && memcmp(data, ZDSP_FW_MAGIC, 8) == 0) {
		u32 cw = data[8] | (data[9] << 8) | (data[10] << 16) | ((u32)data[11] << 24);
		u16 vn = le16_at(data + 12, 0), ln = le16_at(data + 14, 0);
		size_t need = ZDSP_FW_HDR + 2 * ((size_t)cw + vn + 2 * (size_t)ln);

		if (need > len || cw == 0) {
			zd_snprintf(err, errlen, "truncated container");
			return -EINVAL;
		}
		if ((vn && vn != ZDSP_VOL_TABLE) || (ln && ln != ZDSP_LOUD_TABLE)) {
			zd_snprintf(err, errlen, "unexpected table sizes %u/%u", vn, ln);
			return -EINVAL;
		}
		code = data + ZDSP_FW_HDR;
		avail = cw;
		if (vn) {
			fw->vol = code + 2 * cw;
			fw->vol_n = vn;
		}
		if (ln) {
			fw->ka = code + 2 * (cw + vn);
			fw->kb = fw->ka + 2 * ln;
			fw->loud_n = ln;
		}
	} else {
		if (len & 1) {
			zd_snprintf(err, errlen, "odd length");
			return -EINVAL;
		}
		avail = (u32)(len / 2);
	}

	for (;;) {
		u16 cnt, addr;

		if (w >= avail) {
			zd_snprintf(err, errlen, "no terminator");
			return -EINVAL;
		}
		cnt = le16_at(code, w);
		if (cnt == 0) {
			w++;
			break;
		}
		if (w + 2 + cnt > avail) {
			zd_snprintf(err, errlen, "section %u overruns file", fw->sections);
			return -EINVAL;
		}
		addr = le16_at(code, w + 1);
		if ((u32)addr + cnt > 0x10000) {
			zd_snprintf(err, errlen, "section %u wraps", fw->sections);
			return -EINVAL;
		}
		/* The code must not overwrite the mailbox, queues or PCM buffer. */
		if (addr < ZDSP_OUTBUF + ZDSP_OUTBUF_WORDS && addr + cnt > ZDSP_PARAM_BASE) {
			zd_snprintf(err, errlen, "section %u hits 0x400-0x1920", fw->sections);
			return -EINVAL;
		}
		if (addr <= ZDSP_ENTRY_VECTOR && addr + cnt > ZDSP_ENTRY_VECTOR)
			entry++;
		last_addr = addr;
		fw->load_words += cnt;
		fw->sections++;
		w += 2 + cnt;
	}
	if (entry != 1 || last_addr != ZDSP_ENTRY_VECTOR) {
		zd_snprintf(err, errlen, "entry vector 0x7f must be the last section");
		return -EINVAL;
	}
	fw->code = code;
	fw->code_words = w;
	return 0;
}

void zdsp_fw_tables(struct zdsp *z, const struct zdsp_fw *fw)
{
	unsigned int i;

	if (fw && fw->vol && fw->ka) {
		for (i = 0; i < ZDSP_VOL_TABLE; i++)
			z->vol_table[i] = le16_at(fw->vol, i);
		for (i = 0; i < ZDSP_LOUD_TABLE; i++) {
			z->ka[i] = le16_at(fw->ka, i);
			z->kb[i] = le16_at(fw->kb, i);
		}
		z->have_tables = 1;
		return;
	}
	/* Fallback: 0.5 dB steps from 0 dB (32767 * 10^(-0.025) ~ x30935/32768),
	 * silence at the end, loudness off. Within 0.2 dB of stock. */
	{
		u32 g = 32767;

		for (i = 0; i < ZDSP_VOL_TABLE; i++) {
			z->vol_table[i] = i >= 180 ? 0 : (u16)g;
			g = (g * 30935u) >> 15;
		}
	}
	memset(z->ka, 0, sizeof(z->ka));
	memset(z->kb, 0, sizeof(z->kb));
	z->have_tables = 0;
}

/* ---------- HPI access ----------
 * C54x HPI: writes through HPID_INC pre-increment HPIA, reads post-increment.
 */
void zdsp_read(struct zdsp *z, u16 addr, u16 *buf, unsigned int n)
{
	z->wr(z->hw, ZDSP_HPIA, addr);
	while (n--)
		*buf++ = z->rd(z->hw, ZDSP_HPID_INC);
}

void zdsp_write(struct zdsp *z, u16 addr, const u16 *buf, unsigned int n)
{
	z->wr(z->hw, ZDSP_HPIA, (u16)(addr - 1));
	while (n--)
		z->wr(z->hw, ZDSP_HPID_INC, *buf++);
}

u16 zdsp_peek(struct zdsp *z, u16 addr)
{
	z->wr(z->hw, ZDSP_HPIA, addr);
	return z->rd(z->hw, ZDSP_HPID);
}

void zdsp_poke(struct zdsp *z, u16 addr, u16 val)
{
	z->wr(z->hw, ZDSP_HPIA, addr);
	z->wr(z->hw, ZDSP_HPID, val);
}

void zdsp_ack_irq(struct zdsp *z)
{
	z->wr(z->hw, ZDSP_HPIC, ZDSP_HPIC_ACK);
}

/* ---------- queues: {rd, wr, mask} then 4-word entries ---------- */

void zdsp_cq_init(struct zdsp *z, u16 q, u16 entries)
{
	u16 hdr[3] = { 0, 0, (u16)(entries - 1) };

	zdsp_write(z, q, hdr, 3);
}

int zdsp_cq_get(struct zdsp *z, u16 q, u16 ent[4])
{
	u16 hdr[3];

	zdsp_read(z, q, hdr, 3);
	if (hdr[0] == hdr[1])
		return -1;
	zdsp_read(z, (u16)(q + 3 + (hdr[0] & hdr[2]) * 4), ent, 4);
	zdsp_poke(z, q, (u16)((hdr[0] + 1) & hdr[2]));
	return 0;
}

int zdsp_cq_full(struct zdsp *z, u16 q)
{
	u16 hdr[3];

	zdsp_read(z, q, hdr, 3);
	return ((hdr[1] + 1) & hdr[2]) == hdr[0];
}

int zdsp_cq_put(struct zdsp *z, u16 q, const u16 ent[4])
{
	u16 hdr[3];

	zdsp_read(z, q, hdr, 3);
	if (((hdr[1] + 1) & hdr[2]) == hdr[0])
		return -1;
	zdsp_write(z, (u16)(q + 3 + (hdr[1] & hdr[2]) * 4), ent, 4);
	zdsp_poke(z, (u16)(q + 1), (u16)((hdr[1] + 1) & hdr[2]));
	return 0;
}

/* ---------- boot ---------- */

const struct zdsp_cmd zdsp_boot_cmds[3] = {
	{ ZDSP_CMD_SER2_CONFIG, { 16, 0x2800, 0x1800, 0 } },
	{ ZDSP_CMD_SYS_CONFIG, { 1, 1, 0, 0 } },
	{ ZDSP_CMD_FLUSH, { 0, 0, 0, 0 } },
};

#include "zp100_dsp_eq_code.h"

int zdsp_fw_word(const struct zdsp_fw *fw, u16 addr, u16 *val)
{
	u32 w = 0;

	if (!fw || !fw->code)
		return 0;
	for (;;) {
		u16 cnt = le16_at(fw->code, w), a;

		if (cnt == 0)
			return 0;
		a = le16_at(fw->code, w + 1);
		if (addr >= a && (u32)addr < (u32)a + cnt) {
			*val = le16_at(fw->code, w + 2 + (addr - a));
			return 1;
		}
		w += 2 + cnt;
	}
}

int zdsp_eq_patch_ok(const struct zdsp_fw *fw)
{
	u16 v[4];
	u32 a;

	if (!zdsp_fw_word(fw, ZDSP_EQ_HOOK, &v[0]) || !zdsp_fw_word(fw, ZDSP_EQ_HOOK + 1, &v[1]) ||
	    !zdsp_fw_word(fw, ZDSP_EQ_BIQUAD, &v[2]) || !zdsp_fw_word(fw, ZDSP_EQ_BIQUAD + 1, &v[3]))
		return 0;
	if (v[0] != ZDSP_EQ_HOOK_W0 || v[1] != ZDSP_EQ_HOOK_W1 ||
	    v[2] != ZDSP_EQ_BIQUAD_W0 || v[3] != ZDSP_EQ_BIQUAD_W1)
		return 0;
	/* The firmware must not load anything of its own where the EQ lives. */
	for (a = ZDSP_EQ_REGION; a < ZDSP_EQ_REGION_END; a++)
		if (zdsp_fw_word(fw, (u16)a, &v[0]))
			return 0;
	return ZDSP_EQ_CODE_ADDR + ARRAY_SIZE(zdsp_eq_code) <= ZDSP_EQ_STATE2;
}

int zdsp_eq_stages(const struct zdsp *z)
{
	int b, n = 0;

	if (!z->eq_installed)
		return 0;
	for (b = 0; b < ZDSP_EQ_BANDS; b++)
		n += z->eq_on[b] ? 2 : 0;
	return n;
}

/*
 * Write the stage table, coefficients and fresh state. The DSP may run a
 * block meanwhile: the table is cut to "no stages" first and the first entry
 * is written last, so it never runs a stage half written.
 */
static void eq_write(struct zdsp *z)
{
	u16 desc[3 * ZDSP_EQ_STAGES + 1], zero[8] = { 0 };
	int b, n = 0;

	if (!z->eq_installed)
		return;
	zdsp_poke(z, ZDSP_EQ_DESC, 0);
	for (b = 0; b < ZDSP_EQ_BANDS; b++) {
		u16 c[ZDSP_EQ_COEFS];
		int k, ch;

		if (!z->eq_on[b])
			continue;
		for (k = 0; k < ZDSP_EQ_COEFS; k++)
			c[k] = (u16)z->eq_coef[b][k];
		zdsp_write(z, ZDSP_EQ_COEF + ZDSP_EQ_COEFS * b, c, ZDSP_EQ_COEFS);
		for (ch = 0; ch < 2; ch++) {
			u16 st = ZDSP_EQ_STATE_AT(2 * b + ch);

			zdsp_write(z, st, zero, 8);
			desc[3 * n] = ch ? ZDSP_EQ_BUF_R : ZDSP_EQ_BUF_L;
			desc[3 * n + 1] = st;
			desc[3 * n + 2] = ZDSP_EQ_COEF + ZDSP_EQ_COEFS * b;
			n++;
		}
	}
	desc[3 * n] = 0;
	if (n == 0)
		return;
	zdsp_write(z, ZDSP_EQ_DESC + 1, desc + 1, 3 * n);	/* entry 0's state on, and the end mark */
	zdsp_poke(z, ZDSP_EQ_DESC, desc[0]);
}

void zdsp_set_eq(struct zdsp *z, const u8 on[ZDSP_EQ_BANDS],
		 const s16 coef[ZDSP_EQ_BANDS][ZDSP_EQ_COEFS])
{
	int b, k;

	for (b = 0; b < ZDSP_EQ_BANDS; b++) {
		z->eq_on[b] = on[b] ? 1 : 0;
		for (k = 0; k < ZDSP_EQ_COEFS; k++)
			z->eq_coef[b][k] = coef[b][k];
	}
	eq_write(z);
}

/* EQ region: our code, an empty stage table and zeroed state. */
static void eq_install_region(struct zdsp *z)
{
	u16 zero[ZDSP_EQ_REGION_END - ZDSP_EQ_REGION];

	memset(zero, 0, sizeof(zero));
	zdsp_write(z, ZDSP_EQ_REGION, zero, ZDSP_EQ_CODE_ADDR - ZDSP_EQ_REGION);
	zdsp_write(z, ZDSP_EQ_CODE_ADDR, zdsp_eq_code, ARRAY_SIZE(zdsp_eq_code));
	zdsp_write(z, ZDSP_EQ_STATE2, zero, ZDSP_EQ_REGION_END - ZDSP_EQ_STATE2);
}

int zdsp_load(struct zdsp *z, const struct zdsp_fw *fw)
{
	u16 blk[ZDSP_PARAM_WORDS], back[ZDSP_PARAM_WORDS];
	u16 sec[64];
	u32 w = 0;
	int i, patch, hooked = 0;

	z->wr(z->hw, ZDSP_HPIC, ZDSP_HPIC_BOOT);

	/* Parameter block: queue and buffer addresses at words 12..17. */
	memset(blk, 0, sizeof(blk));
	blk[12] = ZDSP_Q_OCQ;
	blk[13] = ZDSP_Q_OCQ_RES;
	blk[14] = ZDSP_Q_ICQ;
	blk[15] = ZDSP_Q_ICQ_RES;
	blk[16] = ZDSP_OUTBUF;
	blk[17] = ZDSP_OUTBUF + ZDSP_OUTBUF_WORDS;
	zdsp_write(z, ZDSP_PARAM_BASE, blk, ZDSP_PARAM_WORDS);
	zdsp_read(z, ZDSP_PARAM_BASE, back, ZDSP_PARAM_WORDS);
	if (memcmp(blk, back, sizeof(blk)) != 0)
		return -ENODEV;

	z->ocq = blk[12];
	z->ocq_res = blk[13];
	z->icq = blk[14];
	z->icq_res = blk[15];
	z->sp = z->rp = z->wp = blk[16];
	z->ep = blk[17];
	z->full = 0;
	zdsp_cq_init(z, z->ocq, ZDSP_Q_ENTRIES);
	zdsp_cq_init(z, z->ocq_res, ZDSP_Q_ENTRIES);
	zdsp_cq_init(z, z->icq, ZDSP_Q_ENTRIES);
	zdsp_cq_init(z, z->icq_res, ZDSP_Q_ENTRIES);

	if (!fw || !fw->code)
		return -EINVAL;
	z->eq_installed = 0;
	patch = z->eq_patch && zdsp_eq_patch_ok(fw);
	if (patch)
		eq_install_region(z);	/* before the stream: its last word starts the DSP */
	for (;;) {
		u16 cnt = le16_at(fw->code, w), addr;
		u32 done = 0;

		if (cnt == 0)
			break;
		addr = le16_at(fw->code, w + 1);
		w += 2;
		/* Stream each section through one HPIA load. */
		z->wr(z->hw, ZDSP_HPIA, (u16)(addr - 1));
		while (done < cnt) {
			u32 n = cnt - done, k;

			if (n > 64)
				n = 64;
			for (k = 0; k < n; k++) {
				u32 at = addr + done + k;

				sec[k] = le16_at(fw->code, w + done + k);
				if (patch && at == ZDSP_EQ_HOOK) {
					sec[k] = 0xf073;	/* b EQ code */
					hooked++;
				} else if (patch && at == ZDSP_EQ_HOOK + 1) {
					sec[k] = ZDSP_EQ_CODE_ADDR;
					hooked++;
				}
			}
			for (k = 0; k < n; k++)
				z->wr(z->hw, ZDSP_HPID_INC, sec[k]);
			done += n;
		}
		w += cnt;
	}
	for (i = 0; i < ZDSP_PARAM_WORDS; i++)
		z->params[i] = back[i];
	z->eq_installed = (hooked == 2);
	eq_write(z);	/* bands set before this boot */
	return 0;
}

u16 zdsp_sys_flag(struct zdsp *z)
{
	u16 v = zdsp_peek(z, ZDSP_SYS_FLAG);

	if (v)
		zdsp_poke(z, ZDSP_SYS_FLAG, 0);
	return v;
}

void zdsp_mbox_start(struct zdsp *z, const struct zdsp_cmd *c)
{
	u16 blk[6] = { c->cmd, c->arg[0], c->arg[1], c->arg[2], c->arg[3], 0 };

	zdsp_write(z, ZDSP_MBOX_CMD, blk, 6);
	zdsp_poke(z, ZDSP_MBOX_CMD, c->cmd);
	z->wr(z->hw, ZDSP_HPIC, ZDSP_HPIC_DSPINT);
	z->st.mbox_cmds++;
}

int zdsp_mbox_done(struct zdsp *z, u16 *result)
{
	u16 v = zdsp_peek(z, ZDSP_MBOX_CMD);

	if (!(v & ZDSP_MBOX_DONE))
		return 0;
	if (result)
		*result = zdsp_peek(z, ZDSP_MBOX_RESULT);
	zdsp_poke(z, ZDSP_MBOX_CMD, 0);
	return 1;
}

/* ---------- host ring ---------- */

u32 zdsp_ring_wspan(const struct zdsp *z, u8 **ptr)
{
	u32 off = z->ring_head & (z->ring_size - 1);
	u32 span = z->ring_size - off, space = zdsp_ring_space(z);

	*ptr = z->ring + off;
	return span < space ? span : space;
}

void zdsp_ring_commit(struct zdsp *z, u32 n)
{
	z->ring_head += n;
}

void zdsp_ring_discard(struct zdsp *z)
{
	z->ring_tail = z->ring_head;
}

u32 zdsp_dsp_buffered(const struct zdsp *z)
{
	if (z->full)
		return (u32)(z->ep - z->sp);
	if (z->wp >= z->rp)
		return (u32)(z->wp - z->rp);
	return (u32)(z->ep - z->sp) - (u32)(z->rp - z->wp);
}

u32 zdsp_out_pending(const struct zdsp *z)
{
	return zdsp_ring_fill(z) + 2 * zdsp_dsp_buffered(z);
}

/* ---------- line-in ---------- */

void zdsp_cap_init(struct zdsp *z, u8 *buf, u32 size)
{
	z->cap = buf;
	z->cap_size = buf ? size : 0;
	z->cap_head = z->cap_tail = 0;
}

u32 zdsp_cap_rspan(const struct zdsp *z, u8 **ptr)
{
	u32 off = z->cap_tail & (z->cap_size - 1);
	u32 span = z->cap_size - off, fill = zdsp_cap_fill(z);

	*ptr = z->cap + off;
	return span < fill ? span : fill;
}

void zdsp_cap_consume(struct zdsp *z, u32 n)
{
	z->cap_tail += n;
}

void zdsp_cap_flush(struct zdsp *z)
{
	z->cap_tail = z->cap_head;
}

void zdsp_monitor(struct zdsp *z, int on, u32 prime, u32 target)
{
	/* Turning it on again only updates the delays: no re-prime, no gap. */
	if (on && !z->mon_on) {
		zdsp_ring_discard(z);
		z->mon_hold = 1;
	}
	z->mon_prime = prime & ~3u;
	z->mon_target = target < z->mon_prime ? z->mon_prime : target;
	z->mon_on = on;
}

/* Read n bytes (even) of DSP memory at addr into a power-of-two ring. */
static void dsp_to_ring(struct zdsp *z, u16 addr, u8 *buf, u32 size, u32 *head, u32 n)
{
	u32 words = n / 2;

	z->wr(z->hw, ZDSP_HPIA, addr);
	while (words--) {
		u16 v = z->rd(z->hw, ZDSP_HPID_INC);
		u32 off = *head & (size - 1);

		buf[off] = (u8)v;
		buf[off + 1] = (u8)(v >> 8);
		*head += 2;
	}
}

/* Stock dsp_input_copy: the block is e[2] bytes at DSP word address e[1]. */
static void input_block(struct zdsp *z, u16 addr, u16 len)
{
	u32 n = len, i;
	int to_cap, to_mon;

	if (!z->cap_on && !z->mon_on)
		return;
	if (n == 0 || (n & 1) || n > ZDSP_IN_MAX) {
		z->st.in_bad++;
		return;
	}
	z->st.in_bytes += n;
	z->st.in_last = len;
	to_cap = z->cap_on && z->cap_size;
	if (to_cap && z->cap_size - zdsp_cap_fill(z) < n) {
		z->st.in_overruns++;
		to_cap = 0;
	}
	to_mon = z->mon_on;
	if (to_mon && (zdsp_out_pending(z) + n > z->mon_target || zdsp_ring_space(z) < n)) {
		z->st.mon_drops++;
		to_mon = 0;
	}
	if (to_cap) {
		u32 from = z->cap_head;

		dsp_to_ring(z, addr, z->cap, z->cap_size, &z->cap_head, n);
		for (i = 0; to_mon && i < n; i++)
			z->ring[(z->ring_head + i) & (z->ring_size - 1)] =
				z->cap[(from + i) & (z->cap_size - 1)];
		if (to_mon)
			z->ring_head += n;
	} else if (to_mon) {
		dsp_to_ring(z, addr, z->ring, z->ring_size, &z->ring_head, n);
	}
}

/* ---------- valve warmth ---------- */

static s32 warm_clamp(s32 v, s32 max)
{
	return v < 0 ? 0 : v > max ? max : v;
}

void zdsp_set_warm(struct zdsp *z, s32 k2, s32 k3, s32 kl)
{
	struct zdsp_warm *w = &z->warm;

	k2 = warm_clamp(k2, ZDSP_WARM_MAX);
	k3 = warm_clamp(k3, ZDSP_WARM_MAX3);
	kl = warm_clamp(kl, ZDSP_WARM_MAX3);
	if (k2 == w->k2 && k3 == w->k3 && kl == w->kl)
		return;
	if (!w->on)
		memset(w->ch, 0, sizeof(w->ch));
	w->k2 = k2;
	w->k3 = k3;
	w->kl = kl;
	w->gain = 128 * 4096 / (4096 + k2);
	w->on = k2 || k3 || kl;
}

/* Integer only (the kernel has no FPU). Every product fits in 32 bits: the
 * states never exceed full scale (2^23), the correction is at most 2^20.4. */
s16 zdsp_warm_sample(struct zdsp_warm *w, int ch, s16 in)
{
	s32 x = (s32)in * 256, h, l, sq, y;

	w->ch[ch].h1 += ((x - w->ch[ch].h1) >> 7) * 74;		/* 6 kHz, twice */
	w->ch[ch].h2 += ((w->ch[ch].h1 - w->ch[ch].h2) >> 7) * 74;
	w->ch[ch].l += (x - w->ch[ch].l) >> 6;			/* 110 Hz */
	h = w->ch[ch].h2 >> 8;
	l = w->ch[ch].l >> 8;

	sq = h * h;						/* Q30 */
	w->ch[ch].dc += (sq - w->ch[ch].dc) >> 11;		/* 3.4 Hz */
	y = x + (((sq - w->ch[ch].dc) >> 11) * w->k2 >> 8);
	y -= (((sq >> 15) * h) >> 15) * w->k3 >> 4;
	y -= ((((l * l) >> 15) * l) >> 15) * w->kl >> 4;

	y = y * w->gain + w->ch[ch].err;			/* Q30 */
	w->ch[ch].err = y & 0x7fff;
	y >>= 15;
	if (y > 32767 || y < -32768) {
		w->ch[ch].err = 0;
		y = y < 0 ? -32768 : 32767;
	}
	return (s16)y;
}

/* Write n bytes (even) from the ring tail into DSP memory at addr. */
static void ring_to_dsp(struct zdsp *z, u16 addr, u32 n)
{
	u32 words = n / 2;

	z->wr(z->hw, ZDSP_HPIA, (u16)(addr - 1));
	while (words) {
		u32 off = z->ring_tail & (z->ring_size - 1);
		u32 span = (z->ring_size - off) / 2;
		const u8 *p = z->ring + off;

		if (span > words)
			span = words;
		words -= span;
		if (z->warm.on) {
			int ch = (z->ring_tail >> 1) & 1;

			z->ring_tail += span * 2;
			while (span--) {
				s16 v = (s16)(p[0] | (p[1] << 8));

				z->wr(z->hw, ZDSP_HPID_INC, (u16)zdsp_warm_sample(&z->warm, ch, v));
				ch ^= 1;
				p += 2;
			}
			continue;
		}
		z->ring_tail += span * 2;
		while (span--) {
			z->wr(z->hw, ZDSP_HPID_INC, (u16)(p[0] | (p[1] << 8)));
			p += 2;
		}
	}
}

int zdsp_service(struct zdsp *z)
{
	u16 e[4];
	int freed = 0, guard;

	/* DSP finished with output chunks: move the read pointer. */
	for (guard = 0; guard < ZDSP_Q_ENTRIES && zdsp_cq_get(z, z->ocq_res, e) == 0; guard++) {
		if (e[0] == ZDSP_ENT_OUT_DONE) {
			u32 rp = (u32)e[1] + e[2] / 2;

			if (rp >= z->ep)
				rp = z->sp + (rp - z->ep);
			z->rp = (u16)rp;
			z->full = 0;
			z->st.done_entries++;
		} else {
			z->st.unknown_entries++;
		}
	}

	/* Input (line-in) requests: copy the block if capture or the monitor
	 * wants it, then acknowledge it as stock does. */
	for (guard = 0; guard < ZDSP_Q_ENTRIES && zdsp_cq_get(z, z->icq, e) == 0; guard++) {
		if (e[0] == ZDSP_ENT_IN) {
			input_block(z, e[1], e[2]);
			e[0] |= 0x80;
			e[3] = 0;
			if (zdsp_cq_put(z, z->icq_res, e) == 0)
				z->st.in_acks++;
		} else {
			z->st.unknown_entries++;
		}
	}

	/* Monitor: hold the output until mon_prime bytes are waiting, at the
	 * start and again whenever it has run dry. */
	if (z->mon_on) {
		if (!z->mon_hold && zdsp_out_pending(z) == 0) {
			z->mon_hold = 1;
			z->st.mon_underruns++;
		}
		if (z->mon_hold && zdsp_ring_fill(z) >= z->mon_prime)
			z->mon_hold = 0;
		if (z->mon_hold)
			return freed;
	}

	/* Output: as stock dsp_output_copy, contiguous chunks of <= 0x900. */
	for (guard = 0; guard < 64; guard++) {
		u32 avail = zdsp_ring_fill(z) & ~1u, space, n;
		u16 ent[4];

		if (avail == 0)
			break;
		if (z->wp < z->rp)
			space = (u32)(z->rp - z->wp);
		else if (z->full)
			space = 0;
		else
			space = (u32)(z->ep - z->wp);
		space *= 2;
		if (space == 0)
			break;
		if (zdsp_cq_full(z, z->ocq)) {
			z->st.ocq_full++;
			break;
		}
		n = avail;
		if (n > space)
			n = space;
		if (n > ZDSP_CHUNK_MAX)
			n = ZDSP_CHUNK_MAX;

		ent[0] = ZDSP_ENT_OUT;
		ent[1] = z->wp;
		ent[2] = (u16)n;
		ent[3] = 0;
		ring_to_dsp(z, z->wp, n);
		if (zdsp_cq_put(z, z->ocq, ent) != 0) {
			/* Checked above; cannot happen while we hold the lock. */
			z->st.ocq_full++;
			break;
		}
		z->wp = (u16)(z->wp + n / 2);
		if (z->wp >= z->ep)
			z->wp = z->sp;
		if (z->wp == z->rp)
			z->full = 1;
		z->st.bytes_to_dsp += n;
		z->st.chunks++;
		freed = 1;
	}
	return freed;
}

/* ---------- volume and tone (stock volume_loudness_table) ---------- */

static void tone_cmds(struct zdsp *z, struct zdsp_cmd *cmds, int *nc)
{
	s32 b = z->bass > z->max_effect ? z->max_effect : z->bass;
	s32 t = z->treble > z->max_effect ? z->max_effect : z->treble;

	if (b != z->dsp_bass) {
		z->dsp_bass = b;
		cmds[*nc].cmd = ZDSP_CMD_TONE;
		cmds[*nc].arg[0] = 0;
		cmds[*nc].arg[1] = (u16)b;
		cmds[*nc].arg[2] = cmds[*nc].arg[3] = 0;
		(*nc)++;
	}
	if (t != z->dsp_treble) {
		z->dsp_treble = t;
		cmds[*nc].cmd = ZDSP_CMD_TONE;
		cmds[*nc].arg[0] = 1;
		cmds[*nc].arg[1] = (u16)t;
		cmds[*nc].arg[2] = cmds[*nc].arg[3] = 0;
		(*nc)++;
	}
}

int zdsp_set_volume(struct zdsp *z, s32 vol, s32 loudness, struct zdsp_cmd *cmds)
{
	s32 idx = vol + 12, lidx = vol / 2;
	int nc = 0;

	if (idx < 0)
		idx = 0;
	if (idx > ZDSP_VOL_TABLE - 1)
		idx = ZDSP_VOL_TABLE - 1;
	if (lidx < 0)
		lidx = 0;
	if (lidx > ZDSP_LOUD_TABLE - 1)
		lidx = ZDSP_LOUD_TABLE - 1;
	z->vol = vol;
	z->loudness = loudness;
	z->vol_idx = (u16)idx;
	/* Less bass/treble boost near full volume. */
	if (idx <= 12)
		z->max_effect = 0;
	else if (idx > 31)
		z->max_effect = 10;
	else
		z->max_effect = (u16)((idx - 12) / 2);

	tone_cmds(z, cmds, &nc);
	cmds[nc].cmd = ZDSP_CMD_VOLUME;
	cmds[nc].arg[0] = z->vol_table[idx];
	cmds[nc].arg[1] = (u16)loudness;
	cmds[nc].arg[2] = z->ka[lidx];
	cmds[nc].arg[3] = z->kb[lidx];
	return nc + 1;
}

int zdsp_set_tone(struct zdsp *z, int treble, s32 value, struct zdsp_cmd *cmds)
{
	int nc = 0;

	if (value < -10)
		value = -10;
	if (value > 10)
		value = 10;
	if (treble)
		z->treble = value;
	else
		z->bass = value;
	tone_cmds(z, cmds, &nc);
	return nc;
}
