#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build and ad-hoc sign Wave E3 benchmark binaries (ufs-raw-bench, video-vt-bench).
# Defaults match tools/bench/build.sh (arm64e, --pagesize 4096).
# Override with e.g. ARCH=arm64 CODESIGN_PAGESIZE=16384 ./tools/lab/bench/build-bench.sh
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${1:-$DIR/out}"
ARCH="${ARCH:-arm64e}"
PAGESIZE="${CODESIGN_PAGESIZE:-4096}"

mkdir -p "$OUT_DIR"

clang -arch "$ARCH" -O2 -Wall -Wextra \
    "$DIR/ufs-raw-bench.c" -o "$OUT_DIR/ufs-raw-bench"
codesign --force --sign - --pagesize "$PAGESIZE" "$OUT_DIR/ufs-raw-bench" >/dev/null
shasum -a 256 "$OUT_DIR/ufs-raw-bench"

clang -arch "$ARCH" -fobjc-arc -O2 -Wall -Wextra \
    -framework Foundation -framework VideoToolbox -framework CoreVideo \
    -framework CoreMedia -framework IOKit -framework IOSurface \
    "$DIR/video-vt-bench.m" -o "$OUT_DIR/video-vt-bench"
codesign --force --sign - --pagesize "$PAGESIZE" "$OUT_DIR/video-vt-bench" >/dev/null
shasum -a 256 "$OUT_DIR/video-vt-bench"
