# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb, adapted for muyu.
OUT ?= build
CC ?= clang
CFLAGS += -Wall -Wextra -Werror

.PHONY: all test clean

all: $(OUT)/gop-shot

$(OUT)/gop-shot: gop-shot.c Decompress.m Pixels.h GopShot.h
	mkdir -p "$(OUT)"
	$(CC) $(CFLAGS) -D_DARWIN_C_SOURCE -O2 -target arm64e-apple-macos14.0 \
		-framework CoreFoundation -framework CoreGraphics -framework ImageIO \
		-framework Foundation -framework Metal -fobjc-arc \
		gop-shot.c Decompress.m -o "$@"

test:
	./tests/run-host-tests.sh

clean:
	rm -rf "$(OUT)"
