#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Plist lint and offline arm64e compile+link verification for userland/metal-probe/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SRC_DIR="$ROOT/userland/metal-probe"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-metal-probe-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

"${CXX:-clang++}" -std=c++20 -Wall -Wextra -Werror -pthread -O2 "$SRC_DIR/tests/workloads_host.cpp" -o "$TMP_DIR/workloads"
"$TMP_DIR/workloads"
"${CXX:-clang++}" -std=c++20 -Wall -Wextra -Werror -O2 "$SRC_DIR/tests/varying_host.cpp" -o "$TMP_DIR/varying"
"$TMP_DIR/varying"
python3 -B "$SRC_DIR/tests/check_workloads.py"
python3 -B "$SRC_DIR/tests/check_bus.py"
python3 -B "$SRC_DIR/tests/check_web.py"
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror "$SRC_DIR/tests/hvcc_host.c" -o "$TMP_DIR/hvcc_host"
"$TMP_DIR/hvcc_host"

if command -v plutil >/dev/null 2>&1; then
    plutil -lint "$SRC_DIR/org.muyu.metal-probe.plist"
fi

CC="${CC:-clang}"
if command -v xcrun >/dev/null 2>&1; then
    SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    if [[ -n "$SDK" && -d "$SDK" ]]; then
        CC="$CC" SDK="$SDK" MUYU_PROBE_WEB=1 python3 -B "$SRC_DIR/build.py" "$TMP_DIR"
        codesign --verify --strict "$TMP_DIR/install/Library/PrivilegedHelperTools/muyu-metal-probe"
        echo "muyu-metal-probe arm64e offline compile+link: PASS"
    fi
fi

echo "userland/metal-probe checks: ALL PASSED"
