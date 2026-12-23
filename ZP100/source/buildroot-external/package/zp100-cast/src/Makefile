# Host tests: make HOST=1 zp100-priority
# Host codec test: make HOST=1 zp100-cast-msg-test
# Host session-slot test: make HOST=1 zp100-cast-slots-test
# Host sink/resampler test: make HOST=1 zp100-pcm-out-test
# Daemon: make zp100-cast   (needs mbedTLS)
# HTTPS fetch for app updates: make pp-fetch   (needs mbedTLS)

ifeq ($(HOST),1)
override CC := gcc
else
CC ?= gcc
endif

CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=
MBEDTLS_CFLAGS ?=
MBEDTLS_LIBS ?= -lmbedtls -lmbedx509 -lmbedcrypto

.PHONY: all clean

all: zp100-priority zp100-cast pp-fetch

pp-fetch: pp-fetch.c
	$(CC) $(CFLAGS) $(MBEDTLS_CFLAGS) -o $@ pp-fetch.c $(LDFLAGS) $(MBEDTLS_LIBS)

zp100-priority: priority.c priority.h
	$(CC) $(CFLAGS) -DZP100_PRIORITY_MAIN -o $@ priority.c $(LDFLAGS)

zp100-pcm-out-test: test_pcm_out.c pcm_out.h
	$(CC) $(CFLAGS) -o $@ test_pcm_out.c $(LDFLAGS) -lm

zp100-cast-slots-test: test_cast_slots.c cast_slots.h
	$(CC) $(CFLAGS) -o $@ test_cast_slots.c $(LDFLAGS)

zp100-cast-msg-test: test_cast_msg.c cast_msg.c cast_msg.h
	$(CC) $(CFLAGS) -o $@ test_cast_msg.c cast_msg.c $(LDFLAGS)

zp100-cast: zp100-cast.c cast_msg.c cast_msg.h cast_slots.h priority.c priority.h pcm_out.h
	$(CC) $(CFLAGS) $(MBEDTLS_CFLAGS) -o $@ zp100-cast.c cast_msg.c priority.c \
		$(LDFLAGS) $(MBEDTLS_LIBS)

clean:
	rm -f zp100-priority zp100-cast-msg-test zp100-cast-slots-test zp100-pcm-out-test zp100-cast pp-fetch
