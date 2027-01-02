#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build arm64e ad-hoc-signed auto-window-drag binary for macOS target testing.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$DIR/out/auto-window-drag}"
mkdir -p "$(dirname "$OUT")"
clang -arch arm64e -fobjc-arc -O2 -framework Cocoa -framework QuartzCore \
    "$DIR/auto-window-drag.m" -o "$OUT"
codesign --force --sign - --pagesize 4096 "$OUT" >/dev/null
shasum -a 256 "$OUT"
