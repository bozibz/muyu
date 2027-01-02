#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:?directory containing libcdsprpc.dylib}"
xcrun clang -target arm64e-apple-macos26.0 -O2 -Wall -Wextra -Werror \
    -I"$src/include" -I"$src/../../drivers/soc/cdsp" "$src/tests/graph_device.c" -L"$out" -lcdsprpc \
    -Wl,-rpath,@executable_path -o "$out/muyu-graph-test"
codesign -fs - --pagesize 16384 "$out/muyu-graph-test"
codesign --verify --strict "$out/muyu-graph-test"
