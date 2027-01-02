#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host-only lint, zero-poll verification, ASan/UBSan unit tests, and CLI smoke tests
# for userland/power-bridge/. Writes build outputs to a mktemp directory and removes it on exit.

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

tmp=$(mktemp -d "${TMPDIR:-/tmp}/muyu-power-bridge-host.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

echo "[1/5] shell & Python syntax check"
sh -n "$SCRIPT_DIR/run-host-tests.sh"
python3 -B -m py_compile "$SCRIPT_DIR/build.py"

echo "[2/5] LaunchDaemon plist lint"
if command -v plutil >/dev/null 2>&1; then
  plutil -lint "$SCRIPT_DIR/org.muyu.power-bridge.plist"
else
  echo "SKIP: plutil not available on this host"
fi

echo "[3/5] zero-polling static check"
if grep -nE 'DISPATCH_SOURCE_TYPE_TIMER|CFRunLoopTimer|NSTimer|scheduledTimer|usleep\(|nanosleep\(|\bsleep\(' "$SCRIPT_DIR/muyu-power-bridge.m"; then
  echo "FAIL: polling timer or sleep API found in muyu-power-bridge.m" >&2
  exit 1
fi
echo "OK: zero polling timers or sleep loops"

echo "[4/5] ASan/UBSan unit tests (resolver, MuyuCore profile parsing, plist readers)"
SDK=$(xcrun --sdk macosx --show-sdk-path)
xcrun --sdk macosx clang \
  -isysroot "$SDK" \
  -fobjc-arc \
  -O1 -g \
  -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  -framework Foundation -framework CoreFoundation -framework IOKit -framework SystemConfiguration \
  -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/test_power_bridge_host.m" \
  -o "$tmp/test_power_bridge_host"
"$tmp/test_power_bridge_host"

echo "[5/5] build.py host build + CLI --dry-run --once smoke checks"
python3 -B "$SCRIPT_DIR/build.py" "$tmp/stage" host --asan
BIN="$tmp/stage/bin/muyu-power-bridge"

out=$("$BIN" --once --dry-run \
  --power-source battery \
  --plist "$tmp/nonexistent-pm.plist" \
  --notify-low-name "org.muyu.test.low.$$" \
  --notify-high-name "org.muyu.test.high.$$" \
  --muyucore-profile Battery)
printf '%s\n' "$out"
case "$out" in
  *'mode=1'*'source=battery'*'reason=muyucore:Battery'*'sysctl=kern.muyu_power_mode'*'dry_run=1'*) ;;
  *) echo "FAIL: unexpected Battery profile output: $out" >&2; exit 1 ;;
esac

out=$("$BIN" --once --dry-run --power-source ac --mode-override 2)
printf '%s\n' "$out"
case "$out" in
  *'mode=2'*'source=ac'*'reason=override'*'sysctl=kern.muyu_power_mode'*'dry_run=1'*) ;;
  *) echo "FAIL: unexpected override output: $out" >&2; exit 1 ;;
esac

out=$("$BIN" --once --dry-run \
  --power-source battery \
  --plist "$tmp/nonexistent-pm.plist" \
  --notify-low-name "org.muyu.test.low.$$" \
  --notify-high-name "org.muyu.test.high.$$" \
  --muyu-config-plist "$REPO_ROOT/boards/muyu/Sample.plist")
printf '%s\n' "$out"
case "$out" in
  *'mode=2'*'source=battery'*'reason=muyucore:Performance'*'sysctl=kern.muyu_power_mode'*'dry_run=1'*) ;;
  *) echo "FAIL: unexpected Sample.plist output: $out" >&2; exit 1 ;;
esac

if "$BIN" --once --dry-run --muyucore-profile Invalid >/dev/null 2>&1; then
  echo "FAIL: invalid --muyucore-profile was unexpectedly accepted" >&2
  exit 1
fi

if "$BIN" --once --dry-run --mode-override 9 >/dev/null 2>&1; then
  echo "FAIL: invalid --mode-override was unexpectedly accepted" >&2
  exit 1
fi

echo "userland/power-bridge host checks: ALL PASSED"
