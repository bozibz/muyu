#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/muyu-battery-limit-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

clang -std=c11 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$DIR" "$DIR/tests/test_battery_limit.c" -o "$TMP/test_battery_limit"
"$TMP/test_battery_limit"

if command -v xcrun >/dev/null 2>&1; then
    python3 "$DIR/build.py" "$TMP/build-host" host --pagesize 16384
    python3 "$DIR/build.py" "$TMP/build-arm64e" macos27 --pagesize 16384
    "$TMP/build-host/usr/local/bin/muyu-battery-limit" --default-80 --dry-run
    "$TMP/build-host/usr/local/bin/muyu-battery-limit" 100 --dry-run
    "$TMP/build-host/usr/local/bin/muyu-battery-limit" --legacy-ship-limit 80 --dry-run
    if "$TMP/build-host/usr/local/bin/muyu-battery-limit" 49 --dry-run 2>/dev/null; then
        echo "ERROR: limit 49 should have been rejected" >&2
        exit 1
    fi
    if command -v plutil >/dev/null 2>&1; then
        plutil -lint "$DIR/org.muyu.battery-limit.plist"
    fi
    sh -n "$DIR/muyu-battery-limit-restore.sh"
    printf '# test\nlimit=80\n' > "$TMP/battery-limit.conf"
    sh "$DIR/muyu-battery-limit-restore.sh" --config "$TMP/battery-limit.conf" \
        --bin "$TMP/build-host/usr/local/bin/muyu-battery-limit" --dry-run | grep -q "requested=80 wire=80"
    printf 'limit=0\n' > "$TMP/battery-limit.conf"
    sh "$DIR/muyu-battery-limit-restore.sh" --config "$TMP/battery-limit.conf" \
        --bin "$TMP/build-host/usr/local/bin/muyu-battery-limit" --dry-run | grep -q "requested=0 wire=0"
    printf 'limit=49\n' > "$TMP/battery-limit.conf"
    if sh "$DIR/muyu-battery-limit-restore.sh" --config "$TMP/battery-limit.conf" \
        --bin "$TMP/build-host/usr/local/bin/muyu-battery-limit" --dry-run 2>/dev/null; then
        echo "ERROR: restore script should reject unsafe limit=49" >&2
        exit 1
    fi
fi

echo "muyu-battery-limit host tests passed"
