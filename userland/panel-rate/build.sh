#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, test (ASan+UBSan), sign (16K default for mixed16k), and stage muyu-panel-rate.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/userland/panel-rate"
OUT="${OUT_DIR:-$ROOT/out/muyu-panel-rate}"
STAGE="$OUT/install"
BIN="$STAGE/usr/local/libexec/muyu-panel-rate"
PLIST="$STAGE/Library/LaunchAgents/org.muyu.panel-rate.plist"
PAGESIZE="${PAGESIZE:-${MUYU_PAGE_SIZE:-16384}}"
IDENTIFIER="org.muyu.panel-rate"

if [[ -n "${CC:-}" ]]; then
  read -r -a CC_BIN <<<"$CC"
else
  CC_BIN=(xcrun clang)
fi

rm -rf "$OUT"
mkdir -p "$OUT/tests" "$(dirname "$BIN")" "$(dirname "$PLIST")"

echo "Running muyu-panel-rate strict C11 + ASan/UBSan host tests..."
"${CC_BIN[@]}" -std=c11 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -I "$SRC" "$SRC/tests/panel_rate_host.c" -o "$OUT/tests/panel_rate_host"
"$OUT/tests/panel_rate_host"

plutil -lint "$SRC/org.muyu.panel-rate.plist" >/dev/null

if [[ "${TEST_ONLY:-0}" == "1" ]]; then
  echo "TEST_ONLY=1: skipping binary build."
  exit 0
fi

SDK="${SDK:-$(xcrun --sdk macosx --show-sdk-path)}"
"${CC_BIN[@]}" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
  -std=c11 -Wall -Wextra -Werror -O2 \
  -I "$SRC" "$SRC/muyu-panel-rate.c" \
  -framework ApplicationServices -framework ColorSync -framework CoreFoundation \
  -framework CoreGraphics -framework IOKit \
  -o "$BIN"

ARCHS="$(lipo -archs "$BIN")"
if [[ "$ARCHS" != "arm64e" ]]; then
  echo "Error: expected thin arm64e binary, got: $ARCHS" >&2
  exit 1
fi

codesign --force --sign - --timestamp=none --pagesize "$PAGESIZE" --identifier "$IDENTIFIER" "$BIN"
codesign --verify --strict "$BIN"
SIG_INFO="$(codesign -dvvvv "$BIN" 2>&1)"
grep -q "Page size=$PAGESIZE" <<<"$SIG_INFO" || {
  echo "Error: expected Page size=$PAGESIZE on $BIN" >&2
  echo "$SIG_INFO" >&2
  exit 1
}
CDHASH="$(sed -n 's/^CDHash=\([0-9a-f]*\)$/\1/p' <<<"$SIG_INFO" | head -1)"
[[ -n "$CDHASH" ]] || { echo "Error: missing CDHash" >&2; exit 1; }
chmod 0755 "$BIN"

cp "$SRC/org.muyu.panel-rate.plist" "$PLIST"
chmod 0644 "$PLIST"
plutil -lint "$PLIST" >/dev/null

BIN_SHA="$(shasum -a 256 "$BIN" | awk '{print $1}')"
PLIST_SHA="$(shasum -a 256 "$PLIST" | awk '{print $1}')"

python3 - "$OUT/build.json" "$PAGESIZE" "$CDHASH" "$BIN_SHA" "$PLIST_SHA" <<'PY'
import json, pathlib, sys
out, pagesize, cdhash, bin_sha, plist_sha = sys.argv[1:6]
pathlib.Path(out).write_text(json.dumps({
    "name": "muyu-panel-rate",
    "identifier": "org.muyu.panel-rate",
    "arch": "arm64e",
    "min_os": "14.0",
    "pagesize": int(pagesize),
    "cdhash": cdhash,
    "files": {
        "usr/local/libexec/muyu-panel-rate": bin_sha,
        "Library/LaunchAgents/org.muyu.panel-rate.plist": plist_sha,
    },
}, indent=2) + "\n", encoding="utf-8")
PY

echo "muyu-panel-rate built: $BIN (pagesize=$PAGESIZE, CDHash=$CDHASH)"
