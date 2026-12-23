CC ?= gcc
CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=

TARGET = zp100-ota
SRCS = zp100-ota.c sha256.c
OBJS = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c sha256.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean
