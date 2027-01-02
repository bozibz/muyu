#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
umask 077
ulimit -c 0
here="$(cd -- "$(dirname -- "$0")" && pwd)"
out="$(mktemp -d "${TMPDIR:-/tmp}/muyu-voice.XXXXXXXX")"
trap 'rm -rf -- "$out"' EXIT
export TMPDIR="$out" CLANG_MODULE_CACHE_PATH="$out/modules"
"${CXX:-clang++}" -std=c++20 -O2 -Wall -Wextra -Werror "$here/main.cpp" -o "$out/replay"
"$out/replay" "$@"
