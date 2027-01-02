# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline Makefile for SM8635 (muyu) camera & virtual UVC 1.1 kext package.

ROOT := $(abspath ../../..)

.PHONY: test check-licenses

test:
	./tests/run-host-tests.sh

check-licenses:
	python3 -B $(ROOT)/tools/checks/check-licenses.py
