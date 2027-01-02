#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run board-header validation and ASan + UBSan host unit tests for muyu MuyuBacklight.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
BL_DIR="$ROOT/drivers/board/muyu/backlight"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-backlight-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"
PYTHON="${PYTHON:-python3}"

echo "Running MuyuBacklight board-header and ASan/UBSan host tests from $ROOT..."

"$PYTHON" -m py_compile "$BL_DIR/board-header.py"
"$PYTHON" "$BL_DIR/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR/MuyuBacklightBoard.h"

"$PYTHON" - "$BL_DIR/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR" <<'PY'
import pathlib, subprocess, sys
script, board_toml, tmp_dir = sys.argv[1:4]
text = pathlib.Path(board_toml).read_text()

for name, old, new in (
    ("reserved_gpio", "i2c_pins = [[52, 53], [176, 177]]", "i2c_pins = [[8, 53], [176, 177]]"),
    ("dup_gpio", "i2c_pins = [[52, 53], [176, 177]]", "i2c_pins = [[52, 52], [176, 177]]"),
    ("bad_addr", "address = 0x11", "address = 0x02"),
):
    bad = pathlib.Path(tmp_dir) / f"{name}.toml"
    bad.write_text(text.replace(old, new, 1))
    r = subprocess.run([sys.executable, script, str(bad), str(pathlib.Path(tmp_dir) / f"{name}.h")],
                       capture_output=True, text=True)
    assert r.returncode != 0, f"expected failure for {name}"
print("board-header.py validation: passed")
PY

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -I"$TMP_DIR" \
  -I"$BL_DIR" \
  "$BL_DIR/tests/backlight_host.cpp" \
  -o "$TMP_DIR/backlight_host"

"$TMP_DIR/backlight_host"
