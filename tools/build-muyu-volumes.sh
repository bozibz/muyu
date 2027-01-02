#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

REPO="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
INPUTS="${MUYU_INPUTS:-$HOME/muyu-inputs}"
OUTPUT="${MUYU_BUILD:-$HOME/muyu-build}"
RECIPE="${MUYU_RECIPE:-$INPUTS/muyu-desktop-recipe.toml}"

echo "==> Requesting sudo for native macOS APFS volume assembly (newfs_apfs/mount_apfs)..."
sudo -v
# Keep sudo timestamp alive until this script exits.
( while true; do sleep 45; sudo -n true 2>/dev/null || exit 0; done ) &
KEEPALIVE_PID=$!
trap 'kill "$KEEPALIVE_PID" 2>/dev/null || true' EXIT

echo "==> Assembling macOS 27.3 (26C5035r) root.img + scratch-data.img + apple.trustcache..."
python3 "$REPO/tools/build-support/volumes.py" \
  --inputs "$INPUTS" \
  --output "$OUTPUT" \
  --recipe "$RECIPE" \
  --data-mib 2048

echo "==> Done! Outputs:"
ls -lh "$OUTPUT/volumes/root.img" "$OUTPUT/volumes/scratch-data.img" "$OUTPUT/volumes/apple.trustcache"
