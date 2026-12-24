/* Host test for pcm_out.h: make HOST=1 zp100-pcm-out-test */
#include <math.h>
#include <stdlib.h>
#include "pcm_out.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Interleaved LE PCM sine, amplitude amp (fraction of full scale). */
static uint8_t *make_sine(uint32_t rate, unsigned ch, unsigned bits, double hz, double amp,
			  size_t frames, size_t *bytes)
{
	unsigned bps = bits / 8;
	uint8_t *p = malloc(frames * ch * bps);
	size_t i;
	unsigned c;

	for (i = 0; i < frames; i++) {
		double s = amp * sin(2 * M_PI * hz * (double)i / rate);

		for (c = 0; c < ch; c++) {
			uint8_t *q = p + (i * ch + c) * bps;
			int32_t v = (int32_t)lrint(s * (bits == 8 ? 127 : bits == 24 ? 8388607 : 32767));

			if (bits == 8) q[0] = (uint8_t)(v + 128);
			else if (bits == 16) { q[0] = v & 0xff; q[1] = (v >> 8) & 0xff; }
			else { q[0] = v & 0xff; q[1] = (v >> 8) & 0xff; q[2] = (v >> 16) & 0xff; }
		}
	}
	*bytes = frames * ch * bps;
	return p;
}

/* Convert in random-sized pieces with a small output cap. */
static size_t run(const uint8_t *in, size_t bytes, uint32_t rate, unsigned ch, unsigned bits,
		  int16_t *out, size_t cap, unsigned seed, size_t ocap)
{
	struct pcm_out o;
	size_t off = 0, n = 0;

	pcm_out_init(&o);
	while (off < bytes && n < cap) {
		size_t piece, used;

		seed = seed * 1103515245u + 12345u;
		piece = seed ? (1 + (seed >> 8) % 700) * (ch * bits / 8) : bytes;
		if (piece > bytes - off) piece = bytes - off;
		for (;;) {
			size_t got = pcm_out_convert(&o, in + off, piece, rate, ch, bits, out + 2 * n,
						     cap - n < ocap ? cap - n : ocap, &used);
			n += got;
			off += used;
			piece -= used;
			if (piece == 0 || (got == 0 && used == 0)) break;
		}
	}
	return n;
}

/* Level of hz in channel c of o[skip..skip+len), Hann window, dB re full scale. */
static double tone_db(const int16_t *o, size_t skip, size_t len, int c, double hz)
{
	double w = 2 * M_PI * hz / 44100.0, re = 0, im = 0, wsum = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		double win = 0.5 - 0.5 * cos(2 * M_PI * (double)i / (double)len);
		double v = o[2 * (skip + i) + c] / 32768.0 * win;

		re += v * cos(w * (double)i);
		im -= v * sin(w * (double)i);
		wsum += win;
	}
	return 20 * log10(2 * sqrt(re * re + im * im) / wsum + 1e-12);
}

/* Convert one tone and return its output level and the level at "alias". */
static void tone_through(uint32_t rate, unsigned bits, double hz, double alias, double *lvl, double *al)
{
	static int16_t o[2 * 60000];
	size_t bytes, n;
	uint8_t *in = make_sine(rate, 2, bits, hz, 0.5, (size_t)rate, &bytes);

	n = run(in, bytes, rate, 2, bits, o, 60000, 11, 2000);
	free(in);
	*lvl = n > 20000 ? tone_db(o, 4000, 16384, 0, hz) : -999;
	*al = n > 20000 ? tone_db(o, 4000, 16384, 1, alias) : 999;
}

static void measure(const int16_t *o, size_t n, int c, double *hz, int *peak)
{
	size_t i, zc = 0, first = 0, last = 0;

	*peak = 0;
	for (i = 1000; i < n - 1000; i++) {
		int a = o[2 * i + c], b = o[2 * (i + 1) + c];

		if (abs(a) > *peak) *peak = abs(a);
		if (a < 0 && b >= 0) { if (!zc) first = i; last = i; zc++; }
	}
	*hz = zc > 1 ? (double)(zc - 1) * 44100.0 / (double)(last - first) : 0;
}

