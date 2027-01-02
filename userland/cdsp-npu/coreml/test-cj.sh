#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
flags=(-Wall -Wextra -Werror -ffunction-sections -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp")
sources=("$dir/MuyuDensePair.m" "$dir/MuyuQuantized.m" "$dir/MuyuSequenceStem.m" "$dir/MuyuCJRecognizer.m" "$dir/test_cj_recognizer.m")
link=(-fobjc-arc -Wl,-dead_strip -framework Foundation -framework CoreML)
if [[ $# == 2 && $1 == --build-device ]]; then
    out="$2/muyu-cj"
    xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 -DMUYU_IMAGE_MAPPED_BATCH \
        "${sources[@]}" "${link[@]}" -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
    codesign -fs - --pagesize 16384 "$out"
    codesign --verify --strict "$out"
    exit
fi
[[ $# == 3 || $# == 5 ]] || { echo "expected model.espresso.net model.espresso.weights image.bin [codemap.bin expected]" >&2; exit 64; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags+=(-O2 -DMUYU_CDSP_HOST_MOCK -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang "${flags[@]}" -c "$dir/../tests/espresso_graph_host.c" -o "$tmp/graph.o"
xcrun clang "${flags[@]}" "${sources[@]}" "${link[@]}" "$tmp/graph.o" -o "$tmp/test"
"$tmp/test" "$1" "$2" "$3" "$tmp/ranks.bin" "${@:4:1}"
"${PYTHON:-python3}" "$dir/check_cj.py" "$1" "$2" "$3" "$tmp/ranks.bin" "${@:4}"
