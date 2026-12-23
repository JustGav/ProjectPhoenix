#ifndef ZP100_ALAC_H
#define ZP100_ALAC_H

#include <stddef.h>
#include <stdint.h>

struct alac_params {
	uint32_t frame_length;
	uint8_t compatible_version;
	uint8_t bit_depth;
	uint8_t pb;
	uint8_t mb;
	uint8_t kb;
	uint8_t channels;
	uint16_t max_run;
	uint32_t max_frame_bytes;
	uint32_t avg_bit_rate;
	uint32_t sample_rate;
};

void alac_default_params(struct alac_params *p);
int alac_parse_fmtp(const char *fmtp, struct alac_params *p);
int alac_decode(const struct alac_params *p, const uint8_t *in, size_t in_len,
		int16_t *out, size_t out_cap_samples, size_t *out_frames);

#endif
