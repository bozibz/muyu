#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run ASan + UBSan host unit tests for Sm8750Policy.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
POLICY_DIR="$ROOT/drivers/common/policy"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-policy-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"

echo "Running Sm8750Policy ASan/UBSan host tests from $ROOT..."

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -I"$POLICY_DIR" \
  "$POLICY_DIR/tests/policy_host.cpp" \
  -o "$TMP_DIR/policy_host"

"$TMP_DIR/policy_host"

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -I"$POLICY_DIR" "$POLICY_DIR/tests/muyu_sleep_host.cpp" \
  -o "$TMP_DIR/muyu_sleep_host"

"$TMP_DIR/muyu_sleep_host"

awk '/\/\/ BEGIN_AUTOWAKE_EPOCH/{flag=1; next} /\/\/ END_AUTOWAKE_EPOCH/{flag=0} flag' \
  "$POLICY_DIR/Sm8750Policy.cpp" > "$TMP_DIR/autowake_epoch.inc"
test -s "$TMP_DIR/autowake_epoch.inc"

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -I"$TMP_DIR" "$POLICY_DIR/tests/autowake_host.cpp" \
  -o "$TMP_DIR/autowake_host"

"$TMP_DIR/autowake_host"
