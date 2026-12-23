CC ?= gcc
CFLAGS ?= -Wall -Wextra -Werror -Os
LDFLAGS ?=

TARGET = zp100d
SRCS = zp100d.c
OBJS = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean
