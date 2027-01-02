#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
flags=(-Wall -Wextra -Werror -ffunction-sections -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp")
sources=("$dir/test_native_conv.m" "$dir/MuyuAneCache.m" "$dir/MuyuDensePair.m")
link=(-fobjc-arc -Wl,-dead_strip -framework Foundation -framework CoreML)
if [[ $# == 2 && $1 == --build-device ]]; then
    out="$2/muyu-native-conv"
    xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 "${sources[@]}" "${link[@]}" \
        -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
    codesign -fs - --pagesize 16384 "$out"
    codesign --verify --strict "$out"
    exit
fi
[[ $# == 4 ]] || { echo "expected model.hwx model.mil weights1.bin digits.json" >&2; exit 64; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags+=(-O1 -fsanitize=address,undefined -fno-sanitize-recover=all -DMUYU_CDSP_HOST_MOCK)
xcrun clang "${flags[@]}" -c "$dir/../tests/espresso_graph_host.c" -o "$tmp/graph.o"
xcrun clang "${flags[@]}" "${sources[@]}" "${link[@]}" "$tmp/graph.o" -o "$tmp/replay"
"$tmp/replay" "$@"