int main(void)
{
	static int16_t out[2 * 400000], out2[2 * 400000];
	size_t bytes, n, n2;
	uint8_t *in;
	double hz;
	int peak;
	char s[64];

	/* 44.1k s16 stereo: exact passthrough. */
	in = make_sine(44100, 2, 16, 1000, 0.5, 44100, &bytes);
	n = run(in, bytes, 44100, 2, 16, out, 400000, 7, 333);
	CHECK(n == 44100 && memcmp(out, in, bytes) == 0, "44.1k passthrough n=%zu", n);
	free(in);

	/* 48k s16 stereo, 1 kHz, 2 s: rate, pitch, level, chunking independence. */
	in = make_sine(48000, 2, 16, 1000, 0.5, 96000, &bytes);
	n = run(in, bytes, 48000, 2, 16, out, 400000, 0, 400000);
	n2 = run(in, bytes, 48000, 2, 16, out2, 400000, 99, 7);
	CHECK(n > 88150 && n <= 88200, "48k frames %zu", n);	/* filter delay ~33 frames */
	CHECK(n == n2 && memcmp(out, out2, n * 4) == 0, "chunked result differs (%zu/%zu)", n, n2);
	measure(out, n, 1, &hz, &peak);
	CHECK(fabs(hz - 1000) < 1.0 && peak > 16200 && peak < 16500, "48k: %.2f Hz peak %d", hz, peak);
	free(in);

	/* 22.05k 8-bit mono: upsample, duplicate to both channels. */
	in = make_sine(22050, 1, 8, 440, 0.8, 22050, &bytes);
	n = run(in, bytes, 22050, 1, 8, out, 400000, 3, 500);
	CHECK(n >= 44020 && n <= 44100, "22k frames %zu", n);	/* filter delay ~66 frames */
	measure(out, n, 0, &hz, &peak);
	CHECK(fabs(hz - 440) < 1.0 && peak > 25500 && peak < 26600, "22k: %.2f Hz peak %d", hz, peak);
	for (size_t i = 0; i < n; i++)
		if (out[2 * i] != out[2 * i + 1]) { CHECK(0, "mono not duplicated at %zu", i); break; }
	free(in);

	/* 96k 24-bit stereo: downsample by >2. */
	in = make_sine(96000, 2, 24, 3000, 0.25, 96000, &bytes);
	n = run(in, bytes, 96000, 2, 24, out, 400000, 5, 900);
	CHECK(n >= 44060 && n <= 44100, "96k frames %zu", n);	/* filter delay ~33 frames */
	measure(out, n, 0, &hz, &peak);
	CHECK(fabs(hz - 3000) < 2.0 && peak > 8000 && peak < 8400, "96k: %.2f Hz peak %d", hz, peak);
	free(in);

	/* Quality: flat to 20 kHz, nothing folded back. -6.02 dB = the 0.5 amplitude.
	 * The old 4-point interpolator had a 15 kHz tone's alias at 11.1 kHz only
	 * 18 dB down and lost 3.3 dB at 20 kHz. */
	{
		static const struct { uint32_t rate; unsigned bits; double hz, alias, maxal; } q[] = {
			{ 48000, 16, 1000, 2900, -90 },
			{ 48000, 16, 10000, 6100, -85 },
			{ 48000, 16, 15000, 11100, -85 },
			{ 48000, 16, 20000, 16100, -85 },
			{ 96000, 24, 20000, 12200, -85 },
			{ 32000, 16, 14000, 18000, -85 },	/* image at 32k-14k */
			{ 88200, 24, 15000, 14100, -85 },
		};
		unsigned k;

		for (k = 0; k < sizeof q / sizeof q[0]; k++) {
			double lvl, al;

			tone_through(q[k].rate, q[k].bits, q[k].hz, q[k].alias, &lvl, &al);
			CHECK(fabs(lvl + 6.02) < 0.15, "%u Hz in, %.0f Hz tone at %.2f dB", q[k].rate, q[k].hz, lvl);
			CHECK(al - lvl < q[k].maxal, "%u Hz in, %.0f Hz: %.0f Hz at %.1f dBc", q[k].rate, q[k].hz,
			      q[k].alias, al - lvl);
		}
		/* Above the output Nyquist: removed, not folded back. */
		{
			double lvl, al;

			tone_through(96000, 24, 30000, 14100, &lvl, &al);
			CHECK(al < -85, "96k 30 kHz folded to 14.1 kHz at %.1f dB", al);
			tone_through(48000, 16, 25000, 19100, &lvl, &al);
			CHECK(al < -70, "48k 25 kHz folded to 19.1 kHz at %.1f dB", al);
		}
	}

	/* Write path through a character device (/dev/null takes everything). */
	{
		struct pcm_out o;

		in = make_sine(48000, 2, 16, 1000, 0.5, 4801, &bytes);
		CHECK(pcm_out_open(&o, "/dev/null", 1) == 0 && o.convert && !pcm_out_paced(&o), "open chardev");
		CHECK(pcm_out_write(&o, in, bytes + 3, 48000, 2, 16) == 0, "write");
		CHECK(o.frames_out >= 4370 && o.frames_out <= 4411, "frames_out %llu",
		      (unsigned long long)o.frames_out);
		pcm_out_flush(&o);
		pcm_out_close(&o);
		{
			struct pcm_out a, b;
			uint8_t *w = make_sine(48000, 2, 24, 1000, 0.5, 9600, &bytes);
			size_t off = 0, k = 1;

			pcm_out_open(&a, "/dev/null", 1);
			pcm_out_open(&b, "/dev/null", 1);
			pcm_out_write(&a, w, bytes, 48000, 2, 24);
			while (off < bytes) {
				size_t piece = k % 11 + 1;

				if (piece > bytes - off) piece = bytes - off;
				pcm_out_write(&b, w + off, piece, 48000, 2, 24);
				off += piece;
				k = k * 7 + 3;
			}
			CHECK(a.frames_out == b.frames_out && a.ncarry == 0 && b.ncarry == 0 &&
			      a.phase == b.phase && a.rel == b.rel, "24-bit carry: %llu vs %llu",
			      (unsigned long long)a.frames_out, (unsigned long long)b.frames_out);
			pcm_out_close(&a);
			pcm_out_close(&b);
			free(w);
		}
		CHECK(pcm_out_open(&o, "null", 0) == 0 && !pcm_out_is_open(&o) &&
		      pcm_out_write(&o, in, bytes, 48000, 2, 16) == 0, "null sink");
		free(in);
	}

	/* "auto" resolution. */
	snprintf(s, sizeof s, "auto");
	CHECK(pcm_out_resolve(s, sizeof s) == (access(PCM_OUT_DSP_DEV, W_OK) != 0), "auto -> %s", s);
	snprintf(s, sizeof s, "/tmp/x.pcm");
	CHECK(pcm_out_resolve(s, sizeof s) == 0 && strcmp(s, "/tmp/x.pcm") == 0, "path kept");

	if (fails) { printf("%d failed\n", fails); return 1; }
	printf("ALL_PCM_OUT_TESTS_PASSED\n");
	return 0;
}
