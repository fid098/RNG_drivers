# SPDX-License-Identifier: GPL-2.0
# Build the drivers out of tree:
#   make KDIR=/path/to/configured/linux-6.6          # modules
#   make KDIR=... check                               # + sparse, W=1
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

check:
	$(MAKE) -C $(KDIR) M=$(CURDIR) W=1 C=2 CHECK=sparse modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all check clean
