#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Optional retained sources are read only. The transport cannot reach a device.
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
if [[ -n "${NEURAL_HWX:-}" ]]; then
    NEURAL_HWX="$(cd "$(dirname "$NEURAL_HWX")" && pwd -P)/$(basename "$NEURAL_HWX")"
    export NEURAL_HWX
fi
cd "$(dirname "$0")"
export PYTHONDONTWRITEBYTECODE=1
flags=(-O2 -Wall -Wextra -Werror -I../include -I../../../drivers/soc/cdsp -I../tests
       -fsanitize=address,undefined -fno-sanitize-recover=all -ffunction-sections)
if [[ "${DENSE3_SCALAR:-0}" == 1 ]]; then flags+=(-DMUYU_DENSE3_SCALAR); fi
mock=(-DMUYU_CDSP_HOST_MOCK -DMUYU_DENSE3 -DMUYU_IMAGE_MAPPED_BATCH)
app=(-fobjc-arc -framework Foundation -framework CoreML -Wl,-dead_strip)
objects=()
for file in ../src/libcdsprpc.c ../src/muyu_compute.c ../tests/dense3_mock.c ../../../drivers/soc/cdsp/MuyuCdspCore.c; do
    obj=$tmp/$(basename "$file" .c).o
    objects+=("$obj")
    xcrun clang -std=c11 "${flags[@]}" "${mock[@]}" -c "$file" -o "$obj"
done
xcrun clang "${flags[@]}" "${mock[@]}" "${app[@]}" MuyuDensePair.m MuyuMIL.m MuyuEspresso.m \
    MuyuAneCache.m MuyuMLPAsset.m test_dense3.m "${objects[@]}" -o "$tmp/replay"
xcrun clang -std=c11 "${flags[@]}" "${mock[@]}" -DMUYU_DENSE3_ORDERED -c ../tests/dense3_mock.c -o "$tmp/ordered.o"
xcrun clang "${flags[@]}" "${mock[@]}" "${app[@]}" MuyuDensePair.m MuyuMIL.m MuyuEspresso.m \
    MuyuAneCache.m MuyuMLPAsset.m test_dense3.m "$tmp"/{libcdsprpc,muyu_compute,ordered,MuyuCdspCore}.o -o "$tmp/step"
xcrun clang -std=c11 "${flags[@]}" "${mock[@]}" -DMUYU_DENSE3_COMPACT -c ../tests/dense3_mock.c -o "$tmp/compact.o"
xcrun clang "${flags[@]}" "${mock[@]}" "${app[@]}" MuyuDensePair.m MuyuMIL.m MuyuEspresso.m \
    MuyuAneCache.m MuyuMLPAsset.m test_dense3.m "$tmp"/{libcdsprpc,muyu_compute,compact,MuyuCdspCore}.o -o "$tmp/compact"
xcrun clang "${flags[@]}" "${app[@]}" -DMUYU_MIL_PARSER_ONLY MuyuMIL.m MuyuMLPAsset.m \
    MuyuMLPRoute.m MuyuExactStage.m route_mlp.m -o "$tmp/route"
xcrun clang "${flags[@]}" "${app[@]}" coreml_plan.m -o "$tmp/ordinary"
xcrun clang "${flags[@]}" "${app[@]}" -DMUYU_MIL_PARSER_ONLY MuyuMIL.m MuyuMLPAsset.m \
    mlp_system.m -o "$tmp/stock"
# The mock loader checks only the ELF identification bytes.
printf '\177ELF%060d' 0 > "$tmp/mock.elf"
export MUYU_CDSP_SHELL_PATH="$tmp/mock.elf"
"${PYTHON:-python3}" test_dense3.py "$tmp" "$out"
"${PYTHON:-python3}" test_ordered_session.py
