#!/bin/bash
# SPDX-License-Identifier: MIT
# Host tests (ASan + UBSan by default) for ArmSmmu4K kit (build, audit, live, program).
set -euo pipefail

TESTS_DIR=$(cd "$(dirname "$0")" && pwd)
KIT_DIR=$(cd "$TESTS_DIR/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

SAN_FLAGS=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
if [[ ${1:-} == --no-sanitize ]]; then
  SAN_FLAGS=(-O2)
fi

CC=${CC:-clang}
CXX=${CXX:-clang++}
WARN_FLAGS=(-Wall -Wextra -Werror)

objs=()
for src in "$KIT_DIR"/ArmSmmu4K*.c; do
  base=$(basename "$src" .c)
  obj="$TMP/$base.o"
  "$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -I "$KIT_DIR" -c "$src" -o "$obj"
  objs+=("$obj")
done

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -I "$KIT_DIR" \
  "$TESTS_DIR/arm_smmu4k_host.cpp" "${objs[@]}" -o "$TMP/arm_smmu4k_host"
"$TMP/arm_smmu4k_host"
