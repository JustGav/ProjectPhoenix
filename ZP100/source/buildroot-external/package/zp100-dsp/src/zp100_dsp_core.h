/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ZP100 TI TMS320VC5402 DSP protocol core.
 *
 * This is the part of the driver that talks to the DSP over its 8-bit host
 * port interface (HPI-8). It has no kernel dependencies, so the same file is
 * built into the kernel module and into the host test against a simulated
 * DSP (test/). Everything here was recovered from the stock ZP100
 * /modules/audiodev.o (dspdev.c), see docs/research/hardware-zp100.md M.10d.
 *
 * Locking is the caller's job: every function that touches the HPI must run
 * under one lock, because HPIA is shared state.
 */
#ifndef ZP100_DSP_CORE_H
#define ZP100_DSP_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef int32_t s32;
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#endif

/* HPI register offsets from the CS1 base (HCNTL1:0 on A3:A2). */
#define ZDSP_HPIC		0x0	/* control */
#define ZDSP_HPID_INC		0x4	/* data, HPIA auto-increment */
#define ZDSP_HPIA		0x8	/* address */
#define ZDSP_HPID		0xc	/* data, no increment */

#define ZDSP_HPIC_BOOT		0x0101	/* BOB: first byte is the low byte */
#define ZDSP_HPIC_DSPINT	0x0505	/* BOB | DSPINT: interrupt the DSP */
#define ZDSP_HPIC_ACK		0x0909	/* BOB | HINT: clear the host interrupt */

/* DSP data memory map used by the stock firmware. */
#define ZDSP_PARAM_BASE		0x400	/* 20-word parameter block / mailbox */
#define ZDSP_PARAM_WORDS	20
#define ZDSP_MBOX_CMD		0x400	/* command word; DSP sets 0x80 when done */
#define ZDSP_MBOX_RESULT	0x405
#define ZDSP_MBOX_DONE		0x80
#define ZDSP_SYS_FLAG		0x406	/* DSP writes 9 when it has booted */
#define ZDSP_SYS_READY		9
#define ZDSP_ENTRY_VECTOR	0x007f	/* HPI boot: writing it starts the DSP */

#define ZDSP_Q_ENTRIES		16
#define ZDSP_Q_WORDS		(3 + ZDSP_Q_ENTRIES * 4)	/* 0x43 */
#define ZDSP_Q_OCQ		0x414	/* host -> DSP: output chunks */
#define ZDSP_Q_OCQ_RES		(ZDSP_Q_OCQ + 1 * ZDSP_Q_WORDS)	/* 0x457 */
#define ZDSP_Q_ICQ		(ZDSP_Q_OCQ + 2 * ZDSP_Q_WORDS)	/* 0x49a */
#define ZDSP_Q_ICQ_RES		(ZDSP_Q_OCQ + 3 * ZDSP_Q_WORDS)	/* 0x4dd */
#define ZDSP_OUTBUF		(ZDSP_Q_OCQ + 4 * ZDSP_Q_WORDS)	/* 0x520 */
#define ZDSP_OUTBUF_WORDS	0x1400
#define ZDSP_CHUNK_MAX		0x900	/* bytes per output chunk */
#define ZDSP_IN_MAX		0x1000	/* largest input block we copy, bytes */

/* Queue entry types. */
#define ZDSP_ENT_OUT		1
#define ZDSP_ENT_OUT_DONE	0x81
#define ZDSP_ENT_IN		3

/* Mailbox ("system") commands. Names follow the stock proc table. */
#define ZDSP_CMD_ODELAY		1
#define ZDSP_CMD_SYS_CONFIG	4
#define ZDSP_CMD_SER1_CONFIG	5
#define ZDSP_CMD_SER2_CONFIG	6
#define ZDSP_CMD_BEGIN_XFR	7
#define ZDSP_CMD_FLUSH		8
#define ZDSP_CMD_TONE		15	/* {0 = bass / 1 = treble, value} */
#define ZDSP_CMD_VOLUME		22	/* {gain Q15, loudness, KA, KB} */
#define ZDSP_CMD_RVOLUME	24

/* Stock volume units: index = vol + 12 into a 193-entry Q15 table in
 * ~0.5 dB steps, so vol -12 is 0 dB, 0 is -6 dB and 180 is silence. */
