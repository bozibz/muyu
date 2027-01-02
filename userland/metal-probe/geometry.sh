#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build on an Apple Silicon host. Run the signed binary only when explicitly
# requested on the test tablet with the geometry-enabled bundle already loaded.
set -eu
umask 077
case "${1-}" in
    build)
        [ "$#" = 2 ] || exit 2
        src=$(dirname "$0")/a735-geometry.mm
        mkdir -p "$2"
        target=$2/a735-geometry
        xcrun clang++ -DMUYU_GEOMETRY_STANDALONE -std=c++20 -Wall -Wextra -Werror -O2 -fobjc-arc -fblocks \
            -target arm64e-apple-macos14.0 "$src" -framework Metal -framework Foundation -o "$target"
        codesign --force --sign - --timestamp=none --pagesize 16384 --identifier org.muyu.a735-geometry "$target"
        codesign --verify --strict "$target"
        ;;
    run)
        [ "$#" = 3 ] || exit 2
        mkdir "$3"
        i=0
        for mode in off auto auto off; do
            i=$((i+1))
            case "$2" in
                */muyu-metal-probe|muyu-metal-probe)
                    TURNIP_METAL_GEOMETRY="$mode" "$2" --geometry --run >"$3/$i-$mode.json" ;;
                *) TURNIP_METAL_GEOMETRY="$mode" "$2" --run >"$3/$i-$mode.json" ;;
            esac
        done
        ;;
    *) echo 'Usage: geometry.sh build OUTPUT_DIR | run BINARY NEW_RESULTS_DIR' >&2; exit 2 ;;
esac
