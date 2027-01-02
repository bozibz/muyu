#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# CP1 on-device timebase fast-trap probe:
#   - Compiles timebase-probe if needed
#   - Measures idle & workload slow-path trap rate (sysctl machdep.timebase_traps)
#   - Samples WindowServer CPU% and runs monotonicity/latency/scale accuracy checks
set -euo pipefail

WINDOW_S="${WINDOW_S:-5}"
ITERS="${ITERS:-1000000}"
if ! [[ "${WINDOW_S}" =~ ^[1-9][0-9]*$ ]]; then
  echo "error: WINDOW_S must be a positive integer (got '${WINDOW_S}')" >&2
  exit 2
fi
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="${TIMEBASE_PROBE_BIN:-${SCRIPT_DIR}/out/timebase-probe}"

if [[ ! -x "${BIN}" ]]; then
  mkdir -p "$(dirname "${BIN}")"
  cc -O2 -Wall -Wextra -o "${BIN}" "${SCRIPT_DIR}/timebase-probe.c"
  if command -v codesign >/dev/null 2>&1; then
    codesign --force --sign - --pagesize 4096 "${BIN}" 2>/dev/null || true
  fi
fi

read_traps() {
  sysctl -n machdep.timebase_traps 2>/dev/null || echo "N/A"
}

ws_pid="$(pgrep -x WindowServer || true)"

echo "=== UX1 Timebase Probe ($(date -u '+%Y-%m-%dT%H:%M:%SZ')) ==="
echo "boot-args timebase: $( (sysctl -n kern.piano_bootargs 2>/dev/null || sysctl -n kern.bootargs 2>/dev/null) | tr ' ' '\n' | grep -E 'timebase' | tr '\n' ' ' || true)"
echo "WindowServer PID: ${ws_pid:-missing}"

echo "--- Microbenchmark (latency, monotonicity, scale ratio, hit rate) ---"
"${BIN}" "${ITERS}"

echo "--- ${WINDOW_S}s system trap rate & WindowServer CPU window ---"
t0="$(read_traps)"
if [[ -n "${ws_pid}" ]]; then
  ws0="$(ps -o cputime= -p "${ws_pid}" 2>/dev/null | tr -d ' ' || true)"
  ps0="$(ps -o %cpu= -p "${ws_pid}" 2>/dev/null | tr -d ' ' || true)"
fi
sleep "${WINDOW_S}"
t1="$(read_traps)"
if [[ -n "${ws_pid}" ]]; then
  ws1="$(ps -o cputime= -p "${ws_pid}" 2>/dev/null | tr -d ' ' || true)"
  ps1="$(ps -o %cpu= -p "${ws_pid}" 2>/dev/null | tr -d ' ' || true)"
  if [[ -n "${ws0}" && -n "${ws1}" ]]; then
    echo "WindowServer: cputime ${ws0} -> ${ws1}, %cpu ${ps0}% -> ${ps1}%"
  else
    echo "WindowServer: PID ${ws_pid} exited during sample window"
  fi
fi
if [[ "${t0}" != "N/A" && "${t1}" != "N/A" ]]; then
  delta=$((t1 - t0))
  rate=$((delta / WINDOW_S))
  echo "machdep.timebase_traps: ${t0} -> ${t1} (delta=${delta}, ${rate}/s over ${WINDOW_S}s)"
else
  echo "machdep.timebase_traps: unavailable"
fi
