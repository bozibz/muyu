#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run ASan/UBSan host unit tests and offline arm64e compile+link check for userland/abi-probe/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
ABI_DIR="$ROOT/userland/abi-probe"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-abi-probe-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CC="${CC:-clang}"
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$ABI_DIR" "$ABI_DIR/tests/abi_probe_host.c" -o "$TMP_DIR/abi_probe_host"
"$TMP_DIR/abi_probe_host"

if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" \
            -std=c11 -O2 -Wall -Wextra -Werror \
            -I"$ABI_DIR" "$ABI_DIR/muyu-abi-probe.c" \
            -framework IOKit -framework CoreFoundation \
            -o "$TMP_DIR/muyu-abi-probe"
        echo "muyu-abi-probe arm64e offline compile+link: PASS"
    fi
fi

echo "userland/abi-probe host tests: ALL PASSED"
