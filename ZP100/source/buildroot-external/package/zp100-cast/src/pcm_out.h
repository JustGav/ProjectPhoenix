/* SPDX-License-Identifier: MIT */
/*
 * pcm_out.h - shared PCM sink for the ZP100 receivers (Cast, AirPlay, Sonos).
 *
 * A sink is a path from sendspin.conf "sink=": "null", "auto", a file/FIFO,
 * or the zp100_dsp device /dev/dsp_dev.
 *
 *  - "auto" means /dev/dsp_dev when the DSP driver is loaded, else "null".
 *  - A character device (the DSP) takes 44.1 kHz s16le stereo only, so input
 *    of any other rate, width or channel count is converted here (4-point
 *    Hermite resampler, float; the SH7751R has a single-precision FPU). The
 *    device blocks while its buffer is full, so callers must not add their
 *    own real-time pacing on top (pcm_out_paced() tells them).
 *  - Files and FIFOs get the input bytes unchanged, as before.
 *
 * Header-only so the receivers can share it through -I$(CAST_SRC).
 * Converted output is written in host byte order (the SH-4 is little-endian).
 */
#ifndef ZP100_PCM_OUT_H
#define ZP100_PCM_OUT_H

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define PCM_OUT_DSP_DEV "/dev/dsp_dev"
#define PCM_OUT_RATE 44100u
#define PCM_OUT_FLUSH_IOCTL _IO('Z', 2) /* zp100_dsp.h ZP100_DSP_FLUSH */

struct pcm_out {
	int fd;
	int convert;		/* 1: device sink, convert to 44.1k s16 stereo */
	uint32_t rate;		/* input rate the resampler state belongs to */
	float step;		/* input frames per output frame */
	float frac;		/* position between hist[1] and hist[2] */
	float hist[4][2];	/* last four input frames */
	unsigned int primed;	/* input frames seen, up to 4 */
	uint8_t carry[16];	/* partial input frame from the last write */
	unsigned int ncarry;
	uint64_t frames_out;
};

/*
 * The sink is not a setting: every player uses "auto". Tests (and bench
 * debugging) may set ZP100_SINK_FILE to a key=value file whose "sink=" line
 * names a file, FIFO or "null"; it is re-read on every call.
 */
static inline void pcm_out_sink(char *sink, size_t sinksz)
{
	const char *f = getenv("ZP100_SINK_FILE");
	FILE *fp;
	char line[256];

	snprintf(sink, sinksz, "auto");
	if (f == NULL || f[0] == '\0') return;
	snprintf(sink, sinksz, "null");
	fp = fopen(f, "r");
	if (fp == NULL) return;
	while (fgets(line, sizeof line, fp) != NULL) {
		if (strncmp(line, "sink=", 5) == 0) {
			line[strcspn(line, "\r\n")] = '\0';
			if (line[5] != '\0')
				snprintf(sink, sinksz, "%s", line + 5);
		}
	}
	fclose(fp);
}

/* Resolve "auto" in place; returns 1 if the result is the null sink. */
static inline int pcm_out_resolve(char *sink, size_t sinksz)
{
	if (strcmp(sink, "auto") == 0)
		snprintf(sink, sinksz, "%s",
			 access(PCM_OUT_DSP_DEV, W_OK) == 0 ? PCM_OUT_DSP_DEV : "null");
	return strcmp(sink, "null") == 0;
}

static inline void pcm_out_init(struct pcm_out *o)
{
	memset(o, 0, sizeof(*o));
	o->fd = -1;
}

static inline int pcm_out_is_open(const struct pcm_out *o)
{
	return o->fd >= 0;
}

/* Real-time pacing is the caller's job only for file sinks. */
static inline int pcm_out_paced(const struct pcm_out *o)
{
	return o->fd >= 0 && !o->convert;
}

/*
 * Open sink (already resolved). append: keep existing file contents.
 * Returns 0, or -1 with errno. The null sink opens as "nothing to write".
 */
