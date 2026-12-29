/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * /dev/dsp_dev ABI for the ZP100 DSP driver (zp100_dsp.ko).
 *
 * write(): interleaved stereo signed 16-bit little-endian PCM, any even
 * length. It blocks while the host ring is full (O_NONBLOCK: EAGAIN). The
 * DSP plays at the codec rate (44.1 kHz on stock firmware; not yet bench
 * verified), so senders resample to that.
 *
 * ioctl numbers follow the stock audiodev.o ioctl numbers where they match.
 */
#ifndef ZP100_DSP_UAPI_H
#define ZP100_DSP_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define ZP100_DSP_DEV		"/dev/dsp_dev"
#define ZP100_DSP_RATE		44100

struct zp100_dsp_volume {
	int32_t vol;		/* stock units: -12 = 0 dB, 0.5 dB steps, 180 = silent */
	int32_t loudness;	/* 2nd volume argument: 1, or 2 = loudness on. Never 0: that turns tone off */
};

struct zp100_dsp_tone {
	int32_t which;		/* 0 = bass, 1 = treble */
	int32_t value;		/* -10..10 */
};

struct zp100_dsp_cmd {
	int32_t cmd;		/* DSP mailbox command */
	int32_t arg[4];
	int32_t result;		/* word 0x405 after completion */
};

/*
 * Band EQ (our addition to the stock DSP program, see zp100_dsp_eq.s): up to
 * five biquads run on left and right after the stock bass/treble/loudness.
 * Coefficients are Q14 (16384 = 1.0) for y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2,
 * given as {b0, b1, b2, -a1, -a2}. Bit n of mask turns band n on. The driver
 * keeps them across a DSP reboot. EOPNOTSUPP: the running DSP program has no
 * EQ (the firmware does not match, or the module has eq=0).
 * SET_EQ10 is the same with ten biquads; SET_EQ sets the first five and turns
 * the others off. Drivers before 2026-12-24 have only SET_EQ (ENOTTY).
 */
#define ZP100_DSP_EQ_BANDS	5

struct zp100_dsp_eq {
	int32_t mask;
	int16_t coef[ZP100_DSP_EQ_BANDS][5];
};

#define ZP100_DSP_EQ10_BANDS	10

struct zp100_dsp_eq10 {
	int32_t mask;
	int16_t coef[ZP100_DSP_EQ10_BANDS][5];
};

/*
 * Valve warmth: harmonics added to everything that is played, before the DSP
 * and its volume (see struct zdsp_warm in zp100_dsp_core.h). Q12 factors of
 * the squared, cubed and low-frequency cubed signal; 0..255, 0..511, 0..511.
 * All 0 = off. Drivers without it: ENOTTY.
 */
struct zp100_dsp_warm {
	int32_t k2, k3, kl;
};

#define ZP100_DSP_IOC		'Z'
#define ZP100_DSP_FLUSH		_IO(ZP100_DSP_IOC, 2)	/* drop queued PCM */
#define ZP100_DSP_DRAIN		_IO(ZP100_DSP_IOC, 3)	/* wait until played */
#define ZP100_DSP_GET_DELAY	_IOR(ZP100_DSP_IOC, 11, int32_t)	/* queued bytes */
/* Line-in capture: CAPTURE 1 on a file starts it (read() then returns
 * 44.1 kHz stereo s16 as it is captured), 0 or closing the file stops it.
 * GET_CAPTURED: bytes captured and not read yet. */
#define ZP100_DSP_GET_CAPTURED	_IOR(ZP100_DSP_IOC, 12, int32_t)
#define ZP100_DSP_CAPTURE	_IOW(ZP100_DSP_IOC, 13, int32_t)
#define ZP100_DSP_SET_TONE	_IOW(ZP100_DSP_IOC, 15, struct zp100_dsp_tone)
#define ZP100_DSP_GET_VOLUME	_IOR(ZP100_DSP_IOC, 21, int32_t)
#define ZP100_DSP_SET_VOLUME	_IOW(ZP100_DSP_IOC, 22, struct zp100_dsp_volume)
#define ZP100_DSP_SET_EQ	_IOW(ZP100_DSP_IOC, 70, struct zp100_dsp_eq)
#define ZP100_DSP_SET_EQ10	_IOW(ZP100_DSP_IOC, 71, struct zp100_dsp_eq10)
#define ZP100_DSP_SET_WARM	_IOW(ZP100_DSP_IOC, 72, struct zp100_dsp_warm)
#define ZP100_DSP_RAW_CMD	_IOWR(ZP100_DSP_IOC, 64, struct zp100_dsp_cmd)	/* CAP_SYS_ADMIN */

#endif
