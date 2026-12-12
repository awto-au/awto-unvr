# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
# Usage: make -C <kbuild-dir> M=$PWD modules   (scripts/al-ssm-bigtest.py --build)
obj-m := al_ssm_bigtest.o

.PHONY: all clean
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
