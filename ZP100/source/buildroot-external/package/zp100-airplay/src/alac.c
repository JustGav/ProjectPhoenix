#include "alac.h"

#include <stdio.h>
#include <string.h>

#define ALAC_MAX_FRAME 4096
#define ALAC_MAX_CHANNELS 2
#define ALAC_QBSHIFT 9
#define ALAC_MAX_PREFIX 9

struct bitreader {
	const uint8_t *p;
	size_t n;
	size_t bit;
	int err;
};

static int br_left(const struct bitreader *b)
{
	size_t total = b->n * 8u;

	if (b->err || b->bit >= total)
		return 0;
	return (int)(total - b->bit);
}

static uint32_t br_read(struct bitreader *b, int nbits)
{
	uint32_t v = 0;
	int i;

	if (nbits <= 0)
		return 0;
	if (b->err || br_left(b) < nbits) {
		b->err = 1;
		return 0;
	}
	for (i = 0; i < nbits; i++) {
		size_t byte = b->bit / 8u;
		int shift = 7 - (int)(b->bit % 8u);

		v <<= 1;
		v |= (uint32_t)((b->p[byte] >> shift) & 1);
		b->bit++;
	}
	return v;
}

static int32_t br_read_signed(struct bitreader *b, int nbits)
{
	uint32_t v = br_read(b, nbits);
	uint32_t sign;

	if (nbits <= 0 || nbits >= 32)
		return (int32_t)v;
	sign = 1u << (nbits - 1);
	if (v & sign)
		v |= ~((1u << nbits) - 1u);
	return (int32_t)v;
}

static int32_t sign_extend(int32_t v, int bits)
{
	int shift;

	if (bits <= 0 || bits >= 32)
		return v;
	shift = 32 - bits;
	return (v << shift) >> shift;
}

static int lead32(uint32_t m)
{
	int j;
	uint32_t c = 1u << 31;

	for (j = 0; j < 32; j++) {
		if ((c & m) != 0)
			break;
		c >>= 1;
	}
	return j;
}

static int lg3a(int x)
{
	return 31 - lead32((uint32_t)(x + 3));
}

void alac_default_params(struct alac_params *p)
{
	memset(p, 0, sizeof *p);
	p->frame_length = 352;
	p->bit_depth = 16;
	p->pb = 40;
	p->mb = 10;
	p->kb = 14;
	p->channels = 2;
	p->max_run = 255;
	p->sample_rate = 44100;
}

int alac_parse_fmtp(const char *fmtp, struct alac_params *p)
{
	unsigned frame_length, compat, bit_depth, pb, mb, kb, channels, max_run;
	unsigned max_frame_bytes, avg_bit_rate, sample_rate;
	int n;

	if (fmtp == NULL || p == NULL)
		return -1;
	alac_default_params(p);
	n = sscanf(fmtp, "%u %u %u %u %u %u %u %u %u %u %u",
		   &frame_length, &compat, &bit_depth, &pb, &mb, &kb, &channels,
		   &max_run, &max_frame_bytes, &avg_bit_rate, &sample_rate);
	if (n < 7)
		return -1;
	if (frame_length == 0 || frame_length > ALAC_MAX_FRAME)
		return -1;
	if (channels == 0 || channels > ALAC_MAX_CHANNELS)
		return -1;
	if (bit_depth != 16 && bit_depth != 20 && bit_depth != 24 &&
	    bit_depth != 32)
		return -1;
	p->frame_length = frame_length;
	p->compatible_version = (uint8_t)compat;
	p->bit_depth = (uint8_t)bit_depth;
	p->pb = (uint8_t)pb;
	p->mb = (uint8_t)mb;
	p->kb = (uint8_t)kb;
	p->channels = (uint8_t)channels;
	if (n >= 8)
		p->max_run = (uint16_t)max_run;
	if (n >= 9)
		p->max_frame_bytes = max_frame_bytes;
	if (n >= 10)
		p->avg_bit_rate = avg_bit_rate;
	if (n >= 11 && sample_rate > 0)
		p->sample_rate = sample_rate;
	return 0;
}

