#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run strict C11 + ASan+UBSan host tests for MuyuSensors.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
DIR="$ROOT/drivers/board/muyu/sensors"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-sensors-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
CFLAGS=(-std=c11 -Wall -Wextra -Werror -Wsign-compare -Wunused-function -Wmissing-field-initializers "${SANITIZE_FLAGS[@]}")
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")

echo "Running MuyuSensors strict C11 + ASan/UBSan host tests..."
"$CC" "${CFLAGS[@]}" -I"$DIR" -c "$DIR/SensorsCore.c" -o "$TMP_DIR/SensorsCore.o"
printf '#include "SensorsColour.h"\n#include "QcomQshAls.h"\n#include "MuyuAlsHidCore.h"\nint muyu_c11_hdr_check(void) { double xyz[3]; sensors_colour_xyz(6500.0, 100.0, xyz); return xyz[1] > 0.0; }\n' > "$TMP_DIR/hdr_check.c"
"$CC" "${CFLAGS[@]}" -I"$DIR" -c "$TMP_DIR/hdr_check.c" -o "$TMP_DIR/hdr_check.o"
"$CXX" "${CXXFLAGS[@]}" -I"$DIR" "$DIR/tests/sensors_host.cpp" "$TMP_DIR/SensorsCore.o" -lm -o "$TMP_DIR/sensors_host"
"$TMP_DIR/sensors_host"

"$CXX" "${CXXFLAGS[@]}" -I"$DIR" "$DIR/tests/suid_discovery_host.cpp" -o "$TMP_DIR/suid_discovery_host"
"$TMP_DIR/suid_discovery_host"

echo "Verifying IOHIDEvent.h header presence, zero degraded fallback string, and MUYU_ALS_STUB_NO_EVENT #error guard..."
test -f "$ROOT/drivers/common/hid/IOKit/hid/IOHIDEvent.h"
FORBIDDEN_TAG="stub""-no-""event"
if grep -rn --exclude-dir=tests "$FORBIDDEN_TAG" "$DIR"; then
  echo "FAIL: forbidden degraded ALS fallback tag found in $DIR" >&2
  exit 1
fi
GUARD_OUT="$("$CXX" -E -DMUYU_ALS_STUB_NO_EVENT -I"$DIR" "$DIR/MuyuSensors.cpp" 2>&1 || true)"
if ! grep -q "MUYU_ALS_STUB_NO_EVENT is forbidden" <<<"$GUARD_OUT"; then
  echo "FAIL: MuyuSensors.cpp did not trip MUYU_ALS_STUB_NO_EVENT #error guard" >&2
  echo "$GUARD_OUT" >&2
  exit 1
fi
echo "PASS: MuyuSensors CoreBrightness ALS guards verified"
