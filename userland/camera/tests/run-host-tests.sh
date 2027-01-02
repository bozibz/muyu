#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan/UBSan host unit tests and offline arm64e compile+link check for userland/camera/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
CAM_DIR="$ROOT/userland/camera"
DRV_DIR="$ROOT/drivers/soc/camera"
EXT_DIR="$ROOT/userland/camera-extension"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-camera-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$CAM_DIR" -I"$EXT_DIR" -I"$DRV_DIR" \
    "$CAM_DIR/tests/camera_cli_host.c" -lm -o "$TMP_DIR/camera_cli_host"
"$TMP_DIR/camera_cli_host"

if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
            -O2 -Wall -Wextra -Werror -fobjc-arc -fblocks \
            -I"$CAM_DIR" -I"$EXT_DIR" -I"$DRV_DIR" \
            "$CAM_DIR/CameraClient.m" "$CAM_DIR/main.m" \
            -framework AppKit -framework Foundation -framework CoreFoundation \
            -framework CoreGraphics -framework IOKit \
            -o "$TMP_DIR/muyu-camera"
        echo "muyu-camera arm64e offline compile+link: PASS"
    fi
fi

echo "userland/camera host tests: ALL PASSED"
