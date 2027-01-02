#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build a standalone arm64e probe for use alongside libmuyu_vector.so.
set -euo pipefail
cd "$(dirname "$0")"
out="${1:-../../out/cdsp-npu-arm64e}"
mkdir -p "$out"
bin="$out/muyu-vector-test"
xcrun clang -target arm64e-apple-macos26.0 -O2 -Wall -Wextra -Werror \
  -Iinclude -I../../drivers/soc/cdsp src/muyu_vector_test.c src/muyu_compute.c src/libcdsprpc.c \
  -framework IOKit -framework CoreFoundation -o "$bin"
codesign -fs - --pagesize 16384 "$bin"
codesign --verify --strict "$bin"
