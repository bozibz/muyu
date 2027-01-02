#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu

DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/muyu-osk-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

clang++ -std=c++17 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$DIR" "$DIR/tests/osk_policy.cpp" -o "$TMP/osk_policy"
"$TMP/osk_policy"

clang++ -std=c++17 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$DIR" "$DIR/tests/touch_keys.cpp" -o "$TMP/touch_keys"
"$TMP/touch_keys"

if command -v plutil >/dev/null 2>&1; then
    plutil -lint "$DIR/org.muyu.osk.plist"
fi

if command -v xcrun >/dev/null 2>&1; then
    python3 "$DIR/build.py" "$TMP/build-host" host --pagesize 16384
    python3 "$DIR/build.py" "$TMP/build-arm64e" macos27 --pagesize 16384
fi

echo "muyu-osk host tests passed"
