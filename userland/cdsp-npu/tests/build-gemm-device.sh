#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:?directory containing libcdsprpc.dylib}"
xcrun clang -target arm64e-apple-macos26.0 -O2 -Wall -Wextra -Werror \
    -I"$src/include" "$src/tests/gemm_device.c" -L"$out" -lcdsprpc \
    -Wl,-rpath,@executable_path -o "$out/muyu-gemm-test"
codesign -fs - --pagesize 16384 "$out/muyu-gemm-test"
codesign --verify --strict "$out/muyu-gemm-test"
