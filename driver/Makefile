# SPDX-License-Identifier: GPL-2.0
# Out-of-tree Kbuild Makefile for vbmc_guardian.ko

obj-m += vbmc_guardian.o

DRIVER_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
ccflags-y += -I$(DRIVER_DIR)/../include/uapi -Wall -Werror

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

.PHONY: all clean modules_install

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
