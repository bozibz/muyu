#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/piano-dp-host.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
BIN="$TMP/piano-dp-host"

clang++ -std=c++17 -O1 -g \
    -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$DIR/.." \
    "$DIR/piano_dp_host.cpp" \
    -o "$BIN"

"$BIN"

clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$DIR/.." "$DIR/dp_modes_host.cpp" -o "$TMP/modes"
"$TMP/modes"

# Compile the production C entry points against in-memory IOKit stand-ins.
# No system frameworks, boot arguments, device access or worker threads.
mkdir -p "$TMP/IOKit/pwr_mgt" "$TMP/kern" "$TMP/libkern" "$TMP/pexpert"
for hdr in IOKit/IODeviceMemory.h IOKit/IOLib.h IOKit/IOLocks.h IOKit/IOService.h \
           IOKit/pwr_mgt/IOPM.h kern/clock.h kern/thread.h libkern/libkern.h pexpert/pexpert.h; do
    : > "$TMP/$hdr"
done
for profile in controller probe; do
    set --
    if [ "$profile" = probe ]; then set -- -DMUYU_PERIPHERAL_PROBE_ONLY=1; fi
    clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -I"$TMP" -I"$DIR/.." "$@" "$DIR/piano_dp_bridge_host.cpp" -o "$TMP/$profile"
    "$TMP/$profile"
done
