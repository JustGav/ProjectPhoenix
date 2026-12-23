# Host UPnP test: make HOST=1 zp100-sonos-upnp-test
# Daemon: make zp100-sonos

ifeq ($(HOST),1)
override CC := gcc
else
CC ?= gcc
endif

CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=
CAST_SRC ?= ../../zp100-cast/src

.PHONY: all clean

all: zp100-sonos-upnp-test zp100-sonos

zp100-sonos-upnp-test: sonos_upnp.c sonos_upnp.h
	$(CC) $(CFLAGS) -DZP100_SONOS_UPNP_MAIN -o $@ sonos_upnp.c $(LDFLAGS)

zp100-sonos: zp100-sonos.c sonos_upnp.c sonos_upnp.h $(CAST_SRC)/priority.c $(CAST_SRC)/priority.h $(CAST_SRC)/pcm_out.h
	$(CC) $(CFLAGS) -I$(CAST_SRC) -o $@ zp100-sonos.c sonos_upnp.c $(CAST_SRC)/priority.c $(LDFLAGS)

clean:
	rm -f zp100-sonos-upnp-test zp100-sonos
