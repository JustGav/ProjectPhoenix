# Kernel module: built by Buildroot's kernel-module infrastructure (Kbuild).
# Host test:    make test   (runs the protocol core against a simulated DSP)
KDIR ?= /lib/modules/$(shell uname -r)/build
HOSTCC ?= gcc

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

test: test/test_core
	./test/test_core $(FW)

test/test_core: test/test_core.c zp100_dsp_core.c zp100_dsp_core.h zp100_dsp_eq_code.h
	$(HOSTCC) -O1 -g -Wall -Wextra -Werror -I. -o $@ test/test_core.c zp100_dsp_core.c -lm

clean:
	rm -f test/test_core *.o *.ko *.mod *.mod.c .*.cmd modules.order Module.symvers
