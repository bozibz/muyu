#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline host unit test + MuyuControl compile & self-test runner.
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/muyu-control-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "[1/3] Compiling and running MuyuControlCore C11 + ASan/UBSan unit tests..."
clang -std=c11 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I"$DIR" \
    "$DIR/MuyuControlCore.c" \
    "$DIR/tests/test_muyu_control_core.c" \
    -lm -o "$TMP/test_muyu_control_core"
"$TMP/test_muyu_control_core"

echo "[2/3] Compiling MuyuControl macOS app binary (host)..."
python3 "$DIR/build.py" --host "$TMP/build"

echo "[3/3] Running --self-test and --dry-run smoke checks..."
BIN="$TMP/build/MuyuControl"
"$BIN" --self-test
"$BIN" --dry-run android | grep -q "stage0_id=1 pair=0x01,0xfe"
"$BIN" --dry-run fastboot | grep -q "stage0_id=5 pair=0x05,0xfa"
"$BIN" --dry-run menu | grep -q "stage0_id=4 pair=0x04,0xfb"
"$BIN" --dry-run osk | grep -q "notification: org.muyu.touchkeyboard.toggle"
"$BIN" --dry-run gpu-cap:684 | grep -q "machdep.muyu_gpu_max_mhz=684"
"$BIN" --dry-run refresh:60 | grep -q "60 Hz"
"$BIN" --dry-run refresh:120 | grep -q "120 Hz"
"$BIN" --dry-run sleep | grep -q "/usr/bin/pmset sleepnow"
"$BIN" --dry-run profile:Balanced | grep -q "profile Balanced"
"$BIN" --dry-run battery-limit:80 | grep -q "/usr/local/bin/muyu-battery-limit 80"
"$BIN" --dry-run battery-limit:off | grep -q "/usr/local/bin/muyu-battery-limit 0"
"$BIN" --dry-run default-os:macos | grep -q "/usr/local/bin/boot-switch default macos"
"$BIN" --dry-run default-os:android | grep -q "/usr/local/bin/boot-switch default android"
"$BIN" --dry-run night-shift | grep -q "Night Shift"
"$BIN" --dry-run true-tone | grep -q "True Tone"

echo "MuyuControl host verification: ALL PASSED"
