# Annapurna Labs Alpine SerDes PHY provider (out-of-tree, #409)
#   make KDIR=/path/to/kernel/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m := al_serdes_phy.o
al_serdes_phy-y := al_serdes_phy_main.o al_hal_serdes_hssp.o al_serdes.o alpine_serdes.o

ccflags-y += -I$(src)

.PHONY: all clean modules_install

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
