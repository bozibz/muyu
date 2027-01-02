#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install only the Muyu ANE bridge. This script never disables com.apple.aned.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN_SRC="${MUYU_ANED_BIN:-$ROOT/../../out/cdsp-npu-arm64e/muyu-aned}"
PLIST_SRC="${MUYU_ANED_PLIST:-$ROOT/org.muyu.aned.plist}"
DEST_ROOT="${MUYU_ANED_ROOT:-/Library/Application Support/Muyu}"
BIN_DST="$DEST_ROOT/bin/muyu-aned"
PLIST_DST="$DEST_ROOT/LaunchDaemons/org.muyu.aned.plist"
LABEL="org.muyu.aned"

[[ -x "$BIN_SRC" ]] || { echo "missing executable: $BIN_SRC" >&2; exit 1; }
[[ -f "$PLIST_SRC" ]] || { echo "missing plist: $PLIST_SRC" >&2; exit 1; }
plutil -lint "$PLIST_SRC" >/dev/null
codesign --verify --strict "$BIN_SRC"

install -d -m 0755 "$DEST_ROOT/bin" "$DEST_ROOT/LaunchDaemons"
install -m 0755 "$BIN_SRC" "$BIN_DST"
install -m 0644 "$PLIST_SRC" "$PLIST_DST"

if [[ "${MUYU_ANED_SKIP_LAUNCHCTL:-0}" != 1 ]] && command -v launchctl >/dev/null 2>&1; then
  launchctl bootout "system/$LABEL" >/dev/null 2>&1 || true
  launchctl bootstrap system "$PLIST_DST"
  launchctl enable "system/$LABEL" >/dev/null 2>&1 || true
fi
echo "installed $LABEL without modifying com.apple.aned"
