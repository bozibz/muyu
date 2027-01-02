#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

DEST_ROOT="${MUYU_ANED_ROOT:-/Library/Application Support/Muyu}"
BIN_DST="$DEST_ROOT/bin/muyu-aned"
PLIST_DST="$DEST_ROOT/LaunchDaemons/org.muyu.aned.plist"
LABEL="org.muyu.aned"

if [[ "${MUYU_ANED_SKIP_LAUNCHCTL:-0}" != 1 ]] && command -v launchctl >/dev/null 2>&1; then
  launchctl bootout "system/$LABEL" >/dev/null 2>&1 || true
fi
rm -f "$PLIST_DST" "$BIN_DST"
echo "rolled back $LABEL; com.apple.aned was not modified"
