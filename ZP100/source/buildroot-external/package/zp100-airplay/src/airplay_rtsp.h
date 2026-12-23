#ifndef AIRPLAY_RTSP_H
#define AIRPLAY_RTSP_H

#include <stddef.h>

#define AIRPLAY_RTSP_METHOD_MAX 16
#define AIRPLAY_RTSP_CHALLENGE_MAX 128
#define AIRPLAY_RTSP_TRANSPORT_MAX 256
#define AIRPLAY_RTSP_SESSION_MAX 64
#define AIRPLAY_RTSP_URI_MAX 256

struct airplay_rtsp {
	char method[AIRPLAY_RTSP_METHOD_MAX];
	char uri[AIRPLAY_RTSP_URI_MAX];
	int cseq;
	int has_apple_challenge;
	char apple_challenge[AIRPLAY_RTSP_CHALLENGE_MAX];
	char transport[AIRPLAY_RTSP_TRANSPORT_MAX];
	char session[AIRPLAY_RTSP_SESSION_MAX];
	int content_length;
	size_t header_len;
};

int airplay_rtsp_parse(const char *buf, size_t n, struct airplay_rtsp *out);

#endif
