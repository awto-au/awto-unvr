# pll_probe: CPU PLL clock test with DRAM/L2 out of the loop (#29). One-shot: insmod prints and fails on purpose.
#
# Usage:
#   make KDIR=/path/to/kernel/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
#   insmod pll_probe.ko mhz=2100 ms=200; dmesg | tail -1

KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m := pll_probe.o

.PHONY: all clean

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
