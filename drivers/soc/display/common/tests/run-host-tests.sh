#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan + UBSan host tests for both display/common and usb/host/common PianoIrq.h copies.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
TEST_SRC="$ROOT/drivers/soc/display/common/tests/irq_affinity_host.cpp"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/piano-irq-affinity-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"

for variant in display usb; do
  if [[ "$variant" == "display" ]]; then
    INC="$ROOT/drivers/soc/display/common"
  else
    INC="$ROOT/drivers/soc/usb/host/common"
  fi
  echo "Testing $variant PianoIrq.h..."
  "$CXX" -std=c++20 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all -g \
    -I"$INC" "$TEST_SRC" -o "$TMP_DIR/irq_affinity_host_$variant"
  "$TMP_DIR/irq_affinity_host_$variant"
done
