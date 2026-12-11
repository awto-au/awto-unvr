# irqwatch: saved-LR guard + HW watchpoint on the IRQ entry path (#414). Debug kernel only.
#
# Usage:
#   make KDIR=/path/to/kernel/build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
#   insmod irqwatch.ko [funcs=irq_enter_rcu,irq_exit_rcu] [watch=0] [repair=0]; cat /sys/kernel/debug/irqwatch

KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m := irqwatch.o
KASAN_SANITIZE_irqwatch.o := n
UBSAN_SANITIZE_irqwatch.o := n

.PHONY: all clean

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
