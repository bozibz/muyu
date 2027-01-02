#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run on muyu after login. Checks driver state only. Inspect actual pixels separately.
set -eu
count=${1:-1}
case "$count" in ''|*[!0-9]*) exit 2;; esac
[ "$count" -gt 0 ] || exit 2
[ "$(stat -f%Su /dev/console)" = "$(id -un)" ] || { echo 'Run as console user' >&2; exit 2; }
ws=$(pgrep -x WindowServer)
n=0
counters() {
    sysctl -n machdep.piano_sleep | sed -nE 's/.* suspends ([0-9]+) \(aborted ([0-9]+)\).*/\1 \2/p'
    ioreg -rc PianoDpu -w0 | awk '
        /"piano-dpu-cold-(sleeps|wakes|failures)" = / {print $1,$3}
        /"piano-dpu-b1b" = / {print}
    ' | sort
}
check_phase() {
    for delay in 1 1 2 2 2 2; do
        sleep "$delay"
        phase=$(ioreg -rc PianoDpu -w0 | awk -F'"' '/"muyu-display-phase" = /{print $4;exit}')
        level=$(ioreg -rc ErhaiBacklight -w0 | sed -nE 's/.*"brightness"=\{[^}]*"value"=([0-9]+).*/\1/p' | head -1)
        echo "$(date +%T) $n phase=$phase brightness=$level"
        if [ "$phase" = "$1" ]; then
            if [ "$1" = blanked ]; then
                [ "$level" = 0 ] && return 0
            elif [ "${level:-0}" -gt 0 ]; then
                return 0
            fi
        fi
    done
    return 1
}
base=$(counters)
[ "$(printf '%s\n' "$base" | wc -l)" -eq 5 ] || { echo 'Missing sleep counters or flip status' >&2; exit 2; }
case "$base" in *'off for the boot'*|*'failed'*) echo "$base" >&2; exit 2;; esac
check_phase active
while [ "$n" -lt "$count" ]; do
    n=$((n+1))
    trap 'caffeinate -u -t 1 || true' EXIT
    echo "$(date +%T) $n requesting display sleep"
    pmset displaysleepnow &
    request=$!
    seconds=0
    while kill -0 "$request" 2>/dev/null; do
        if [ "$seconds" -ge 20 ]; then
            echo "$(date +%T) $n pmset timed out before phase check" >&2
            kill -TERM "$request" 2>/dev/null || true
            wait "$request" || true
            exit 1
        fi
        sleep 1
        seconds=$((seconds+1))
    done
    wait "$request"
    check_phase blanked
    caffeinate -u -t 1
    trap - EXIT
    check_phase active
    [ "$(pgrep -x WindowServer)" = "$ws" ] || { echo 'WindowServer changed' >&2; exit 1; }
    current=$(counters)
    [ "$current" = "$base" ] || { echo "Sleep counters or flip status changed: $current" >&2; exit 1; }
done
echo "PASS cycles=$n WindowServer=$ws"