static int rice_prefix(struct bitreader *b, int *ones_out)
{
	int ones = 0;

	/* ALAC Rice prefix is a run of 1 bits, terminated by 0. Nine 1s escape. */
	while (ones < ALAC_MAX_PREFIX) {
		uint32_t bit;

		if (br_left(b) < 1) {
			b->err = 1;
			return -1;
		}
		bit = br_read(b, 1);
		if (bit == 0)
			break;
		ones++;
	}
	*ones_out = ones;
	return 0;
}

static int32_t dyn_get_32bit(struct bitreader *b, int m, int k, int maxbits)
{
	int ones = 0;
	uint32_t v;
	int32_t result;

	if (rice_prefix(b, &ones) != 0)
		return 0;
	if (ones >= ALAC_MAX_PREFIX) {
		if (maxbits <= 0 || br_left(b) < maxbits) {
			b->err = 1;
			return 0;
		}
		return (int32_t)br_read(b, maxbits);
	}
	result = ones;
	if (k != 1) {
		if (k < 1 || br_left(b) < k - 1) {
			b->err = 1;
			return 0;
		}
		if (br_left(b) >= k) {
			v = br_read(b, k);
			result *= m;
			if (v >= 2)
				result += (int32_t)(v - 1u);
			else
				b->bit--;
		} else {
			v = br_read(b, k - 1);
			if (v != 0) {
				b->err = 1;
				return 0;
			}
			result *= m;
		}
	}
	return result;
}

static int32_t dyn_get(struct bitreader *b, int m, int k)
{
	int ones = 0;
	uint32_t v;
	int32_t result;

	if (rice_prefix(b, &ones) != 0)
		return 0;
	if (ones >= ALAC_MAX_PREFIX) {
		if (br_left(b) < 16) {
			b->err = 1;
			return 0;
		}
		return (int32_t)br_read(b, 16);
	}
	if (k <= 0) {
		b->err = 1;
		return 0;
	}
	if (br_left(b) < k - 1) {
		b->err = 1;
		return 0;
	}
	if (br_left(b) >= k) {
		v = br_read(b, k);
		result = ones * m + (int32_t)v - 1;
		if (v < 2) {
			result -= (int32_t)v - 1;
			b->bit--;
		}
	} else {
		v = br_read(b, k - 1);
		if (v != 0) {
			b->err = 1;
			return 0;
		}
		result = ones * m;
	}
	return result;
}

static int dyn_decomp(struct bitreader *b, int32_t *out, int n, int max_size,
		      int mb0, int pb, int kb)
{
	int c = 0;
	uint32_t mb = (uint32_t)mb0;
	int zmode = 0;

	while (c < n) {
		int k;
		int m;
		int32_t nval;
		uint32_t ndecode;
		int32_t multiplier;
		int32_t del;

		if (br_left(b) <= 0) {
			b->err = 1;
			return -1;
		}
		k = lg3a((int)(mb >> ALAC_QBSHIFT));
		if (k > kb)
			k = kb;
		m = (1 << k) - 1;
		nval = dyn_get_32bit(b, m, k, max_size);
		if (b->err)
			return -1;
		ndecode = (uint32_t)nval + (uint32_t)zmode;
		multiplier = -((int32_t)(ndecode & 1u));
		multiplier |= 1;
		del = (int32_t)(((ndecode + 1u) >> 1) * (uint32_t)multiplier);
		out[c++] = del;

		mb = (uint32_t)pb * ndecode + mb - (((uint32_t)pb * mb) >> ALAC_QBSHIFT);
		if ((uint32_t)nval > 0xffffu)
			mb = 0xffffu;
		zmode = 0;

		if (((mb << 2) < (1u << ALAC_QBSHIFT)) && c < n) {
			int mz;
			int32_t run;
			int j;

			zmode = 1;
			k = lead32(mb) - 24 + (int)((mb + 16u) >> 6);
			if (k < 1)
				k = 1;
			if (k > kb)
				k = kb;
			mz = ((1 << k) - 1);
			run = dyn_get(b, mz, k);
			if (b->err)
				return -1;
			if (run < 0 || c + run > n)
				return -1;
			for (j = 0; j < run; j++)
				out[c++] = 0;
			if (run >= 65535)
				zmode = 0;
			mb = 0;
		}
	}
	return b->err ? -1 : 0;
}

