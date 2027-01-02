#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan+UBSan host tests for MuyuKeyboard.
set -euo pipefail
umask 077
ulimit -c 0

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
DIR="$ROOT/drivers/board/muyu/keyboard"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-keyboard-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
export TMPDIR="$TMP_DIR" PYTHONDONTWRITEBYTECODE=1

echo "Running MuyuKeyboard ASan+UBSan host tests..."
for src in "$DIR"/tests/*_host.cpp; do
  name="$(basename "$src" .cpp)"
  "$CXX" "${CXXFLAGS[@]}" -I"$DIR" -I"$ROOT/drivers/common/include" "$src" -o "$TMP_DIR/$name"
  "$TMP_DIR/$name"
done

for check in check_keyboard_hid check_android_keyboard check_keyboard_firmware; do
  python3 -B "$DIR/tests/$check.py" --self-test
done
"$CXX" "${CXXFLAGS[@]}" "$DIR/replay/main.cpp" -o "$TMP_DIR/keyboard_replay"
python3 -B "$DIR/replay/test_cli.py" "$TMP_DIR/keyboard_replay"
