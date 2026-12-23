#include "airplay_rtsp.h"

#include <stdio.h>
#include <stdlib.h>

#define AIRPLAY_RTSP_TEST_MAX 65536

int main(void)
{
	char *buf;
	size_t n = 0;
	size_t cap = 4096;
	struct airplay_rtsp req;
	int c;

	buf = malloc(cap);
	if (!buf)
		return 1;
	while ((c = getchar()) != EOF) {
		if (n + 1 >= cap) {
			char *nb;
			if (cap >= AIRPLAY_RTSP_TEST_MAX) {
				free(buf);
				return 1;
			}
			cap *= 2;
			if (cap > AIRPLAY_RTSP_TEST_MAX)
				cap = AIRPLAY_RTSP_TEST_MAX;
			nb = realloc(buf, cap);
			if (!nb) {
				free(buf);
				return 1;
			}
			buf = nb;
		}
		buf[n++] = (char)c;
	}

	if (airplay_rtsp_parse(buf, n, &req) != 0) {
		free(buf);
		return 1;
	}
	printf("method=%s cseq=%d\n", req.method, req.cseq);
	free(buf);
	return 0;
}
