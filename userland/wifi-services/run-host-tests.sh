#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host-only syntax, plist, ASan/UBSan unit tests, and offline arm64e compile checks
# for userland/wifi-services/ (piano-wifi-supplicant, muyu-wifi-controls,
# muyu-wifi-join, muyu-airportd-kick).

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SUPP_DIR="$SCRIPT_DIR/piano-wifi-supplicant"
CTRL_DIR="$SCRIPT_DIR/muyu-wifi-controls"
JOIN_DIR="$SCRIPT_DIR/muyu-wifi-join"
KICK_DIR="$SCRIPT_DIR/muyu-airportd-kick"

sh -n "$SCRIPT_DIR/run-host-tests.sh"
sh -n "$KICK_DIR/muyu-airportd-kick.sh"

if command -v plutil >/dev/null 2>&1; then
  for plist in \
    "$SUPP_DIR"/*.plist \
    "$CTRL_DIR"/*.plist \
    "$JOIN_DIR"/*.plist \
    "$KICK_DIR"/*.plist; do
    [ -f "$plist" ] && plutil -lint "$plist"
  done
fi

CC_BIN=${CC:-clang}
TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/muyu-wifi-services-tests.XXXXXX")
trap 'rm -rf "$TMP_DIR"' EXIT

SAN_FLAGS="-std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"

"$CC_BIN" $SAN_FLAGS "$SUPP_DIR/tests/sae_host.c" -o "$TMP_DIR/sae_host"
"$TMP_DIR/sae_host"

"$CC_BIN" $SAN_FLAGS "$CTRL_DIR/tests/desktop_gate_host.c" -o "$TMP_DIR/desktop_gate_host"
"$TMP_DIR/desktop_gate_host"

"$CC_BIN" $SAN_FLAGS "$JOIN_DIR/tests/boot_join_host.c" -o "$TMP_DIR/boot_join_host"
"$TMP_DIR/boot_join_host"

if command -v xcrun >/dev/null 2>&1; then
  SDK=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)
  if [ -n "$SDK" ] && [ -d "$SDK" ]; then
    "$CC_BIN" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
      -std=c11 -O2 -Wall -Wextra -Werror \
      "$CTRL_DIR/muyu-wifi-controls.c" \
      -framework CoreFoundation -framework IOKit -framework SystemConfiguration \
      -o "$TMP_DIR/muyu-wifi-controls"
    "$CC_BIN" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
      -O2 -Wall -Wextra -Werror -fobjc-arc -fblocks \
      "$JOIN_DIR/muyu-wifi-join.m" \
      -framework Foundation -framework CoreFoundation -framework IOKit \
      -framework CoreWLAN -framework Security -framework CoreLocation \
      -o "$TMP_DIR/muyu-wifi-join"
    echo "muyu-wifi-controls + muyu-wifi-join arm64e offline compile+link: PASS"
  fi
fi

echo "userland/wifi-services host checks: ALL PASSED"
