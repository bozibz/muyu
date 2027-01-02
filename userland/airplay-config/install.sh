#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install the 9-key deadlock-free AirPlay software-encoder preferences into /Library/Preferences.
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
DEST_ROOT="${DEST_ROOT:-}"
PREF_DIR="${DEST_ROOT}/Library/Preferences"

mkdir -p "$PREF_DIR"
for f in com.apple.airplay.plist com.apple.coremedia.plist; do
    if [ -z "$DEST_ROOT" ]; then
        install -o root -g wheel -m 0644 "$SCRIPT_DIR/$f" "$PREF_DIR/$f"
    else
        install -m 0644 "$SCRIPT_DIR/$f" "$PREF_DIR/$f"
    fi
done

echo "Installed AirPlay preferences into $PREF_DIR"
if [ -z "$DEST_ROOT" ]; then
    echo "Reboot required: APSHasUDPMirroringSenderSupport caches its value via dispatch_once inside AirPlayXPCHelper."
fi
