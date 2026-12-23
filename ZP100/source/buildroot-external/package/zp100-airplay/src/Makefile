# Host RTSP test: make HOST=1 zp100-airplay-rtsp-test
# Daemon: make zp100-airplay   (needs mbedTLS)

ifeq ($(HOST),1)
override CC := gcc
else
CC ?= gcc
endif

CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=
MBEDTLS_CFLAGS ?=
MBEDTLS_LIBS ?= -lmbedtls -lmbedx509 -lmbedcrypto
CAST_SRC ?= ../../zp100-cast/src

.PHONY: all clean

all: zp100-airplay-rtsp-test zp100-airplay

zp100-airplay-rtsp-test: test_airplay_rtsp.c airplay_rtsp.c airplay_rtsp.h
	$(CC) $(CFLAGS) -o $@ test_airplay_rtsp.c airplay_rtsp.c $(LDFLAGS)

zp100-airplay: zp100-airplay.c airplay_rtsp.c airplay_rtsp.h alac.c alac.h \
		$(CAST_SRC)/priority.c $(CAST_SRC)/priority.h $(CAST_SRC)/pcm_out.h
	$(CC) $(CFLAGS) $(MBEDTLS_CFLAGS) -I$(CAST_SRC) -o $@ \
		zp100-airplay.c airplay_rtsp.c alac.c $(CAST_SRC)/priority.c \
		$(LDFLAGS) $(MBEDTLS_LIBS)

clean:
	rm -f zp100-airplay-rtsp-test zp100-airplay
