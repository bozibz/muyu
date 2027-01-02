#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
tests="$root/drivers/common/block-io/tests"
compiler=${CXX:-clang++}
runs=${BLOCK_IO_TEST_RUNS:-3}
case "$runs" in
  ''|*[!0-9]*) echo "BLOCK_IO_TEST_RUNS must be a positive integer" >&2; exit 2 ;;
esac
[ "$runs" -gt 0 ] || { echo "BLOCK_IO_TEST_RUNS must be a positive integer" >&2; exit 2; }
out=$(mktemp -d "${TMPDIR:-/tmp}/block-io-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
"$compiler" -std=c++20 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  -I"$tests/stubs" "$tests/block_io_queue_host.cpp" -o "$out/block_io_queue_host"
"$compiler" -std=c++20 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  "$tests/block_barrier.cpp" -o "$out/block_barrier"
run=1
while [ "$run" -le "$runs" ]; do
  "$out/block_io_queue_host"
  "$out/block_barrier"
  run=$((run + 1))
done
