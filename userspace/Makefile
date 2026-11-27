# SPDX-License-Identifier: GPL-2.0
CC      ?= gcc
CFLAGS  := -Wall -Wextra -Werror -O2 -I../include/uapi

TARGETS := vbmc_ctl vbmc_daemon

.PHONY: all clean

all: $(TARGETS)

vbmc_ctl: vbmc_ctl.c ../include/uapi/vbmc_ioctl.h
	$(CC) $(CFLAGS) -o $@ $<

vbmc_daemon: vbmc_daemon.c ../include/uapi/vbmc_ioctl.h
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGETS)