#define ZDSP_VOL_MIN		(-12)
#define ZDSP_VOL_MAX		180
#define ZDSP_VOL_TABLE		193
#define ZDSP_LOUD_TABLE		61

/* Firmware file: "ZPDSPFW1", u32 code_words, u16 vol_n, u16 loud_n, then the
 * code stream, vol table, KA table, KB table (all little-endian u16). A bare
 * code stream (no magic) is also accepted. The code stream is the stock
 * embedded format: {count, addr, data[count]}... terminated by count 0. */
#define ZDSP_FW_MAGIC		"ZPDSPFW1"
#define ZDSP_FW_HDR		16

struct zdsp_fw {
	const u8 *code;		/* code stream, LE u16 */
	u32 code_words;		/* words in the stream incl. the terminator */
	u32 load_words;		/* data words that will be written */
	u16 sections;
	const u8 *vol;		/* NULL if the file has no tables */
	const u8 *ka;
	const u8 *kb;
	u16 vol_n;
	u16 loud_n;
};

/*
 * Band EQ: our stages added after the stock filter chain (zp100_dsp_eq.s).
 * The driver writes them into DSP memory the stock program never uses and
 * turns the stock instruction at HOOK into a branch to them, but only when
 * the stock words at HOOK and BIQUAD are the expected ones. The stock program
 * leaves 0x2ba..0x3ff alone. The code (at 0x350) splits the stage states.
 */
#define ZDSP_EQ_BANDS		10
#define ZDSP_EQ_STAGES		(2 * ZDSP_EQ_BANDS)	/* left and right */
#define ZDSP_EQ_HOOK		0x3022	/* st #9728,*sp(0x23): after the stock filters */
#define ZDSP_EQ_HOOK_W0		0x7623
#define ZDSP_EQ_HOOK_W1		0x2600
#define ZDSP_EQ_BIQUAD		0x32ad	/* stock double-precision biquad */
#define ZDSP_EQ_BIQUAD_W0	0x4a16	/* pshm ar6 */
#define ZDSP_EQ_BIQUAD_W1	0xeefe	/* frame -2 */
#define ZDSP_EQ_SAVE		0x02c0	/* caller's AR1 */
#define ZDSP_EQ_DESC		0x02c2	/* {buffer, state, coef} per stage, then 0 */
#define ZDSP_EQ_COEF		0x0300	/* 5 words per band: b0 b1 b2 -a1 -a2, Q14 */
#define ZDSP_EQ_STATE		0x0338	/* 8 words per stage: the first 3 stages, */
#define ZDSP_EQ_STATE2		0x0368	/* and the rest, after the code */
#define ZDSP_EQ_STATE_AT(n)	((n) < 3 ? ZDSP_EQ_STATE + 8 * (n) : ZDSP_EQ_STATE2 + 8 * ((n) - 3))
#define ZDSP_EQ_REGION		0x02c0	/* first word we use */
#define ZDSP_EQ_REGION_END	0x03f0	/* one past the last state */
#define ZDSP_EQ_BUF_L		0x2600	/* stock left block buffer (126 x 32-bit) */
#define ZDSP_EQ_BUF_R		0x26fc	/* stock right block buffer */
#define ZDSP_EQ_COEFS		5

/*
 * Valve warmth: a harmonic stage run by the SH-4 on the PCM on its way from
 * the host ring to the DSP, so every source passes through it (the line-in
 * monitor too) and the DSP's volume comes after it. It adds no delay. Off, the
 * samples are untouched.
 *
 *   h = x below about 6 kHz,  l = x below about 110 Hz
 *   y = g * (x + k2*(h*h - mean) - k3*h^3 - kl*l^3)
 *
 * h*h gives the second harmonic of a single-ended triode stage, h^3 the third
 * of the push-pull output stage and l^3 the output transformer's core at low
 * frequencies. All grow with level. Only h is shaped, so the harmonics of the
 * top octaves, which would fold back below 22 kHz, are never made. g leaves
 * room for the asymmetric peak. k2, k3 and kl are Q12.
 */
#define ZDSP_WARM_MAX		255	/* k2 (0.062) */
#define ZDSP_WARM_MAX3		511	/* k3 and kl (0.125) */

struct zdsp_warm {
	int on;
	s32 k2, k3, kl;
	s32 gain;		/* Q7 */
	struct {
		s32 h1, h2, l;	/* low-pass states, Q23 */
		s32 dc;		/* mean of h*h, Q30 */
		s32 err;	/* output rounding carried to the next sample */
	} ch[2];
};

