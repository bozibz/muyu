#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan/UBSan host tests and offline arm64e compile+link check for userland/gop-shot/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
GOP_DIR="$ROOT/userland/gop-shot"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-gop-shot-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$GOP_DIR" "$GOP_DIR/tests/gop_shot_host.c" -o "$TMP_DIR/gop_shot_host"
"$TMP_DIR/gop_shot_host"

if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
            -D_DARWIN_C_SOURCE -O2 -Wall -Wextra -Werror -fobjc-arc \
            -I"$GOP_DIR" "$GOP_DIR/gop-shot.c" "$GOP_DIR/Decompress.m" \
            -framework CoreFoundation -framework CoreGraphics -framework ImageIO \
            -framework Foundation -framework Metal \
            -o "$TMP_DIR/gop-shot"
        echo "gop-shot arm64e offline compile+link: PASS"
    fi
fi

echo "userland/gop-shot host tests: ALL PASSED"
