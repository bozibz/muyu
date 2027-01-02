#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run board-header validation and ASan + UBSan host unit tests for muyu PianoInput.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
INPUT_DIR="$ROOT/drivers/board/muyu/input"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-input-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"
PYTHON="${PYTHON:-python3}"

echo "Running PianoInput board-header and ASan/UBSan host tests from $ROOT..."

"$PYTHON" -m py_compile "$INPUT_DIR/board-header.py"
"$PYTHON" "$INPUT_DIR/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR/MuyuInputBoard.h"

# Negative validation checks for board-header.py (overlapping bits and unaligned SPMI base).
"$PYTHON" - "$INPUT_DIR/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR" <<'PY'
import pathlib, subprocess, sys
script, board_toml, tmp_dir = sys.argv[1:4]
text = pathlib.Path(board_toml).read_text()

bad_overlap = pathlib.Path(tmp_dir) / "bad_overlap.toml"
bad_overlap.write_text(text.replace("pon_vol_down_bit = 0x40", "pon_vol_down_bit = 0x80"))
r1 = subprocess.run([sys.executable, script, str(bad_overlap), str(pathlib.Path(tmp_dir) / "out1.h")],
                    capture_output=True, text=True)
assert r1.returncode != 0, "expected overlap error"

bad_align = pathlib.Path(tmp_dir) / "bad_align.toml"
bad_align.write_text(text.replace("core = 0x0c400000", "core = 0x0c400004"))
r2 = subprocess.run([sys.executable, script, str(bad_align), str(pathlib.Path(tmp_dir) / "out2.h")],
                    capture_output=True, text=True)
assert r2.returncode != 0, "expected alignment error"
print("board-header.py validation: passed")
PY

"$CXX" -std=c++20 -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -DMUYU_INPUT_BOARD=1 \
  -DMUYU_INPUT_SOURCE="\"$INPUT_DIR/PianoInput.cpp\"" \
  -I"$TMP_DIR" \
  -I"$INPUT_DIR" \
  -I"$ROOT/drivers/common/include" \
  -I"$ROOT/drivers/soc/display/common" \
  "$INPUT_DIR/tests/buttons_host.cpp" \
  -o "$TMP_DIR/buttons_host"

"$TMP_DIR/buttons_host"
