#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, test (ASan+UBSan), sign (16K default for mixed16k), and stage muyu-pen CLI + MuyuPenDaemon.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/userland/stylus"
OUT="${OUT_DIR:-$ROOT/out/muyu-stylus}"
STAGE="$OUT/install"
CLI_BIN="$STAGE/usr/local/bin/muyu-pen"
DAEMON_BIN="$STAGE/usr/local/libexec/MuyuPenDaemon"
PLIST="$STAGE/Library/LaunchAgents/org.muyu.pen.plist"
PAGESIZE="${PAGESIZE:-${MUYU_PAGE_SIZE:-16384}}"

if [[ -n "${CC:-}" ]]; then
  read -r -a CC_BIN <<<"$CC"
else
  CC_BIN=(xcrun clang)
fi

rm -rf "$OUT"
mkdir -p "$OUT/tests" "$(dirname "$CLI_BIN")" "$(dirname "$DAEMON_BIN")" "$(dirname "$PLIST")"

echo "Running muyu-stylus strict C11 + ASan/UBSan host tests..."
"${CC_BIN[@]}" -std=c11 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -I "$SRC" "$SRC/tests/pen_session_host.c" -o "$OUT/tests/pen_session_host"
"$OUT/tests/pen_session_host"

plutil -lint "$SRC/org.muyu.pen.plist" >/dev/null

if [[ "${TEST_ONLY:-0}" == "1" ]]; then
  echo "TEST_ONLY=1: skipping binary build."
  exit 0
fi

SDK="${SDK:-$(xcrun --sdk macosx --show-sdk-path)}"

# 1. Build muyu-pen CLI (arm64e C11)
"${CC_BIN[@]}" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
  -std=c11 -Wall -Wextra -Werror -O2 \
  -I "$SRC" "$SRC/muyu-pen.c" \
  -framework CoreFoundation -framework IOKit \
  -o "$CLI_BIN"

# 2. Build MuyuPenDaemon (arm64e Objective-C ARC)
"${CC_BIN[@]}" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
  -Wall -Wextra -Werror -O2 -fobjc-arc -fblocks \
  -I "$SRC" "$SRC/MuyuPenDaemon.m" \
  -framework AppKit -framework CoreBluetooth -framework CoreFoundation \
  -framework CoreGraphics -framework Foundation -framework IOKit \
  -o "$DAEMON_BIN"

for bin_id in "$CLI_BIN:org.muyu.pen.cli" "$DAEMON_BIN:org.muyu.pen"; do
  BIN="${bin_id%%:*}"
  IDENT="${bin_id##*:}"
  ARCHS="$(lipo -archs "$BIN")"
  if [[ "$ARCHS" != "arm64e" ]]; then
    echo "Error: expected thin arm64e binary for $BIN, got: $ARCHS" >&2
    exit 1
  fi
  codesign --force --sign - --timestamp=none --pagesize "$PAGESIZE" --identifier "$IDENT" "$BIN"
  codesign --verify --strict "$BIN"
  SIG_INFO="$(codesign -dvvvv "$BIN" 2>&1)"
  grep -q "Page size=$PAGESIZE" <<<"$SIG_INFO" || {
    echo "Error: expected Page size=$PAGESIZE on $BIN" >&2
    echo "$SIG_INFO" >&2
    exit 1
  }
  chmod 0755 "$BIN"
done

cp "$SRC/org.muyu.pen.plist" "$PLIST"
chmod 0644 "$PLIST"
plutil -lint "$PLIST" >/dev/null

CLI_SHA="$(shasum -a 256 "$CLI_BIN" | awk '{print $1}')"
DAEMON_SHA="$(shasum -a 256 "$DAEMON_BIN" | awk '{print $1}')"
PLIST_SHA="$(shasum -a 256 "$PLIST" | awk '{print $1}')"

python3 - "$OUT/build.json" "$PAGESIZE" "$CLI_SHA" "$DAEMON_SHA" "$PLIST_SHA" <<'PY'
import json, pathlib, sys
out, pagesize, cli_sha, daemon_sha, plist_sha = sys.argv[1:6]
pathlib.Path(out).write_text(json.dumps({
    "name": "muyu-stylus",
    "identifier": "org.muyu.pen",
    "arch": "arm64e",
    "min_os": "14.0",
    "pagesize": int(pagesize),
    "files": {
        "usr/local/bin/muyu-pen": cli_sha,
        "usr/local/libexec/MuyuPenDaemon": daemon_sha,
        "Library/LaunchAgents/org.muyu.pen.plist": plist_sha,
    },
}, indent=2) + "\n", encoding="utf-8")
PY

echo "muyu-stylus built: $CLI_BIN + $DAEMON_BIN (pagesize=$PAGESIZE)"
