# SPDX-License-Identifier: GPL-2.0
# Top-level Makefile for Virtual BMC Guardian Driver & User-Space Suite

.PHONY: all driver userspace dtbo test clean

all: driver userspace

driver:
	$(MAKE) -C driver

userspace:
	$(MAKE) -C userspace

dtbo:
	dtc -@ -I dts -O dtb -o dts/vbmc-guardian.dtbo dts/vbmc-guardian-overlay.dts

test:
	sudo bash tests/smoke_test.sh

clean:
	$(MAKE) -C driver clean
	$(MAKE) -C userspace clean
	rm -f dts/*.dtbo
