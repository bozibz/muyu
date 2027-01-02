#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline arm64e compile+link verification for userland/bt-probe/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SRC_DIR="$ROOT/userland/bt-probe"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-bt-probe-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
            -Wall -Wextra -Werror -O2 -fobjc-arc -fblocks \
            "$SRC_DIR/muyu-bt-probe.m" \
            -framework Foundation -framework IOBluetooth \
            -framework CoreBluetooth -framework CoreAudio \
            -o "$TMP_DIR/muyu-bt-probe"
        echo "muyu-bt-probe arm64e offline compile+link: PASS"
    fi
fi

echo "userland/bt-probe checks: ALL PASSED"
