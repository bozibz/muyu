#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run all SM8635 (muyu) battery & charging offline C++20/C11 host tests under ASan + UBSan.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
POWER_DIR="$ROOT/drivers/soc/power"
ADSP="$ROOT/drivers/soc/adsp"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-power-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
CFLAGS=(-std=c11 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")

echo "Running Power offline tests from $ROOT..."

BATTMGR_OBJ="$TMP_DIR/BatteryBattmgr.o"
"$CC" "${CFLAGS[@]}" -I"$POWER_DIR/protocol" -c "$POWER_DIR/protocol/BatteryBattmgr.c" -o "$BATTMGR_OBJ"

GLINK_OBJ="$TMP_DIR/QcomGlink.o"
"$CC" "${CFLAGS[@]}" -I"$ADSP" -c "$ADSP/QcomGlink.c" -o "$GLINK_OBJ"

"$CXX" "${CXXFLAGS[@]}" -I"$POWER_DIR" "$POWER_DIR/tests/battmgr_host.cpp" "$BATTMGR_OBJ" -o "$TMP_DIR/battmgr_host"
"$TMP_DIR/battmgr_host"

"$CXX" "${CXXFLAGS[@]}" -I"$POWER_DIR" "$POWER_DIR/tests/power_values_host.cpp" "$BATTMGR_OBJ" -o "$TMP_DIR/power_values_host"
"$TMP_DIR/power_values_host"

"$CXX" "${CXXFLAGS[@]}" -I"$POWER_DIR" "$POWER_DIR/tests/charge_policy_host.cpp" "$BATTMGR_OBJ" -o "$TMP_DIR/charge_policy_host"
"$TMP_DIR/charge_policy_host"

"$CXX" "${CXXFLAGS[@]}" -DMUYU_POWER_GLINK=1 \
  -I"$ADSP" -I"$ROOT/drivers/common/include" -I"$POWER_DIR" \
  "$POWER_DIR/tests/glink_power_host.cpp" "$BATTMGR_OBJ" "$GLINK_OBJ" -o "$TMP_DIR/glink_power_host"
"$TMP_DIR/glink_power_host"

"$CXX" "${CXXFLAGS[@]}" -I"$POWER_DIR" "$POWER_DIR/tests/pmic_die_temp_host.cpp" -o "$TMP_DIR/pmic_die_temp_host"
"$TMP_DIR/pmic_die_temp_host"

"$CXX" "${CXXFLAGS[@]}" -I"$POWER_DIR" "$POWER_DIR/tests/adc5_auth_host.cpp" -o "$TMP_DIR/adc5_auth_host"
"$TMP_DIR/adc5_auth_host"

STUB_DIR="$TMP_DIR/iokit-stubs"
mkdir -p "$STUB_DIR/IOKit/pwr_mgt" "$STUB_DIR/kern" "$STUB_DIR/libkern/c++"
for hdr in \
  IOKit/IOLib.h IOKit/IOService.h IOKit/pwr_mgt/IOPM.h \
  IOKit/pwr_mgt/IOPMPowerSource.h IOKit/pwr_mgt/RootDomain.h \
  kern/clock.h libkern/c++/OSArray.h libkern/c++/OSBoolean.h \
  libkern/c++/OSDictionary.h libkern/c++/OSNumber.h \
  libkern/c++/OSString.h libkern/c++/OSSymbol.h; do
  : > "$STUB_DIR/$hdr"
done
"$CXX" "${CXXFLAGS[@]}" -I"$STUB_DIR" -I"$POWER_DIR" \
  "$POWER_DIR/tests/power_source_host.cpp" -o "$TMP_DIR/power_source_host"
"$TMP_DIR/power_source_host"

"$CXX" "${CXXFLAGS[@]}" -DMUYU_HID_HOST_TEST \
  -I"$ROOT/drivers/common/hid" -I"$ROOT/drivers/common/hid/tests" -I"$POWER_DIR" \
  "$POWER_DIR/tests/power_hid_host.cpp" -o "$TMP_DIR/power_hid_host"
"$TMP_DIR/power_hid_host"

echo "8 Power C++ host tests PASSED"
