/* SPDX-License-Identifier: MIT */
/*
 * pcm_out.h - shared PCM sink for the ZP100 receivers (Cast, AirPlay, Sonos).
 *
 * A sink is a path from sendspin.conf "sink=": "null", "auto", a file/FIFO,
 * or the zp100_dsp device /dev/dsp_dev.
 *
 *  - "auto" means /dev/dsp_dev when the DSP driver is loaded, else "null".
 *  - A character device (the DSP) takes 44.1 kHz s16le stereo only, so input
 *    of any other rate, width or channel count is converted here. Rates go
 *    through a Kaiser-windowed sinc filter (polyphase, float; the SH7751R
 *    has an FPU): flat to 20 kHz, aliases and images below about -90 dB,
 *    about 0.75 ms of delay. 44.1 kHz input is passed through untouched. The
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
#define PCM_OUT_BUF 640		/* input frames kept; enough for 384 kHz input */
#define PCM_OUT_MAX_RATE 384000u
#define PCM_OUT_KW 32		/* filter half-width, in periods of the lower rate */
#define PCM_OUT_PHASES_MAX 2048	/* odd rates: output instants rounded to 1/2048 frame */

struct pcm_out {
	int fd;
	int convert;		/* 1: device sink, convert to 44.1k s16 stereo */
	uint32_t rate;		/* input rate the resampler state belongs to */
	const float *taps;	/* [nphase][stride] filter, from pcm_out_filter() */
	unsigned int nphase, inc, half, stride, phase;	/* output k sits at input k*inc/nphase */
	unsigned int rel;	/* index in bl/br of the input frame at or before the next output */
	unsigned int nbuf;	/* frames in bl/br */
	float bl[PCM_OUT_BUF + 4], br[PCM_OUT_BUF + 4];	/* recent input, left and right */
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

/*
 * Rate conversion filter. Kaiser-windowed sinc, cut off at half the lower of
 * the two rates (R), half-width PCM_OUT_KW periods of R, beta 9 (about 90 dB
 * stopband): with 44.1 kHz out, flat to 20 kHz, and anything that would fold
 * back below 20 kHz is at least ~90 dB down. Built once per input rate as a
 * polyphase table: output k sits at input position k*inc/nphase, and phase p
 * holds the 2*half weights for the input frames around position p/nphase.
 * No libm (the receivers do not link it): sin and I0 are computed here.
 */
static inline double pcm_out_sinpi(double x)	/* sin(pi x) */
{
	double y, y2, t, sum;
	int k, neg = 0;

	x -= 2.0 * (double)(long)(x / 2.0);
	if (x < 0) x += 2.0;
	if (x >= 1.0) { x -= 1.0; neg = 1; }
	if (x > 0.5) x = 1.0 - x;
	y = 3.14159265358979323846 * x;
	/* Stop before terms get tiny: the SH-4 FPU traps on denormals. */
	if (y < 1e-6)
		return neg ? -y : y;
	y2 = y * y;
	t = sum = y;
	for (k = 1; k < 12; k++) {
		t *= -y2 / ((2.0 * k) * (2.0 * k + 1.0));
		sum += t;
		if (t < 1e-17 && t > -1e-17)
			break;
	}
	return neg ? -sum : sum;
}

static inline double pcm_out_i0(double x)	/* modified Bessel function I0 */
{
	double sum = 1.0, t = 1.0, q = x * x / 4.0;
	int k;

	for (k = 1; k < 60 && t > 1e-12 * sum && t > 1e-200; k++) {
		t *= q / ((double)k * k);
		sum += t;
	}
	return sum;
}

#define PCM_OUT_BETA 9.0

/* x in periods of R; inv_i0b = 1 / I0(PCM_OUT_BETA). */
static inline double pcm_out_kernel(double x, double inv_i0b)
{
	const double w = PCM_OUT_KW;
	double r, s, q, z, prev;
	int i;

	if (x < 0) x = -x;
	if (x >= w) return 0.0;
	r = x / w;
	s = x < 1e-9 ? 1.0 : pcm_out_sinpi(x) / (3.14159265358979323846 * x);
	q = 1.0 - r * r;
	if (q <= 0) return 0.0;
	/* sqrt(q) without libm: Newton, stop once it settles */
	z = 0.5 * (1.0 + q);
	for (i = 0; i < 40; i++) {
		prev = z;
		z = 0.5 * (z + q / z);
		if (prev - z < 1e-12 * z)
			break;
	}
	return s * pcm_out_i0(PCM_OUT_BETA * z) * inv_i0b;
}

static inline unsigned int pcm_out_gcd(unsigned int a, unsigned int b)
{
	while (b) { unsigned int t = a % b; a = b; b = t; }
	return a;
}

/* One table per input rate, cached for the life of the process (the receivers
 * are single-threaded). Returns NULL if the rate is unsupported or out of memory. */
static inline const float *pcm_out_filter(uint32_t rate, unsigned int *nphase,
					   unsigned int *inc, unsigned int *half, unsigned int *stride)
{
	static struct { uint32_t rate; unsigned int nphase, inc, half, stride; float *taps; } cache[4];
	static unsigned int next;
	unsigned int i, g, L, M, H, S, p, j;
	double R, scale, gain, inv_i0b;
	float *t;

	for (i = 0; i < 4; i++)
		if (cache[i].taps && cache[i].rate == rate) {
			*nphase = cache[i].nphase; *inc = cache[i].inc; *half = cache[i].half;
			*stride = cache[i].stride;
			return cache[i].taps;
		}
	if (rate == 0 || rate > PCM_OUT_MAX_RATE)
		return NULL;
	g = pcm_out_gcd(rate, PCM_OUT_RATE);
	L = PCM_OUT_RATE / g;
	M = rate / g;
	if (L > PCM_OUT_PHASES_MAX) {
		/* No small exact ratio: round the output instants to 1/2048 frame. */
		L = PCM_OUT_PHASES_MAX;
		M = (unsigned int)(((uint64_t)rate * L + PCM_OUT_RATE / 2) / PCM_OUT_RATE);
	}
	R = rate < PCM_OUT_RATE ? (double)rate : (double)PCM_OUT_RATE;
	scale = R / (double)rate;	/* input frames -> periods of R */
	gain = scale;
	H = (unsigned int)((double)PCM_OUT_KW / scale) + 1;
	if (2 * H + 2 > PCM_OUT_BUF)
		return NULL;
	S = (2 * H + 3) & ~3u;	/* rows padded with zero weights to a multiple of 4 */
	t = (float *)calloc((size_t)L * S, sizeof(float));
	if (t == NULL)
		return NULL;
	inv_i0b = 1.0 / pcm_out_i0(PCM_OUT_BETA);
	for (p = 0; p < L; p++) {
		/* Input frame j sits at offset (H-1-j) + p/L before the output instant. */
		double sum = 0.0;

		for (j = 0; j < 2 * H; j++) {
			double d = ((double)H - 1.0 - (double)j) + (double)p / (double)L;
			double w = gain * pcm_out_kernel(d * scale, inv_i0b);

			if (w < 1e-20 && w > -1e-20)
				w = 0.0;	/* no denormal floats in the audio path */
			t[p * S + j] = (float)w;
			sum += w;
		}
		/* Unity gain at DC for every phase (no ripple from the table). */
		for (j = 0; j < 2 * H && sum > 0; j++)
			t[p * S + j] = (float)(t[p * S + j] / sum);
	}
	i = next++ % 4;
	free(cache[i].taps);
	cache[i].rate = rate; cache[i].nphase = L; cache[i].inc = M; cache[i].half = H;
	cache[i].stride = S; cache[i].taps = t;
	*nphase = L; *inc = M; *half = H; *stride = S;
	return t;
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
		o->taps = NULL;
		if (rate != PCM_OUT_RATE) {
			o->taps = pcm_out_filter(rate, &o->nphase, &o->inc, &o->half, &o->stride);
			/* Start with half a filter of silence before the first frame. */
			o->phase = 0;
			o->nbuf = o->taps ? o->half - 1 : 0;
			o->rel = o->nbuf;
			memset(o->bl, 0, sizeof(o->bl));
			memset(o->br, 0, sizeof(o->br));
		}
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
	if (o->taps == NULL) {
		*used = bytes;	/* unsupported rate: drop it */
		return 0;
	}
	for (;;) {
		/* Emit every output frame whose filter window is in the buffer:
		 * frames rel-(half-1) .. rel+half. */
		while (o->rel + o->half < o->nbuf) {
			const float *w = o->taps + (size_t)o->phase * o->stride;
			const float *xl = o->bl + (o->rel + 1 - o->half);
			const float *xr = o->br + (o->rel + 1 - o->half);
			float l0 = 0.0f, l1 = 0.0f, r0 = 0.0f, r1 = 0.0f;
			unsigned int j;

			if (n >= cap) {
				*used = i * bpf;
				return n;
			}
			/* Four independent sums so each multiply-add need not wait
			 * for the last; the padding weights are zero. */
			for (j = 0; j < o->stride; j += 4) {
				l0 += w[j] * xl[j];
				r0 += w[j] * xr[j];
				l1 += w[j + 1] * xl[j + 1];
				r1 += w[j + 1] * xr[j + 1];
				l0 += w[j + 2] * xl[j + 2];
				r0 += w[j + 2] * xr[j + 2];
				l1 += w[j + 3] * xl[j + 3];
				r1 += w[j + 3] * xr[j + 3];
			}
			out[2 * n] = pcm_out_clip(l0 + l1);
			out[2 * n + 1] = pcm_out_clip(r0 + r1);
			n++;
			/* No divide (the SH-4 has none): inc/nphase is at most ~9. */
			o->phase += o->inc;
			while (o->phase >= o->nphase) {
				o->phase -= o->nphase;
				o->rel++;
			}
		}
		if (i >= frames)
			break;
		if (o->nbuf == PCM_OUT_BUF) {
			/* Keep only what the next output still needs. */
			unsigned int drop = o->rel + 1 - o->half;

			memmove(o->bl, o->bl + drop, sizeof(o->bl[0]) * (o->nbuf - drop));
			memmove(o->br, o->br + drop, sizeof(o->br[0]) * (o->nbuf - drop));
			o->nbuf -= drop;
			o->rel -= drop;
		}
		{
			const uint8_t *f = in + i * bpf;

			o->bl[o->nbuf] = pcm_out_sample(f, bits);
			o->br[o->nbuf] = channels > 1 ? pcm_out_sample(f + bps, bits) : o->bl[o->nbuf];
			o->nbuf++;
			i++;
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