static int32_t sign_of_int(int32_t i)
{
	int32_t negishift = (int32_t)(((uint32_t)(-i)) >> 31);

	return negishift | (i >> 31);
}

static void unpc_block(const int32_t *pc1, int32_t *out, int num, int16_t *coefs,
		       int numactive, int chanbits, int denshift)
{
	int j;
	int k;
	int lim;
	int32_t denhalf;
	int chanshift = 32 - chanbits;

	out[0] = pc1[0];
	if (numactive == 0) {
		if (num > 1 && pc1 != out)
			memcpy(&out[1], &pc1[1], (size_t)(num - 1) * sizeof(int32_t));
		return;
	}
	if (numactive == 31) {
		int32_t prev = out[0];

		for (j = 1; j < num; j++) {
			int32_t del = pc1[j] + prev;

			prev = (del << chanshift) >> chanshift;
			out[j] = prev;
		}
		return;
	}
	if (denshift < 1)
		denshift = 1;
	denhalf = 1 << (denshift - 1);
	for (j = 1; j <= numactive && j < num; j++) {
		int32_t del = pc1[j] + out[j - 1];

		out[j] = (del << chanshift) >> chanshift;
	}
	lim = numactive + 1;
	for (j = lim; j < num; j++) {
		int32_t sum1 = 0;
		int32_t top = out[j - lim];
		const int32_t *pout = out + j - 1;
		int32_t del;
		int32_t del0;
		int32_t sg;

		for (k = 0; k < numactive; k++)
			sum1 += (int32_t)coefs[k] * (pout[-k] - top);
		del = pc1[j];
		del0 = del;
		sg = sign_of_int(del);
		del += top + ((sum1 + denhalf) >> denshift);
		out[j] = (del << chanshift) >> chanshift;
		if (sg > 0) {
			for (k = numactive - 1; k >= 0; k--) {
				int32_t dd = top - pout[-k];
				int32_t sgn = sign_of_int(dd);

				coefs[k] = (int16_t)(coefs[k] - sgn);
				del0 -= (numactive - k) * ((sgn * dd) >> denshift);
				if (del0 <= 0)
					break;
			}
		} else if (sg < 0) {
			for (k = numactive - 1; k >= 0; k--) {
				int32_t dd = top - pout[-k];
				int32_t sgn = sign_of_int(dd);

				coefs[k] = (int16_t)(coefs[k] + sgn);
				del0 -= (numactive - k) * (((-sgn) * dd) >> denshift);
				if (del0 >= 0)
					break;
			}
		}
	}
}

static int16_t clip16(int32_t v)
{
	if (v > 32767)
		return 32767;
	if (v < -32768)
		return -32768;
	return (int16_t)v;
}

