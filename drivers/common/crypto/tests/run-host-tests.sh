#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
tests="$root/drivers/common/crypto/tests"
compiler=${CXX:-clang++}
out=$(mktemp -d "${TMPDIR:-/tmp}/native-aes-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
"$compiler" -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-unused-private-field \
  -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
  -I"$tests/mocks" -I"$root/drivers/common/crypto" \
  "$tests/native_aes_host.cpp" -o "$out/native_aes_host"
"$out/native_aes_host"
