#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run all 13 SM8635 (muyu) USB Host offline C++ tests (with ASan/UBSan)
# and the xhci-abi self-test.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
HOST_DIR="$ROOT/drivers/soc/usb/host"
ADSP="$ROOT/drivers/soc/adsp"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/usbhost-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
CFLAGS=(-std=c11 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")

echo "Running USB Host offline tests from $ROOT..."

# Generate board-specific MuyuUsbHostBoard.h cleanly into $TMP_DIR.
python3 "$HOST_DIR/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR/MuyuUsbHostBoard.h"

# 1. ADSP / PMIC GLINK / UCSI engine test (C12 sources + C++20 test harness)
ADSP_OBJS=()
for csrc in FatVolume.c QcomGlink.c QcomMdt.c QcomQmp.c QcomRpmh.c QcomSmem.c QcomSmp2p.c; do
  obj="$TMP_DIR/${csrc%.c}.o"
  "$CC" "${CFLAGS[@]}" \
    -I"$ADSP" \
    -I"$HOST_DIR/PianoUsbHost" \
    -I"$ROOT/drivers/common/include" \
    -c "$ADSP/$csrc" -o "$obj"
  ADSP_OBJS+=("$obj")
done

"$CXX" "${CXXFLAGS[@]}" \
  -I"$ADSP" \
  -I"$ROOT/drivers/soc/power" \
  -I"$ROOT/drivers/common/include" \
  "$HOST_DIR/tests/pmic_glink_ucsi_host.cpp" "${ADSP_OBJS[@]}" \
  -o "$TMP_DIR/pmic_glink_ucsi_host"
"$TMP_DIR/pmic_glink_ucsi_host"

run_cxx_test() {
  local name="$1"
  local src="$2"
  shift 2
  "$CXX" "${CXXFLAGS[@]}" "$@" "$src" -o "$TMP_DIR/$name"
  "$TMP_DIR/$name"
}

COMMON_CXX_INCS=(
  -I"$ADSP"
  -I"$HOST_DIR/PianoUsbHost"
  -I"$HOST_DIR/PianoDwc3"
  -I"$ROOT/drivers/common/include"
  -I"$ROOT/drivers/common/smmu"
  -I"$TMP_DIR"
)

run_cxx_test smmu_identity_host "$HOST_DIR/PianoUsbHost/tests/smmu_identity_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test standalone_policy_host "$HOST_DIR/PianoUsbHost/tests/standalone_policy_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test ucsi_host "$HOST_DIR/PianoUsbHost/tests/ucsi_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test ncm_lab_host "$HOST_DIR/PianoUsbHost/tests/ncm_lab_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test usbhost_host "$HOST_DIR/PianoUsbHost/tests/usbhost_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test xhcihost_host "$HOST_DIR/PianoUsbHost/tests/xhcihost_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test hub_resume_host "$HOST_DIR/PianoUsbHost/tests/hub_resume_host.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test test_xhci_peripherals_power_host "$HOST_DIR/PianoUsbHost/tests/test_xhci_peripherals_power_host.cpp" \
  "${COMMON_CXX_INCS[@]}"

run_cxx_test reg64_host "$HOST_DIR/PianoXhciHost/tests/reg64_host.cpp" \
  -I"$HOST_DIR/PianoXhciHost"

run_cxx_test cliffs_usb "$HOST_DIR/tests/cliffs_usb.cpp" "${COMMON_CXX_INCS[@]}"
run_cxx_test dock_power "$HOST_DIR/tests/dock_power.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test host_trace "$HOST_DIR/tests/host_trace.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test lifecycle "$HOST_DIR/tests/lifecycle.cpp" \
  "${COMMON_CXX_INCS[@]}"
run_cxx_test nub_interrupt "$HOST_DIR/tests/nub_interrupt.cpp" \
  "${COMMON_CXX_INCS[@]}"

python3 "$HOST_DIR/tooling/k27/xhci-abi.py" self-test
python3 "$HOST_DIR/tests/isochronous_completion.py" --self-test

echo "14 C++ host tests + xhci-abi self-test + isochronous_completion self-test PASSED"
