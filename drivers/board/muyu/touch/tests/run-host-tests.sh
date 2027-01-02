#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run Xiaomi Pad 7 Pro (muyu) MuyuTouch strict C11 checks and ASan + UBSan host adversarial tests.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
TOUCH_DIR="$ROOT/drivers/board/muyu/touch"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-touch-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
C_WARN_FLAGS=(
  -std=c11 -Wall -Wextra -Werror
  -Wsign-compare -Wunused-function -Wmissing-field-initializers
  -Wincompatible-pointer-types-discards-qualifiers
)
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror -Wno-unused-function "${SANITIZE_FLAGS[@]}")

echo "Running MuyuTouch strict C11 + ASan/UBSan host tests from $ROOT..."

"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$TOUCH_DIR" -c "$TOUCH_DIR/GeniSpi.c" -o "$TMP_DIR/GeniSpi.o"
"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$TOUCH_DIR" -c "$TOUCH_DIR/NvtProtocol.c" -o "$TMP_DIR/NvtProtocol.o"
"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$TOUCH_DIR" -c "$TOUCH_DIR/NvtTouchCore.c" -o "$TMP_DIR/NvtTouchCore.o"

"$CXX" "${CXXFLAGS[@]}" -I"$TOUCH_DIR" \
  "$TOUCH_DIR/tests/muyu-touch-adversarial.cpp" \
  "$TMP_DIR/GeniSpi.o" "$TMP_DIR/NvtProtocol.o" "$TMP_DIR/NvtTouchCore.o" \
  -o "$TMP_DIR/muyu-touch-adversarial"

"$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all -I"$TOUCH_DIR" \
  "$TOUCH_DIR/tests/pen_core_host.cpp" \
  -o "$TMP_DIR/pen_core_host"

"$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all -I"$TOUCH_DIR" \
  "$TOUCH_DIR/tests/pen_events_host.cpp" \
  -o "$TMP_DIR/pen_events_host"

"$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all -I"$TOUCH_DIR" \
  "$TOUCH_DIR/tests/pen_observation_host.cpp" "$TMP_DIR/NvtProtocol.o" \
  -o "$TMP_DIR/pen_observation_host"

for suite in pen_packet_host pen_wire_host pen_android_host; do
  "$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all -I"$TOUCH_DIR" \
    "$TOUCH_DIR/tests/$suite.cpp" "$TMP_DIR/NvtProtocol.o" "$TMP_DIR/NvtTouchCore.o" \
    -o "$TMP_DIR/$suite"
done
"$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all \
  "$ROOT/userland/stylus/tests/wire/pen_force_wire_check.cpp" -o "$TMP_DIR/pen_force_wire_check"
"$CXX" "${CXXFLAGS[@]}" -fno-sanitize-recover=all -I"$TOUCH_DIR" \
  "$ROOT/userland/stylus/replay/main.cpp" "$TMP_DIR/NvtProtocol.o" "$TMP_DIR/NvtTouchCore.o" \
  -o "$TMP_DIR/pen_decode"

case "${MUYU_PEN_SUITE:-all}" in
  all|spi) ;;
  force)
    "$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -fno-sanitize-recover=all \
      -I"$ROOT/userland/stylus" "$ROOT/userland/stylus/tests/pen_session_host.c" \
      -o "$TMP_DIR/pen_session_host"
    "$TMP_DIR/pen_session_host"
    "$TMP_DIR/pen_force_wire_check"
    "$TMP_DIR/pen_wire_host" --force
    exit 0 ;;
  tilt)
    "$TMP_DIR/pen_events_host"
    "$TMP_DIR/pen_wire_host" --tilt
    exit 0 ;;
  *) echo "MUYU_PEN_SUITE must be all, spi, force or tilt" >&2; exit 2 ;;
esac

if [[ "${MUYU_PEN_ONLY:-0}" != 1 ]]; then
  FW_PATH="${1:-${MUYU_TOUCH_FW:-}}"
  if [[ -z "$FW_PATH" ]]; then
    if [[ -f "$ROOT/../muyu-inputs/vendor/novatek_nt36532_o81_fw_csot.bin" ]]; then
      FW_PATH="$ROOT/../muyu-inputs/vendor/novatek_nt36532_o81_fw_csot.bin"
    elif [[ -f "$HOME/muyu-inputs/vendor/novatek_nt36532_o81_fw_csot.bin" ]]; then
      FW_PATH="$HOME/muyu-inputs/vendor/novatek_nt36532_o81_fw_csot.bin"
    fi
  fi

  if [[ -n "$FW_PATH" ]]; then
    if [[ "${MUYU_PEN_SUITE:-all}" == spi ]]; then
      python3 -B "$TOUCH_DIR/tests/check_o81_inputs.py" --firmware "$FW_PATH"
    fi
    "$TMP_DIR/muyu-touch-adversarial" "$FW_PATH"
  else
    "$TMP_DIR/muyu-touch-adversarial"
  fi
else
  echo "MUYU_PEN_ONLY=1: running pen fixtures only, skipping the full touch firmware simulation."
fi

"$TMP_DIR/pen_core_host"
"$TMP_DIR/pen_events_host"

"$TMP_DIR/pen_observation_host"
"$TMP_DIR/pen_packet_host"
if [[ "${MUYU_PEN_SUITE:-all}" == spi ]]; then
  python3 -B "$TOUCH_DIR/tests/check_pen_replay.py" "$TMP_DIR/pen_observation_host"
  exit 0
fi
"$TMP_DIR/pen_wire_host"
"$TMP_DIR/pen_force_wire_check"
python3 -B "$ROOT/userland/stylus/replay/test_cli.py" "$TMP_DIR/pen_decode"
python3 -B "$TOUCH_DIR/tests/check_o81_inputs.py" --self-test
python3 -B "$TOUCH_DIR/tests/test_pen_android.py" "$TMP_DIR/pen_android_host" "$TMP_DIR/pen_wire_host"
python3 -B "$TOUCH_DIR/tests/check_pen_replay.py" "$TMP_DIR/pen_observation_host"
if [[ -n "${MUYU_PEN_REPLAY:-}" ]]; then
  replay_args=("$MUYU_PEN_REPLAY")
  if [[ "${MUYU_PEN_REPLAY_RAW:-0}" == 1 ]]; then
    replay_args+=(--raw)
  fi
  "$TMP_DIR/pen_observation_host" "${replay_args[@]}"
fi
