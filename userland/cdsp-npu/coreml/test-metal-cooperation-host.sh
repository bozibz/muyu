#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Local Apple GPU / public Core ML runner. No installed plugin or tablet is needed.
set -euo pipefail
if (( $# > 1 )); then exit 64; fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
out=$tmp/results
if (( $# )); then out=$1; fi
mkdir "$out"
out=$(cd "$out" && pwd -P)
if [[ -n "${NEURAL_MLP:-}" ]]; then
    NEURAL_MLP=$(cd "$NEURAL_MLP" && pwd -P)
    export NEURAL_MLP
fi
cd "$(dirname "$0")"
export PYTHONDONTWRITEBYTECODE=1
metal=../../metal
flags=(-O2 -Wall -Wextra -Werror -I../include -I../../../drivers/soc/cdsp -I../tests -ffunction-sections)
san=(-fsanitize=address,undefined -fno-sanitize-recover=all)
mock=(-DMUYU_CDSP_HOST_MOCK -DMUYU_DENSE3 -DMUYU_IMAGE_MAPPED_BATCH)
app=(-fobjc-arc -framework Foundation -framework CoreML -framework Metal -Wl,-dead_strip -lc++)
cpp=(-std=c++20 -fobjc-arc -fno-exceptions -fno-rtti -fvisibility=hidden)
xcrun clang++ -std=c++20 "${flags[@]}" "${san[@]}" "$metal/tests/test_metal_graph_policy.cc" -o "$tmp/policy"
"$tmp/policy"
xcrun clang++ "${cpp[@]}" "${flags[@]}" "${san[@]}" -c "$metal/driver/MuyuMetalGraph.mm" -o "$tmp/graph-san.o"
xcrun clang++ "${cpp[@]}" "${flags[@]}" "${san[@]}" "$metal/tests/cooperative_graph.mm" \
    "$tmp/graph-san.o" -framework Metal -framework Foundation -o "$tmp/faults"
"$tmp/faults"
objects=()
for file in ../src/libcdsprpc.c ../src/muyu_compute.c ../tests/dense3_mock.c ../../../drivers/soc/cdsp/MuyuCdspCore.c; do
    obj=$tmp/$(basename "$file" .c).o
    objects+=("$obj")
    xcrun clang -std=c11 "${flags[@]}" "${mock[@]}" "${san[@]}" -c "$file" -o "$obj"
done
xcrun clang "${flags[@]}" "${san[@]}" "${mock[@]}" "${app[@]}" MuyuDensePair.m MuyuMIL.m \
    test_cooperative_hmx.m "$tmp/graph-san.o" "${objects[@]}" -o "$tmp/pair"
# Keep the measured application free of sanitizer and test-provider overhead.
xcrun clang++ "${cpp[@]}" "${flags[@]}" -O3 -c "$metal/driver/MuyuMetalGraph.mm" -o "$tmp/graph.o"
xcrun clang "${flags[@]}" "${app[@]}" -DMUYU_MIL_PARSER_ONLY -DMUYU_METAL_ROUTING -DMUYU_METAL_GRAPH_HOST \
    MuyuMIL.m MuyuMLPAsset.m MuyuMLPRoute.m MuyuExactStage.m route_mlp.m "$tmp/graph.o" -o "$tmp/client"
printf '\177ELF%060d' 0 > "$tmp/mock.elf"
export MUYU_CDSP_SHELL_PATH="$tmp/mock.elf"
"${PYTHON:-python3}" test_metal_cooperation.py "$tmp" "$out"
"${PYTHON:-python3}" test_cooperation_session.py
