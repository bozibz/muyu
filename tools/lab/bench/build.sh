#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build arm64e ad-hoc-signed auto-window-drag binary for macOS target testing.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$DIR/out/auto-window-drag}"
exec "$DIR/../../bench/build.sh" "$OUT"
