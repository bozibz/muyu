#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build a short-lived host tool. The executable never opens a live input source.
set -euo pipefail
umask 077
ulimit -c 0
here="$(cd -- "$(dirname -- "$0")" && pwd)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/muyu-keyboard-replay.XXXXXXXX")"
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp" CLANG_MODULE_CACHE_PATH="$tmp/modules"
"${CXX:-clang++}" -std=c++20 -Wall -Wextra -Werror -O2 "$here/main.cpp" -o "$tmp/replay"
"$tmp/replay" "$@"
