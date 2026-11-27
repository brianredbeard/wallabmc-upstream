# SPDX-FileCopyrightText: © 2026 Red Hat, LLC
# SPDX-License-Identifier: Apache-2.0
#
# somd - HiFive Premier P550 SOM daemon
#
# Native build on RISC-V host:
#   make
#
# Cross-compile:
#   make CC=riscv64-linux-gnu-gcc

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic
PREFIX ?= /usr/local
PROTOCOL_DIR := ../../../../src/eswin
CPPFLAGS += -I$(PROTOCOL_DIR)

somd: somd.c $(PROTOCOL_DIR)/hfp_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ somd.c

test_protocol: test_protocol.c $(PROTOCOL_DIR)/hfp_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_protocol.c

test_somd: somd.c test_system.c $(PROTOCOL_DIR)/hfp_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -DSYSFS_ROOT='"sys"' -o $@ somd.c test_system.c -Wl,--wrap=system

test_transaction: test_transaction.c $(PROTOCOL_DIR)/som_transaction.h $(PROTOCOL_DIR)/hfp_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_transaction.c

test: test_protocol test_transaction test_somd
	./test_protocol
	./test_transaction
	python3 test_daemon.py ./test_somd

install: somd
	install -D -m 755 somd $(DESTDIR)$(PREFIX)/sbin/somd
	install -D -m 644 somd@.service $(DESTDIR)/etc/systemd/system/somd@.service

clean:
	rm -f somd test_protocol test_somd test_transaction

.PHONY: install clean test
