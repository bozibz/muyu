#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/layout" "$tmp/graph.o"; rmdir "$tmp"' EXIT
flags=(-Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
       -I../include -I../../../drivers/soc/cdsp -ffunction-sections -DMUYU_CDSP_HOST_MOCK)
xcrun clang "${flags[@]}" -c ../tests/espresso_graph_host.c -o "$tmp/graph.o"
xcrun clang "${flags[@]}" -fobjc-arc -Wl,-dead_strip test_ane_cache.m MuyuAneCache.m MuyuDensePair.m \
    "$tmp/graph.o" -framework Foundation -framework CoreML -o "$tmp/layout"
"$tmp/layout" "$@"
