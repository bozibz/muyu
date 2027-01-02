#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan/UBSan host tests for userland/camera-extension and offline ObjC compile/link verification.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
EXT_DIR="$ROOT/userland/camera-extension"
DRV_DIR="$ROOT/drivers/soc/camera"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-camext-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"
CC="${CC:-clang}"
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)

echo "Running Camera Extension offline tests from $ROOT..."
suite="${MUYU_CAMERA_SUITE:-all}"

"$CXX" "${CXXFLAGS[@]}" -I"$EXT_DIR" -I"$DRV_DIR" \
    "$EXT_DIR/tests/camera_extension_host.cpp" -o "$TMP_DIR/camera_extension_host"
"$TMP_DIR/camera_extension_host" "$suite"

# Exercise both the production dispatch strips and the scalar fallback on macOS.
if [[ "$(uname -s)" == Darwin ]]; then
    "$CXX" "${CXXFLAGS[@]}" -DMUYU_ISP_SINGLE_THREAD=1 -I"$EXT_DIR" -I"$DRV_DIR" \
        "$EXT_DIR/tests/camera_extension_host.cpp" -o "$TMP_DIR/camera_serial"
    "$TMP_DIR/camera_serial" "$suite"
fi

# Offline compile + link verification of MuyuCameraExtension.m when macOS SDK is present.
if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        "$CC" -ObjC -isysroot "$SDK" -O2 -Wall -Wextra -Werror -fobjc-arc -fblocks \
            -I"$EXT_DIR" -I"$DRV_DIR" \
            -c "$EXT_DIR/MuyuCameraExtension.m" -o "$TMP_DIR/MuyuCameraExtension.o"
        "$CC" -isysroot "$SDK" "$TMP_DIR/MuyuCameraExtension.o" \
            -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
            -framework Foundation -framework CoreFoundation -framework IOKit \
            -o "$TMP_DIR/MuyuCameraExtension"
        echo "MuyuCameraExtension.m offline compile+link: PASS"
    fi
fi

echo "Camera Extension host tests PASSED"
