#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Idempotently retire a stale macos_data /Library/GPUBundles/NativeAdrenoMetalV2.bundle
# that would otherwise shadow /System/Library/Extensions/NativeAdrenoMetalV2.bundle (Plan A).
#
# Safety guards:
#   - Refuses to act unless <sys-root>/System/Library/Extensions/NativeAdrenoMetalV2.bundle exists,
#     so a host/device is never left without a Metal plugin.
#   - Refuses symlinks so untrusted links cannot redirect the move.
#   - Moves rather than deletes into .legacy-gpubundles-<timestamp>/ and logs every action.
#
# Usage:
#   retire-legacy-gpubundles.sh [--data-root <dir>] [--sys-root <dir>] [--dry-run]
set -eu

DATA_ROOT="/"
SYS_ROOT="/"
DRY_RUN=0

while [ $# -gt 0 ]; do
    case "$1" in
        --data-root) DATA_ROOT="$2"; shift 2 ;;
        --sys-root) SYS_ROOT="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        *) echo "ERROR: unknown argument: $1" >&2; exit 2 ;;
    esac
done

DATA_ROOT="${DATA_ROOT%/}"
SYS_ROOT="${SYS_ROOT%/}"
[ -z "$DATA_ROOT" ] && DATA_ROOT="/"
[ -z "$SYS_ROOT" ] && SYS_ROOT="/"

if [ "$SYS_ROOT" = "/" ]; then
    SLE_BUNDLE="/System/Library/Extensions/NativeAdrenoMetalV2.bundle"
else
    SLE_BUNDLE="$SYS_ROOT/System/Library/Extensions/NativeAdrenoMetalV2.bundle"
fi

if [ "$DATA_ROOT" = "/" ]; then
    GPU_DIR="/Library/GPUBundles"
else
    GPU_DIR="$DATA_ROOT/Library/GPUBundles"
fi

if [ ! -d "$SLE_BUNDLE" ]; then
    echo "retire-legacy-gpubundles: SKIP (missing $SLE_BUNDLE; keeping legacy bundle untouched)"
    exit 0
fi

LEGACY_BUNDLE="$GPU_DIR/NativeAdrenoMetalV2.bundle"
LEGACY_MARKER="$GPU_DIR/NativeAdrenoMetalV2.publish"

if [ ! -e "$LEGACY_BUNDLE" ] && [ ! -L "$LEGACY_BUNDLE" ] && \
   [ ! -e "$LEGACY_MARKER" ] && [ ! -L "$LEGACY_MARKER" ]; then
    echo "retire-legacy-gpubundles: OK (no legacy bundle under $GPU_DIR)"
    exit 0
fi

for item in "$LEGACY_BUNDLE" "$LEGACY_MARKER"; do
    if [ -L "$item" ]; then
        echo "ERROR: refusing to move symlink: $item" >&2
        exit 1
    fi
done

TS="$(date -u +%Y%m%dT%H%M%SZ)"
DEST="$GPU_DIR/.legacy-gpubundles-$TS"
if [ -e "$DEST" ]; then
    DEST="${DEST}-$$"
fi

if [ "$DRY_RUN" = "1" ]; then
    echo "retire-legacy-gpubundles: DRY-RUN would move legacy entries from $GPU_DIR to $DEST"
    exit 0
fi

mkdir -p "$DEST"
for item in "$LEGACY_BUNDLE" "$LEGACY_MARKER"; do
    if [ -e "$item" ]; then
        mv "$item" "$DEST/"
        echo "retire-legacy-gpubundles: MOVED $item -> $DEST/$(basename "$item")"
    fi
done
echo "retire-legacy-gpubundles: DONE (retired to $DEST)"
