#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Use an already-built local TurnipMetal compiler. No downloads.
set -euo pipefail
build="$(cd "${1:?path to the local Metal build}" && pwd -P)"
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed '1,/R"msl(/d; /)msl";/,$d' ../driver/MuyuProjectionShader.h > "$tmp/projection.metal"
xcrun metal -std=metal3.0 -c "$tmp/projection.metal" -o "$tmp/projection.air"
xcrun metallib "$tmp/projection.air" -o "$tmp/projection.metallib"
xcrun clang++ -target arm64e-apple-macos26.0 -std=c++20 -O2 -DNDEBUG -fno-rtti \
    @"$build/metal-backend/compiler/flags" -isystem"$build/llvm/llvm/include" \
    -isystem"$build/llvm-arm64e/include" compile_projection.mm "$build"/metal-compiler/objects/*.o \
    "$build/metal-backend/compiler/libturnip.a" "$build"/llvm-arm64e/lib/libLLVM*.a \
    -lz -Wl,-dead_strip -o "$tmp/test"
"$tmp/test" "$tmp/projection.air"