struct zdsp_stats {
	u32 bytes_to_dsp;
	u32 chunks;
	u32 done_entries;
	u32 in_acks;
	u32 ocq_full;
	u32 unknown_entries;
	u32 mbox_cmds;
	u32 mbox_timeouts;
	u32 in_bytes;		/* line-in bytes copied from the DSP */
	u32 in_overruns;	/* blocks dropped: capture ring full */
	u32 in_bad;		/* blocks with an odd or oversized length */
	u32 mon_drops;		/* blocks the monitor dropped (queue at target) */
	u32 mon_underruns;	/* monitor ran dry and primed again */
	u16 in_last;		/* length of the last input block */
};

struct zdsp {
	void *hw;
	u16 (*rd)(void *hw, unsigned int reg);
	void (*wr)(void *hw, unsigned int reg, u16 val);

	/* DSP-side output buffer, in DSP word addresses. */
	u16 ocq, ocq_res, icq, icq_res;
	u16 sp, ep, rp, wp;
	int full;

	/* Host ring of PCM bytes; size is a power of two, counters free-run. */
	u8 *ring;
	u32 ring_size;
	u32 ring_head;		/* bytes written by userspace */
	u32 ring_tail;		/* bytes handed to the DSP */

	/* Line-in. The DSP hands over each captured block (44.1 kHz stereo
	 * s16, like the output) with an input request. cap_on: copy blocks to
	 * the capture ring for readers. mon_on: play them at once by putting
	 * them in the output ring. The monitor primes to mon_prime bytes
	 * waiting (host ring + DSP buffer) and then drops any block that would
	 * take that past mon_target, which bounds the delay; ADC and DAC share
	 * the codec clock, so it does not drift. */
	u8 *cap;
	u32 cap_size;		/* power of two, 0 = no capture ring */
	u32 cap_head, cap_tail;
	int cap_on, mon_on, mon_hold;
	u32 mon_prime, mon_target;

	/* Volume and tone, stock semantics. */
	u16 vol_table[ZDSP_VOL_TABLE];
	u16 ka[ZDSP_LOUD_TABLE];
	u16 kb[ZDSP_LOUD_TABLE];
	int have_tables;
	s32 vol;
	s32 loudness;
	s32 bass, treble;	/* requested */
	s32 dsp_bass, dsp_treble;	/* last sent */
	u16 vol_idx;
	u16 max_effect;

	u16 params[ZDSP_PARAM_WORDS];	/* last read-back of 0x400.. */

	/* Band EQ. eq_patch: install it at the next load. eq_installed: the
	 * running program has it. eq_on/eq_coef: what is (or will be) loaded. */
	int eq_patch;
	int eq_installed;
	u8 eq_on[ZDSP_EQ_BANDS];
	s16 eq_coef[ZDSP_EQ_BANDS][ZDSP_EQ_COEFS];
	struct zdsp_warm warm;
	struct zdsp_stats st;
};

struct zdsp_cmd {
	u16 cmd;
	u16 arg[4];
};

void zdsp_init(struct zdsp *z, void *hw,
	       u16 (*rd)(void *hw, unsigned int reg),
	       void (*wr)(void *hw, unsigned int reg, u16 val),
	       u8 *ring, u32 ring_size);

/* Parse and check a firmware file. err gets a short reason on failure. */
int zdsp_fw_parse(const u8 *data, size_t len, struct zdsp_fw *fw,
		  char *err, size_t errlen);
/* Copy the tables from a parsed file (or build fallback tables). */
void zdsp_fw_tables(struct zdsp *z, const struct zdsp_fw *fw);

/* Raw HPI access. */
void zdsp_read(struct zdsp *z, u16 addr, u16 *buf, unsigned int n);
void zdsp_write(struct zdsp *z, u16 addr, const u16 *buf, unsigned int n);
u16 zdsp_peek(struct zdsp *z, u16 addr);
void zdsp_poke(struct zdsp *z, u16 addr, u16 val);
void zdsp_ack_irq(struct zdsp *z);

/* Boot, step 1: check the port, set up the queues and download the code.
 * Writing the entry vector (last) starts the DSP. 0, -ENODEV (port check
 * failed) or -EINVAL (bad image). */
