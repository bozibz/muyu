#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Standalone public MLModel client. This does not contact a device.
set -euo pipefail
out="${1:?output directory}"
mkdir -p "$out"
out="$(cd "$out" && pwd -P)"
cd "$(dirname "$0")"
xcrun clang -target arm64e-apple-macos26.0 -O2 -Wall -Wextra -Werror -fobjc-arc \
    -DMUYU_EXACT_PROFILE MuyuExactStage.m coreml_plan.m -framework Foundation -framework CoreML \
    -o "$out/muyu-exact-plan"
codesign -fs - --pagesize 16384 "$out/muyu-exact-plan"
codesign --verify --strict "$out/muyu-exact-plan"
