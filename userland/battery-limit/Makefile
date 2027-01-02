# SPDX-License-Identifier: MIT
# Host / arm64e build and 16K codesign helper for muyu-battery-limit.

CC       ?= clang
CFLAGS   ?= -std=c11 -Wall -Wextra -Werror -O2
LDFLAGS  ?= -framework CoreFoundation -framework IOKit
PAGESIZE ?= 16384
IDENT    ?= org.muyu.battery-limit
TARGET   ?= muyu-battery-limit
BUILD    ?= build

.PHONY: all arm64e sign test clean

all: $(BUILD)/$(TARGET)

$(BUILD)/$(TARGET): muyu-battery-limit.c BatteryLimitCore.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -I. muyu-battery-limit.c $(LDFLAGS) -o $@

arm64e: muyu-battery-limit.c BatteryLimitCore.h
	@mkdir -p $(BUILD)
	xcrun --sdk macosx clang -target arm64e-apple-macos14.0 $(CFLAGS) -I. muyu-battery-limit.c $(LDFLAGS) -o $(BUILD)/$(TARGET)-arm64e

sign: $(BUILD)/$(TARGET)-arm64e
	codesign --force --sign - --pagesize $(PAGESIZE) --identifier $(IDENT) $(BUILD)/$(TARGET)-arm64e
	codesign --verify --strict $(BUILD)/$(TARGET)-arm64e

test:
	sh ./run-host-tests.sh

clean:
	rm -rf $(BUILD)
