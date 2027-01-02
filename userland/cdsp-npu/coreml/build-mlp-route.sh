#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
mkdir -p "${1:?output directory}"
out=$(cd "$1" && pwd -P)
cd "$(dirname "$0")"
xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I../include -I../../../drivers/soc/cdsp -DMUYU_MIL_PARSER_ONLY -DMUYU_METAL_ROUTING \
    MuyuMIL.m MuyuMLPAsset.m MuyuMLPRoute.m MuyuExactStage.m route_mlp.m \
    -framework CoreML -framework Foundation -framework Metal -o "$out/muyu-mlp-route"
codesign -fs - --pagesize 16384 "$out/muyu-mlp-route"
codesign --verify --strict "$out/muyu-mlp-route"
xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I../include -I../../../drivers/soc/cdsp -DMUYU_MIL_PARSER_ONLY \
    MuyuMIL.m MuyuMLPAsset.m mlp_system.m -framework CoreML -framework Foundation -o "$out/muyu-mlp-system"
codesign -fs - --pagesize 16384 "$out/muyu-mlp-system"
codesign --verify --strict "$out/muyu-mlp-system"