static inline int pcm_out_open(struct pcm_out *o, const char *sink, int append)
{
	struct stat st;
	int flags = O_WRONLY | O_CLOEXEC;

	pcm_out_init(o);
	if (strcmp(sink, "null") == 0)
		return 0;
	if (stat(sink, &st) == 0 && S_ISCHR(st.st_mode)) {
		o->convert = 1;
	} else {
		flags |= O_CREAT | (append ? O_APPEND : O_TRUNC);
	}
	o->fd = open(sink, flags, 0644);
	return o->fd < 0 ? -1 : 0;
}

/* A file sink whose path was removed or replaced since it was opened. */
static inline int pcm_out_stale(const struct pcm_out *o, const char *sink)
{
	struct stat a, b;

	if (o->fd < 0 || o->convert)
		return 0;
	if (stat(sink, &a) != 0 || fstat(o->fd, &b) != 0)
		return 1;
	return a.st_ino != b.st_ino || a.st_dev != b.st_dev;
}

/* Drop audio queued in the device (on yield or stop). */
static inline void pcm_out_flush(struct pcm_out *o)
{
	if (o->fd >= 0 && o->convert)
		(void)ioctl(o->fd, PCM_OUT_FLUSH_IOCTL);
}

static inline void pcm_out_close(struct pcm_out *o)
{
	if (o->fd >= 0)
		close(o->fd);
	o->fd = -1;
}

static inline int pcm_out_write_all(int fd, const void *buf, size_t n)
{
	const uint8_t *p = (const uint8_t *)buf;

	while (n > 0) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

/* One sample of little-endian PCM as float in [-32768, 32767]. */
static inline float pcm_out_sample(const uint8_t *p, unsigned int bits)
{
	switch (bits) {
	case 8:
		return (float)(((int)p[0] - 128) * 256);
	case 24:
		return (float)((int32_t)(((uint32_t)p[0] << 8) | ((uint32_t)p[1] << 16) |
					 ((uint32_t)p[2] << 24)) >> 8) / 256.0f;
	case 32:
		return (float)((int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
					 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)) >> 16);
	default:
		return (float)(int16_t)(p[0] | (p[1] << 8));
	}
}

static inline int16_t pcm_out_clip(float v)
{
	if (v >= 32767.0f)
		return 32767;
	if (v <= -32768.0f)
		return -32768;
	return (int16_t)(v < 0 ? v - 0.5f : v + 0.5f);
}

static inline float pcm_out_hermite(const float *xm1, const float *x0, const float *x1,
				    const float *x2, int c, float t)
{
	float c1 = 0.5f * (x1[c] - xm1[c]);
	float c2 = xm1[c] - 2.5f * x0[c] + 2.0f * x1[c] - 0.5f * x2[c];
	float c3 = 0.5f * (x2[c] - xm1[c]) + 1.5f * (x0[c] - x1[c]);

	return ((c3 * t + c2) * t + c1) * t + x0[c];
}

/*
 * Convert interleaved little-endian PCM to 44.1 kHz s16le stereo.
 * Writes at most cap frames to out and returns the number written; *used is
 * set to the input bytes consumed (always whole frames).
 */
