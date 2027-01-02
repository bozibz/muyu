#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit tests (ASan + UBSan by default) for common HID sensor services.
set -euo pipefail

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$TESTS_DIR/../../../.." && pwd)"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-hid-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

SAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all -g)
if [[ ${1:-} == --no-sanitize ]]; then
  SAN_FLAGS=()
fi

CXX="${CXX:-clang++}"
WARN_FLAGS=(-Wall -Wextra -Werror)

# 1. Compile and run against the standalone MUYU_HID_HOST_TEST fixture mode.
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -DMUYU_HID_HOST_TEST=1 \
  -I"$ROOT/drivers/common/hid" \
  -I"$ROOT/drivers/soc/power" \
  -I"$ROOT/drivers/soc/thermal" \
  "$TESTS_DIR/hid_sensor_host.cpp" \
  -o "$TMP_DIR/hid_sensor_host_standalone"
"$TMP_DIR/hid_sensor_host_standalone"

# 2. Compile and run including the real drivers/common/hid/IOKit/hid/IOHIDEvent.h header.
STUB_DIR="$TMP_DIR/iokit-stubs"
mkdir -p "$STUB_DIR/IOKit/hidevent" "$STUB_DIR/kern" "$STUB_DIR/libkern/c++"
for hdr in \
  IOKit/IOLib.h IOKit/IOTypes.h IOKit/IOService.h IOKit/hidevent/IOHIDEventService.h \
  kern/clock.h libkern/c++/OSObject.h libkern/c++/OSBoolean.h \
  libkern/c++/OSNumber.h libkern/c++/OSString.h; do
  : > "$STUB_DIR/$hdr"
done
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I"$ROOT/drivers/common/hid" \
  -I"$STUB_DIR" \
  -I"$ROOT/drivers/soc/power" \
  -I"$ROOT/drivers/soc/thermal" \
  "$TESTS_DIR/hid_sensor_host.cpp" \
  -o "$TMP_DIR/hid_sensor_host_hdr"
"$TMP_DIR/hid_sensor_host_hdr"
