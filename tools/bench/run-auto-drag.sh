#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Target-side single-round drag + FrameTrace capture helper.
# Set ALLOW_LOCKED=1 or pass --allow-locked to proceed when the lock screen is active.
set -eu
ALLOW_LOCKED="${ALLOW_LOCKED:-0}"
TAG=""
for arg in "$@"; do
  case "$arg" in
    --allow-locked)
      ALLOW_LOCKED=1
      ;;
    *)
      if [ -z "$TAG" ]; then
        TAG="$arg"
      fi
      ;;
  esac
done
TAG="${TAG:-autdrag-run}"
rm -rf "/tmp/$TAG" "/tmp/$TAG.tgz"
OUT="/tmp/$TAG"
mkdir -p "$OUT"
chmod 777 "$OUT"
chmod 755 /tmp/auto-window-drag /tmp/muyu-trace
CONSOLE_UID="$(stat -f %u /dev/console)"
echo "TAG=$TAG CONSOLE_UID=$CONSOLE_UID"
if command -v ioreg >/dev/null 2>&1; then
  if ioreg -n Root -d1 -a 2>/dev/null | awk '
    found {
      if ($0 ~ /^[[:space:]]*$/) next
      if ($0 ~ /<true\/>/) { locked = 1; exit 0 }
      found = 0
    }
    /<key>CGSSessionScreenIsLocked<\/key>/ {
      if ($0 ~ /<true\/>/) { locked = 1; exit 0 }
      found = 1
    }
    END { exit (locked ? 0 : 1) }
  '; then
    if [ "$ALLOW_LOCKED" = "1" ]; then
      echo "WARNING: CGSSessionScreenIsLocked is true (macOS lock screen is active; check autoLoginUserScreenLocked). Proceeding because ALLOW_LOCKED=1 / --allow-locked is set." >&2
    else
      echo "ERROR: CGSSessionScreenIsLocked is true (macOS lock screen is active)." >&2
      echo "ERROR: Drag benchmarks behind loginwindow produce bogus stalls (e.g. 1.000s / 225ms) and invalid FPS." >&2
      echo "ERROR: Unlock the display (or disable autoLoginUserScreenLocked), or re-run with ALLOW_LOCKED=1 / --allow-locked to override." >&2
      exit 3
    fi
  fi
fi
sysctl machdep.muyu_thermal machdep.piano_dpu_clean_threads machdep.piano_dpu_clean_skip machdep.muyu_gpu_turbo_busy_pct machdep.muyu_cpu_governor 2>&1 | tee "$OUT/sys.before" || true
dmesg > "$OUT/dmesg.before"
caffeinate -u -t 40 >/dev/null 2>&1 &
CAF_PID=$!
sleep 0.5
launchctl asuser "$CONSOLE_UID" /usr/bin/su -l muyu -c "/tmp/auto-window-drag 13 > '$OUT/drag.log' 2>&1" &
DRAG_PID=$!
i=0
while [ $i -lt 10 ]; do
  sleep 0.5
  if grep -q AUTO_DRAG_START "$OUT/drag.log" 2>/dev/null; then break; fi
  i=$((i + 1))
done
sleep 0.6
( for k in 1 2 3 4 5 6 7 8 9 10; do sysctl -n machdep.muyu_thermal >> "$OUT/thermal-series.txt"; sleep 1; done ) &
TPID=$!
/tmp/muyu-trace capture 10 "$OUT/cap" 120 > "$OUT/cap.json" 2> "$OUT/cap.log"
wait "$TPID" || true
wait "$DRAG_PID" || true
kill "$CAF_PID" 2>/dev/null || true
sleep 1
echo "--- DRAG LOG ---"
cat "$OUT/drag.log" 2>/dev/null || true
sysctl machdep.muyu_thermal machdep.muyu_gpu_turbo_busy_pct 2>&1 | tee "$OUT/sys.after" || true
echo "--- THERMAL SERIES ---"
cat "$OUT/thermal-series.txt" 2>/dev/null || true
dmesg > "$OUT/dmesg.after"
echo "--- CAP JSON ---"
cat "$OUT/cap.json"
tar czf "/tmp/$TAG.tgz" -C /tmp "$TAG"
chmod 644 "/tmp/$TAG.tgz"
echo "TAR_READY /tmp/$TAG.tgz"