int zdsp_load(struct zdsp *z, const struct zdsp_fw *fw);
/* Boot, step 2: poll until this returns ZDSP_SYS_READY. Clears the flag. */
u16 zdsp_sys_flag(struct zdsp *z);
/* The three set-up commands stock sends once the DSP is ready. */
extern const struct zdsp_cmd zdsp_boot_cmds[3];

/* Mailbox: start a command, then poll zdsp_mbox_done() until it is 1. */
void zdsp_mbox_start(struct zdsp *z, const struct zdsp_cmd *c);
int zdsp_mbox_done(struct zdsp *z, u16 *result);

/* Queues (exposed for the test). */
void zdsp_cq_init(struct zdsp *z, u16 q, u16 entries);
int zdsp_cq_get(struct zdsp *z, u16 q, u16 ent[4]);
int zdsp_cq_put(struct zdsp *z, u16 q, const u16 ent[4]);
int zdsp_cq_full(struct zdsp *z, u16 q);

/* Steady state: consume DSP results, answer input requests and push as much
 * of the host ring into the DSP buffer as fits. Returns 1 if host ring space
 * was freed (wake writers). */
int zdsp_service(struct zdsp *z);

/* Host ring helpers. */
static inline u32 zdsp_ring_fill(const struct zdsp *z)
{
	return z->ring_head - z->ring_tail;
}

static inline u32 zdsp_ring_space(const struct zdsp *z)
{
	return z->ring_size - zdsp_ring_fill(z);
}

/* Contiguous writable bytes at the head (call zdsp_ring_commit after). */
u32 zdsp_ring_wspan(const struct zdsp *z, u8 **ptr);
void zdsp_ring_commit(struct zdsp *z, u32 n);
void zdsp_ring_discard(struct zdsp *z);
/* Words of PCM queued inside the DSP buffer. */
u32 zdsp_dsp_buffered(const struct zdsp *z);
/* Bytes waiting to be played: host ring plus DSP buffer. */
u32 zdsp_out_pending(const struct zdsp *z);

/* Line-in capture ring and monitor. zdsp_monitor sets the monitor's
 * prime and target (bytes); turning it on drops what the host ring holds,
 * so the line-in does not wait behind another source's audio. Calling it
 * again while on only changes the delays. */
void zdsp_cap_init(struct zdsp *z, u8 *buf, u32 size);
static inline u32 zdsp_cap_fill(const struct zdsp *z)
{
	return z->cap_head - z->cap_tail;
}
/* Contiguous readable bytes at the tail (then zdsp_cap_consume). */
u32 zdsp_cap_rspan(const struct zdsp *z, u8 **ptr);
void zdsp_cap_consume(struct zdsp *z, u32 n);
void zdsp_cap_flush(struct zdsp *z);
void zdsp_monitor(struct zdsp *z, int on, u32 prime, u32 target);

/* Band EQ. zdsp_eq_patch_ok: the firmware has the stock words the patch
 * relies on and nothing of its own in the EQ region. zdsp_set_eq stores the
 * bands and, if the patch is installed, writes them to the DSP. */
int zdsp_fw_word(const struct zdsp_fw *fw, u16 addr, u16 *val);
int zdsp_eq_patch_ok(const struct zdsp_fw *fw);
void zdsp_set_eq(struct zdsp *z, const u8 on[ZDSP_EQ_BANDS],
		 const s16 coef[ZDSP_EQ_BANDS][ZDSP_EQ_COEFS]);
/* Stages active in the DSP's table (0 when the patch is not installed). */
int zdsp_eq_stages(const struct zdsp *z);

/* Valve warmth. All zero = off. Values are clamped; setting the same values
 * again keeps the filter state, so it makes no click. */
void zdsp_set_warm(struct zdsp *z, s32 k2, s32 k3, s32 kl);
s16 zdsp_warm_sample(struct zdsp_warm *w, int ch, s16 in);

/* Volume/tone: fill cmds (max 3) with the mailbox commands to send, in
 * order, exactly as stock's ioctl 22 / ioctl 15. Returns the count. */
int zdsp_set_volume(struct zdsp *z, s32 vol, s32 loudness, struct zdsp_cmd *cmds);
int zdsp_set_tone(struct zdsp *z, int treble, s32 value, struct zdsp_cmd *cmds);

#endif
