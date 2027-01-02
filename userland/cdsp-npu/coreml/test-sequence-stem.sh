#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
flags=(-Wall -Wextra -Werror -ffunction-sections -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp")
sources=("$dir/MuyuDensePair.m" "$dir/MuyuQuantized.m" "$dir/MuyuSequenceStem.m" "$dir/test_sequence_stem.m")
link=(-fobjc-arc -Wl,-dead_strip -framework Foundation -framework CoreML)
if [[ $# == 2 && $1 == --build-device ]]; then
    out="$2/muyu-sequence-stem"
    xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 -DMUYU_IMAGE_MAPPED_BATCH \
        "${sources[@]}" "${link[@]}" -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
    codesign -fs - --pagesize 16384 "$out"
    codesign --verify --strict "$out"
    exit
fi
mode=()
widths=(128 192)
model=model.mil
if [[ $# == 3 && $1 == --cj ]]; then
    mode=(--cj)
    widths=(100 200 600)
    model=model.espresso.net
    shift
fi
[[ $# == 2 ]] || { echo "expected model.mil weights1.bin or --cj model.espresso.net model.espresso.weights" >&2; exit 64; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags+=(-O2 -DMUYU_CDSP_HOST_MOCK -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang "${flags[@]}" -c "$dir/../tests/espresso_graph_host.c" -o "$tmp/graph.o"
xcrun clang "${flags[@]}" "${sources[@]}" "${link[@]}" "$tmp/graph.o" -o "$tmp/stem"
cp "$1" "$tmp/$model"
cp "$2" "$tmp/weights1.bin"
cd "$tmp"
export PYTHONDONTWRITEBYTECODE=1
for w in "${widths[@]}"; do
    "${PYTHON:-python3}" -c 'import numpy as np, sys; np.random.default_rng(93).uniform(-1, 1, (32, int(sys.argv[1]))).astype("<f2").tofile("input.bin")' "$w"
    ./stem ${mode[@]+"${mode[@]}"} "$model" weights1.bin input.bin
    "${PYTHON:-python3}" "$dir/check_sequence_stem.py" "$model" weights1.bin input.bin stem.bin
done
