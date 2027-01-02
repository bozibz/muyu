#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile only the offline decoder. No daemon, app bundle or hardware access.
set -eu
umask 077
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
touch="$here/../../drivers/board/muyu/touch"
work=$(mktemp -d "${TMPDIR:-/tmp}/muyu-pen-replay.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 2' HUP INT TERM
export TMPDIR="$work" CLANG_MODULE_CACHE_PATH="$work/modules"
for module in NvtProtocol NvtTouchCore; do
    "${CC:-cc}" -std=c11 -O2 -c "$touch/$module.c" -o "$work/$module.o"
done
"${CXX:-c++}" -std=c++20 -O2 "$here/replay/main.cpp" "$work/NvtProtocol.o" "$work/NvtTouchCore.o" \
    -o "$work/replay"
"$work/replay" "$@"
