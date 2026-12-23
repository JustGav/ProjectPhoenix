CC ?= gcc
CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=
STAGE0_INCLUDE ?= ../../../../../firmware/zp100-stage0/include

TARGET = zp100-install
SRCS = zp100-install.c sha256.c
OBJS = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

zp100-install.o: $(STAGE0_INCLUDE)/stage0_abi.h

%.o: %.c sha256.h
	$(CC) -I$(STAGE0_INCLUDE) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean
