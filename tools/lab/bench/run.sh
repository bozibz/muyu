#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-command 3-round window-drag benchmark: build/upload tools, wait load1 < 2, run 3 rounds, pull & summarize.
# Usage: MUYU_HOST=<tablet-ip> MUYU_TRACE_BIN=... ./tools/lab/bench/run.sh [--allow-locked] [tag] [max_wait_s]
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
DRAG_TOOLS="$DIR/../../bench"
NCM_HOST="${MUYU_NCM_HOST:-169.254.77.2}"
WIFI_DEFAULT_HOST="${MUYU_HOST:-}"
if [ -n "${MUYU_HOST:-}" ]; then
    HOST="$MUYU_HOST"
elif [ -x "$DIR/../macos-lab/muyu-lab" ]; then
    HOST="$("$DIR/../macos-lab/muyu-lab" select-host --ncm-host "$NCM_HOST" --wifi-host "$WIFI_DEFAULT_HOST" --timeout "${MUYU_PROBE_TIMEOUT_S:-1.0}" 2>/dev/null || echo "$WIFI_DEFAULT_HOST")"
else
    if python3 - "$NCM_HOST" 22 "${MUYU_PROBE_TIMEOUT_S:-1.0}" <<'PY' 2>/dev/null
import socket, sys
try:
    with socket.create_connection((sys.argv[1], int(sys.argv[2])), timeout=float(sys.argv[3])):
        raise SystemExit(0)
except OSError:
    raise SystemExit(1)
PY
    then
        HOST="$NCM_HOST"
    else
        HOST="$WIFI_DEFAULT_HOST"
    fi
fi
if [ -z "$HOST" ]; then
    echo "error: USB-NCM ($NCM_HOST) unreachable and MUYU_HOST is unset" >&2
    exit 1
fi
USER_NAME="${MUYU_USER:-muyu}"
ALLOW_LOCKED="${ALLOW_LOCKED:-0}"
TAG=""
MAX_WAIT_S=""
for arg in "$@"; do
    case "$arg" in
        --allow-locked)
            ALLOW_LOCKED=1
            ;;
        *)
            if [ -z "$TAG" ]; then
                TAG="$arg"
            elif [ -z "$MAX_WAIT_S" ]; then
                MAX_WAIT_S="$arg"
            fi
            ;;
    esac
done
TAG="${TAG:-bench-$(date +%Y%m%dT%H%M%S)}"
MAX_WAIT_S="${MAX_WAIT_S:-180}"
if [ "$ALLOW_LOCKED" = "1" ]; then
    ALLOW_LOCKED_FLAG="--allow-locked"
else
    ALLOW_LOCKED_FLAG=""
fi
ROUNDS="${MUYU_ROUNDS:-3}"
OUT_DIR="${MUYU_BENCH_OUT:-$HOME/muyu-build/bench/$TAG}"
TRACE_BIN="${MUYU_TRACE_BIN:-${MUYU_BUILD_DIR:-$HOME/muyu-build/latest}/muyu-trace-arm64e}"
SSH_OPTS="-o StrictHostKeyChecking=no -o ConnectTimeout=20 -o ServerAliveInterval=15"
DRAG_BIN="$DIR/out/auto-window-drag"

if [ ! -x "$DRAG_BIN" ]; then
    "$DIR/build.sh" "$DRAG_BIN"
fi
if [ ! -f "$TRACE_BIN" ]; then
    echo "ERROR: muyu-trace binary not found at $TRACE_BIN (set MUYU_TRACE_BIN)" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"

ssh_exec() {
    if [ -n "${MUYU_PASS:-}" ]; then
        REMOTE_CMD="$1" MUYU_PASS_ENV="$MUYU_PASS" expect <<'EXP'
set timeout 300
log_user 1
spawn ssh -o StrictHostKeyChecking=no -o ConnectTimeout=20 -o ServerAliveInterval=15 "$env(MUYU_USER)@$env(MUYU_HOST)" "$env(REMOTE_CMD)"
expect {
  -re {[Pp]assword:} { send "$env(MUYU_PASS_ENV)\r"; exp_continue }
  eof
}
catch wait result
exit [lindex $result 3]
EXP
    else
        ssh $SSH_OPTS "$USER_NAME@$HOST" "$1"
    fi
}

scp_push() {
    if [ -n "${MUYU_PASS:-}" ]; then
        SCP_SRC="$1" SCP_DST="$2" MUYU_PASS_ENV="$MUYU_PASS" expect <<'EXP'
set timeout 120
log_user 1
spawn scp -o StrictHostKeyChecking=no -o ConnectTimeout=20 -o ServerAliveInterval=15 "$env(SCP_SRC)" "$env(SCP_DST)"
expect {
  -re {[Pp]assword:} { send "$env(MUYU_PASS_ENV)\r"; exp_continue }
  eof
}
catch wait result
exit [lindex $result 3]
EXP
    else
        scp $SSH_OPTS "$1" "$2"
    fi
}

export MUYU_USER="$USER_NAME" MUYU_HOST="$HOST"

scp_push "$DRAG_BIN" "$USER_NAME@$HOST:/tmp/auto-window-drag"
scp_push "$DRAG_TOOLS/run-auto-drag.sh" "$USER_NAME@$HOST:/tmp/run-auto-drag.sh"
scp_push "$TRACE_BIN" "$USER_NAME@$HOST:/tmp/muyu-trace"

if [ -n "${MUYU_PASS:-}" ]; then
    REMOTE_SUDO="echo '$MUYU_PASS' | sudo -S"
else
    REMOTE_SUDO="sudo"
fi

ssh_exec "
chmod 755 /tmp/auto-window-drag /tmp/run-auto-drag.sh /tmp/muyu-trace
waited=0
while [ \"\$waited\" -lt \"$MAX_WAIT_S\" ]; do
  l1=\$(sysctl -n vm.loadavg | awk '{print \$2}')
  ok=\$(awk -v v=\"\$l1\" 'BEGIN{print (v < 2.0) ? 1 : 0}')
  echo \"wait=\${waited}s load1=\$l1\"
  if [ \"\$ok\" = \"1\" ]; then break; fi
  sleep 10
  waited=\$((waited + 10))
done
if command -v ioreg >/dev/null 2>&1; then
  if ioreg -n Root -d1 -a 2>/dev/null | awk '
    found {
      if (\$0 ~ /^[[:space:]]*\$/) next
      if (\$0 ~ /<true\/>/) { locked = 1; exit 0 }
      found = 0
    }
    /<key>CGSSessionScreenIsLocked<\/key>/ {
      if (\$0 ~ /<true\/>/) { locked = 1; exit 0 }
      found = 1
    }
    END { exit (locked ? 0 : 1) }
  '; then
    if [ \"$ALLOW_LOCKED\" = \"1\" ]; then
      echo \"WARNING: CGSSessionScreenIsLocked is true (macOS lock screen is active; check autoLoginUserScreenLocked). Proceeding because ALLOW_LOCKED=1 / --allow-locked is set.\" >&2
    else
      echo \"ERROR: CGSSessionScreenIsLocked is true (macOS lock screen is active).\" >&2
      echo \"ERROR: Drag benchmarks behind loginwindow produce bogus stalls (e.g. 1.000s / 225ms) and invalid FPS.\" >&2
      echo \"ERROR: Unlock the display (or disable autoLoginUserScreenLocked), or re-run with ALLOW_LOCKED=1 / --allow-locked to override.\" >&2
      exit 3
    fi
  fi
fi
for r in \$(seq 1 $ROUNDS); do
  $REMOTE_SUDO /tmp/run-auto-drag.sh $ALLOW_LOCKED_FLAG \"${TAG}-r\$r\" > \"/tmp/${TAG}-r\$r.out\" 2>&1
  sleep 6
done
tar -czf \"/tmp/${TAG}.tgz\" -C /tmp \$(seq 1 $ROUNDS | sed \"s/^/${TAG}-r/\")
chmod 644 \"/tmp/${TAG}.tgz\"
"

scp_push "$USER_NAME@$HOST:/tmp/${TAG}.tgz" "$OUT_DIR/${TAG}.tgz"
tar -xzf "$OUT_DIR/${TAG}.tgz" -C "$OUT_DIR"
python3 "$DRAG_TOOLS/serialization.py" $(seq 1 "$ROUNDS" | sed "s|^|$OUT_DIR/${TAG}-r|")
