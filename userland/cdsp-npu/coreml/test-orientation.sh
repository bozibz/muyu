#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
flags=(-Wall -Wextra -Werror -ffunction-sections -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" -O2)
link=(-fobjc-arc -Wl,-dead_strip -framework Foundation -framework CoreML -framework IOSurface)
src=("$dir"/{MuyuDensePair,MuyuQuantized,MuyuSequenceStem,MuyuSequenceEncoder,MuyuOrientation,MuyuAneCache,test_orientation}.m)
if [[ $# == 2 && $1 == --build-device ]]; then
    out="$2/muyu-orientation"
    xcrun clang "${flags[@]}" -target arm64e-apple-macos26.0 -DMUYU_IMAGE_MAPPED_BATCH \
        "${src[@]}" "${link[@]}" -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
    codesign -fs - --pagesize 16384 "$out"
    codesign --verify --strict "$out"
    exit
fi
[[ $# == 4 ]] || { echo "expected model.hwx model.mil weights1.bin positions.bin" >&2; exit 64; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags+=(-DMUYU_CDSP_HOST_MOCK -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang "${flags[@]}" -c "$dir/../tests/espresso_graph_host.c" -o "$tmp/graph.o"
xcrun clang "${flags[@]}" "${src[@]}" "${link[@]}" "$tmp/graph.o" -o "$tmp/test"
cp "$1" "$tmp/model.hwx"
cp "$2" "$tmp/model.mil"
cp "$3" "$tmp/weights1.bin"
if [[ $4 != --cj ]]; then cp "$4" "$tmp/positions.bin"; fi
cd "$tmp"
export PYTHONDONTWRITEBYTECODE=1
widths=(128 192)
if [[ $4 == --cj ]]; then widths=(9 150); fi
for width in "${widths[@]}"; do
    "${PYTHON:-python3}" -c 'import numpy as np, sys; np.random.default_rng(94).uniform(-1,1,(4,32,int(sys.argv[1]))).astype("<f2").tofile("images.bin")' "$width"
    ./test model.hwx model.mil weights1.bin images.bin positions.bin
    "${PYTHON:-python3}" "$dir/check_orientation.py" model.mil weights1.bin images.bin positions.bin orientation.bin
done
