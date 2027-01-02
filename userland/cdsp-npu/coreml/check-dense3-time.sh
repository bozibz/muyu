#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Staged tablet diagnostic only. No benchmark application is launched.
set -euo pipefail
cd "$(dirname "$0")"
checks=$(pwd -P)
worker=${MUYU_ANE_TEST_DIR:?temporary worker directory}
model="/Applications/UniXNU Bench.app/Contents/Resources/NeuralMLP.mlmodelc"
[[ $# == 0 && $EUID == 0 ]] || exit 64
pgrep -i bench >/dev/null && exit 3
[[ -d "$model" && ! -L "$model" ]] || exit 71
[[ $(shasum -a 256 "$model/model.mil" | awk '{print $1}') == 8e5c894594aa7b6b9cf54dc8575302c08e6591c2c4e0b1eafd9412b812b66741 &&
   $(shasum -a 256 "$model/weights/weight.bin" | awk '{print $1}') == dfbb7e9e71120f6625ad3e4dbc58b30a97c6bd676b83b96707fec27f7ad69063 ]] || exit 72
[[ $worker == /private/var/db/muyu-npu/ane-* && ! -L $worker &&
   $(stat -f '%u:%Lp' "$worker") == 0:700 ]] || exit 65
(cd "$worker" && shasum -a 256 -c SHA256SUMS >/dev/null)
shasum -a 256 -c SHA256SUMS >/dev/null
codesign --verify --strict "$worker/muyu-dense3-compare"
cases=( t937 t938 t939 c937 c938 c939 )
run=0
for op in step compact compact step; do
    pgrep -i bench >/dev/null && exit 3
    echo "direct_measurement run=$run profile=$op"
    offset=$((run/2*3))
    samples=()
    for ((j=-1;j<6;j++)); do
        samples+=("$checks/neural/${cases[$(((j+offset+6)%6))]}")
    done
    caffeinate -di "$worker/muyu-dense3-compare" "$op" "$model" "${samples[@]}"
    run=$((run+1))
done