static inline size_t pcm_out_convert(struct pcm_out *o, const uint8_t *in, size_t bytes,
				     uint32_t rate, unsigned int channels, unsigned int bits,
				     int16_t *out, size_t cap, size_t *used)
{
	unsigned int bps = bits / 8u, bpf;
	size_t n = 0, i = 0, frames;

	if (bps == 0 || bps > 4 || channels == 0 || rate == 0) {
		*used = bytes;
		return 0;
	}
	bpf = bps * channels;
	frames = bytes / bpf;
	if (rate != o->rate) {
		o->rate = rate;
		o->step = (float)rate / (float)PCM_OUT_RATE;
		o->frac = 0.0f;
		o->primed = 0;
		memset(o->hist, 0, sizeof(o->hist));
	}
	if (rate == PCM_OUT_RATE) {
		/* Same rate: straight format conversion, no filter delay. */
		for (; i < frames && n < cap; i++, n++) {
			const uint8_t *f = in + i * bpf;
			float l = pcm_out_sample(f, bits);
			float r = channels > 1 ? pcm_out_sample(f + bps, bits) : l;

			out[2 * n] = pcm_out_clip(l);
			out[2 * n + 1] = pcm_out_clip(r);
		}
		*used = i * bpf;
		return n;
	}
	for (;;) {
		/* Emit every output frame that falls between hist[1] and hist[2]. */
		while (o->primed >= 4 && o->frac < 1.0f) {
			if (n >= cap) {
				*used = i * bpf;
				return n;
			}
			out[2 * n] = pcm_out_clip(pcm_out_hermite(o->hist[0], o->hist[1], o->hist[2],
								  o->hist[3], 0, o->frac));
			out[2 * n + 1] = pcm_out_clip(pcm_out_hermite(o->hist[0], o->hist[1], o->hist[2],
								      o->hist[3], 1, o->frac));
			n++;
			o->frac += o->step;
		}
		if (i >= frames)
			break;
		{
			const uint8_t *f = in + i * bpf;

			memmove(o->hist[0], o->hist[1], sizeof(o->hist[0]) * 3);
			o->hist[3][0] = pcm_out_sample(f, bits);
			o->hist[3][1] = channels > 1 ? pcm_out_sample(f + bps, bits) : o->hist[3][0];
			i++;
			if (o->primed < 4)
				o->primed++;
			else
				o->frac -= 1.0f;
		}
	}
	*used = i * bpf;
	return n;
}

/*
 * Write interleaved little-endian PCM in the given format. Returns 0, or -1
 * if the sink failed. A partial trailing frame is kept for the next call.
 */
static inline int pcm_out_write(struct pcm_out *o, const void *buf, size_t bytes,
				uint32_t rate, unsigned int channels, unsigned int bits)
{
	const uint8_t *in = (const uint8_t *)buf;
	int16_t tmp[2 * 1024];
	size_t bpf, rem;

	if (o->fd < 0)
		return 0;
	if (!o->convert)
		return pcm_out_write_all(o->fd, buf, bytes);
	bpf = (bits / 8u) * channels;
	if (bpf == 0 || bpf > sizeof(o->carry))
		return 0;
	if (o->ncarry >= bpf)
		o->ncarry = 0;	/* format changed under us */
	if (o->ncarry > 0) {
		size_t need = bpf - o->ncarry, used = 0;
		size_t n;

		if (bytes < need) {
			memcpy(o->carry + o->ncarry, in, bytes);
			o->ncarry += (unsigned int)bytes;
			return 0;
		}
		memcpy(o->carry + o->ncarry, in, need);
		in += need;
		bytes -= need;
		o->ncarry = 0;
		n = pcm_out_convert(o, o->carry, bpf, rate, channels, bits, tmp, 1024, &used);
		if (n > 0 && pcm_out_write_all(o->fd, tmp, n * 4) != 0)
			return -1;
		o->frames_out += n;
	}
	rem = bytes % bpf;
	bytes -= rem;
	memcpy(o->carry, in + bytes, rem);
	o->ncarry = (unsigned int)rem;
	while (bytes > 0) {
		size_t used = 0;
		size_t n = pcm_out_convert(o, in, bytes, rate, channels, bits, tmp, 1024, &used);

		if (n > 0 && pcm_out_write_all(o->fd, tmp, n * 4) != 0)
			return -1;
		o->frames_out += n;
		if (used == 0 && n == 0)
			break;	/* less than one frame left */
		in += used;
		bytes -= used;
	}
	return 0;
}

#endif /* ZP100_PCM_OUT_H */
