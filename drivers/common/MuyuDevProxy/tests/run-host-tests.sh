#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run ASan + UBSan host unit tests for MuyuDevProxy and tools/lab/devproxy.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
DIR="$ROOT/drivers/common/MuyuDevProxy"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-devproxy-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"

echo "Running MuyuDevProxy ASan/UBSan host tests from $ROOT..."

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all -g \
  -I"$DIR" \
  "$DIR/tests/devproxy_policy_host.cpp" \
  -o "$TMP_DIR/devproxy_policy_host"

"$TMP_DIR/devproxy_policy_host"

echo "Running tools/lab/devproxy Python unit tests..."
python3 -B -m unittest discover -s "$ROOT/tools/lab/devproxy/tests" -v
