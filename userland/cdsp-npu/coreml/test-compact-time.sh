#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# No device access. Measure the actual request path with a scalar HMX mock.
set -euo pipefail
[[ $# == 2 ]] || exit 64
model=$(cd "$1" && pwd -P)
mkdir "$2"
dest=$(cd "$2" && pwd -P)
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export PYTHONDONTWRITEBYTECODE=1
flags=(-std=c11 -O3 -Wall -Wextra -Werror -I../include -I../../../drivers/soc/cdsp -I../tests -DMUYU_CDSP_HOST_MOCK)
xcrun clang "${flags[@]}" -c ../src/libcdsprpc.c -o "$work/lib.o"
xcrun clang "${flags[@]}" -c ../src/muyu_compute.c -o "$work/compute.o"
xcrun clang "${flags[@]}" -c ../../../drivers/soc/cdsp/MuyuCdspCore.c -o "$work/kernel.o"
for method in step compact; do
    define=-DMUYU_DENSE3_ORDERED
    if [[ $method == compact ]]; then define=-DMUYU_DENSE3_COMPACT; fi
    xcrun clang "${flags[@]}" "$define" -c ../tests/dense3_mock.c -o "$work/mock.o"
    xcrun clang "${flags[@]}" -fobjc-arc -DMUYU_MIL_PARSER_ONLY -framework CoreML -framework Foundation \
        "$work"/{lib,compute,kernel,mock}.o MuyuMIL.m measure_dense3.m -o "$work/$method"
done
printf '\177ELF%060d' 0 > "$work/mock.elf"
"${PYTHON:-python3}" test_compact_time.py "$model" "$work" "$dest"
