#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Optional arguments are a NEW results directory and an existing fixture root.
set -euo pipefail
if (( $# > 2 )); then exit 64; fi
if [[ -n "${1:-}" ]]; then
    mkdir "$1"
    dest="$(cd "$1" && pwd -P)"
else
    dest="$(mktemp -d)"
    trap 'rm -rf "$dest"' EXIT
fi
src=()
if [[ -n "${2:-}" ]]; then src=(--fixtures "$(cd "$2" && pwd -P)"); fi
if [[ -n "${NEURAL_MLP:-}" ]]; then
    NEURAL_MLP="$(cd "$NEURAL_MLP" && pwd -P)"
    export NEURAL_MLP
fi
cd "$(dirname "$0")"
export PYTHONDONTWRITEBYTECODE=1
common=(-O2 -Wall -Wextra -Werror)
app=(-fobjc-arc -framework Foundation -framework CoreML)
xcrun clang "${common[@]}" "${app[@]}" -dynamiclib MuyuExactStage.m -o "$dest/stage.dylib"
if [[ "${SANITIZE:-0}" == 1 ]]; then
    # Python loads the dylib above in an unsanitized interpreter. Exercise
    # the same source under the sanitizers in the standalone client below.
    common+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
fi
xcrun clang "${common[@]}" "${app[@]}" -DMUYU_EXACT_PROFILE coreml_plan.m MuyuExactStage.m -o "$dest/plan"
xcrun clang "${common[@]}" "${app[@]}" coreml_plan.m -o "$dest/original"
mock=(-I../include -I../../../drivers/soc/cdsp -DMUYU_CDSP_HOST_MOCK -DMUYU_IMAGE_MAPPED_BATCH -ffunction-sections)
xcrun clang "${common[@]}" "${mock[@]}" -c ../tests/espresso_graph_host.c -o "$dest/graph.o"
xcrun clang "${common[@]}" "${mock[@]}" "${app[@]}" -Wl,-dead_strip MuyuDensePair.m \
    MuyuEspresso.m MuyuMIL.m test_exact_projection.m "$dest/graph.o" -o "$dest/sim"
"${PYTHON:-python3}" test_exact_pipeline.py "$dest" ${src[@]+"${src[@]}"}
"${PYTHON:-python3}" test_execution_session.py "$dest/transport.csv"