int alac_decode(const struct alac_params *p, const uint8_t *in, size_t in_len,
		int16_t *out, size_t out_cap_samples, size_t *out_frames)
{
	struct bitreader b;
	int32_t resid[ALAC_MAX_CHANNELS][ALAC_MAX_FRAME];
	int32_t ch[ALAC_MAX_CHANNELS][ALAC_MAX_FRAME];
	int16_t coef[ALAC_MAX_CHANNELS][32];
	int ncoef[ALAC_MAX_CHANNELS];
	int quant[ALAC_MAX_CHANNELS];
	int mode[ALAC_MAX_CHANNELS];
	int pb_factor[ALAC_MAX_CHANNELS];
	uint32_t frames;
	int uncompressed;
	int hassize;
	int wasted;
	int mix_bits = 0;
	int mix_res = 0;
	int chan_bits;
	int c;
	int i;
	size_t need;
	uint8_t tag;

	if (out_frames)
		*out_frames = 0;
	if (p == NULL || in == NULL || out == NULL || in_len == 0)
		return -1;
	if (p->channels < 1 || p->channels > ALAC_MAX_CHANNELS)
		return -1;

	memset(&b, 0, sizeof b);
	b.p = in;
	b.n = in_len;

	if (br_left(&b) < 24)
		return -1;
	tag = (uint8_t)br_read(&b, 3);
	if (tag != 0 && tag != 1 && tag != 3)
		return -1;
	if ((tag == 1 && p->channels != 2) || (tag != 1 && p->channels != 1))
		return -1;
	(void)br_read(&b, 4);
	if (br_read(&b, 12) != 0)
		return -1;

	hassize = (int)br_read(&b, 1);
	wasted = (int)br_read(&b, 2);
	uncompressed = (int)br_read(&b, 1);
	if (b.err || wasted == 3)
		return -1;
	frames = p->frame_length;
	if (hassize)
		frames = br_read(&b, 32);
	if (b.err || frames == 0 || frames > ALAC_MAX_FRAME)
		return -1;
	need = (size_t)frames * (size_t)p->channels;
	if (need > out_cap_samples)
		return -1;

	if (uncompressed) {
		int bps = p->bit_depth;

		for (i = 0; i < (int)frames; i++) {
			for (c = 0; c < p->channels; c++) {
				int32_t s = br_read_signed(&b, bps);

				if (p->bit_depth != 16)
					s >>= (p->bit_depth - 16);
				ch[c][i] = s;
			}
		}
		if (b.err)
			return -1;
		mix_bits = 0;
		mix_res = 0;
	} else {
		mix_bits = (int)br_read(&b, 8);
		mix_res = (int)(int8_t)br_read(&b, 8);
		chan_bits = p->bit_depth - wasted * 8 + (p->channels == 2 ? 1 : 0);
		if (chan_bits < 1 || chan_bits > 32)
			return -1;
		for (c = 0; c < p->channels; c++) {
			mode[c] = (int)br_read(&b, 4);
			quant[c] = (int)br_read(&b, 4);
			pb_factor[c] = (int)br_read(&b, 3);
			ncoef[c] = (int)br_read(&b, 5);
			if (b.err || ncoef[c] > 32)
				return -1;
			for (i = 0; i < ncoef[c]; i++)
				coef[c][i] = (int16_t)br_read_signed(&b, 16);
		}
		if (b.err)
			return -1;
		if (wasted) {
			int skip = wasted * 8 * (int)frames * p->channels;

			while (skip > 0) {
				int chunk = skip > 16 ? 16 : skip;

				(void)br_read(&b, chunk);
				skip -= chunk;
			}
			if (b.err)
				return -1;
		}
		for (c = 0; c < p->channels; c++) {
			int pb = ((int)p->pb * pb_factor[c]) / 4;

			if (dyn_decomp(&b, resid[c], (int)frames, chan_bits, p->mb,
				       pb, p->kb) != 0)
				return -1;
			if (mode[c] == 15) {
				unpc_block(resid[c], resid[c], (int)frames, NULL, 31,
					   chan_bits, 0);
			}
			unpc_block(resid[c], ch[c], (int)frames, coef[c], ncoef[c],
				   chan_bits, quant[c]);
		}
	}

	for (i = 0; i < (int)frames; i++) {
		int32_t left;
		int32_t right;

		if (p->channels == 2 && mix_res != 0) {
			left = ch[0][i] + ch[1][i] -
			       ((mix_res * ch[1][i]) >> mix_bits);
			right = left - ch[1][i];
		} else if (p->channels == 2) {
			left = ch[0][i];
			right = ch[1][i];
		} else {
			left = ch[0][i];
			right = 0;
		}
		out[i * p->channels] = clip16(sign_extend(left, 16));
		if (p->channels == 2)
			out[i * p->channels + 1] = clip16(sign_extend(right, 16));
	}
	if (out_frames)
		*out_frames = frames;
	return 0;
}
