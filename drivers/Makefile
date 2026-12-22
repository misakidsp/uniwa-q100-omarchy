# SPDX-License-Identifier: GPL-2.0
ifneq ($(KERNELRELEASE),)
obj-m += display/
obj-m += touchscreen/
obj-m += audio/
obj-m += power/
obj-m += sensors/
obj-m += nfc/
else
KDIR ?= /lib/modules/$(shell uname -r)/build
KBUILD_MODPOST_WARN ?= $(if $(wildcard $(KDIR)/Module.symvers),0,1)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) KBUILD_MODPOST_WARN=$(KBUILD_MODPOST_WARN) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
endif
