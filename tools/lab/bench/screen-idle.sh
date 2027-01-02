#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Manually run on a Muyu test boot, as root, on battery with a static desktop.
# Two AB/BA pairs. Only the existing idle sysctl changes, and only for this run.
set -eu
umask 077
fail() { printf '%s\n' "$*" >&2; exit 1; }
[ "$#" -eq 1 ] || [ "$#" -eq 2 ] || fail 'Usage: screen-idle.sh NEW_DIRECTORY [seconds-per-window, default 600]'
out=$1
seconds=${2-600}
case "$seconds" in ''|*[!0-9]*) fail 'Use whole seconds' ;; esac
[ "$seconds" -ge 180 ] && [ "$seconds" -le 3600 ] || fail 'Each window must last 180 to 3600 seconds'
[ "$(id -u)" = 0 ] || fail 'The temporary refresh-rate sysctl requires root'
key=machdep.piano_dpu_idle_refresh
original=$(sysctl -n "$key")
case "$original" in 0|1) ;; *) fail 'Use only the 120/60 Hz trial' ;; esac
sysctl -n machdep.piano_dpu_idle_stats >/dev/null || fail 'Idle counters unavailable'
mkdir "$out"
hold=
restore() {
    rc=$?
    trap - EXIT HUP INT TERM
    sysctl -w "$key=$original" > "$out/restored" || rc=1
    [ "$(sysctl -n "$key")" = "$original" ] || rc=1
    if [ -n "$hold" ]; then
        kill "$hold" 2>/dev/null || :
        wait "$hold" 2>/dev/null || :
    fi
    if [ "$rc" = 0 ]; then printf '%s\n' "$original" > "$out/complete"; fi
    exit "$rc"
}
battery() {
    ioreg -rc AppleSmartBattery -d1 -w0 | awk '/"(UpdateTime|TelemetryValid|AppleRawCurrentCapacity|AppleRawExternalConnected|ExternalConnected|IsCharging|Voltage|Temperature|MuyuStandbyGauge)" = /'
}
unplugged() {
    grep -Eq '"MuyuStandbyGauge" = .*"NowPort"=1([,}])' "$1" &&
    grep -Eq '"MuyuStandbyGauge" = .*"NowBattery"=1([,}])' "$1" &&
    grep -q '"TelemetryValid" = Yes' "$1" &&
    grep -q '"AppleRawExternalConnected" = No' "$1" &&
    grep -q '"ExternalConnected" = No' "$1" &&
    grep -q '"IsCharging" = No' "$1"
}
snapshot() {
    kill -0 "$hold" || fail 'Display assertion ended'
    {
        date -u +epoch=%s
        sysctl kern.boottime machdep.piano_sleep
        printf 'windowserver=%s\n' "$(pgrep -x WindowServer)"
        printf 'idle=%s\n' "$(sysctl -n machdep.piano_dpu_idle_stats)"
        ioreg -rc PianoDpu -d1 -w0 | awk '/"(piano-dpu-(refresh-hz|idle-bw-reduced|idle-bw-failures|frame-stalls|late-wakes|panel)|muyu-display-(phase|restored)|piano-display-scanout)" = /'
        ioreg -rc NativeGopDisplay -d1 -w0 | awk '/"(piano-display-power|frames-shown)" = /'
        ioreg -rc ErhaiBacklight -d1 -w0 | awk '/"IODisplayParameters" = /'
        battery
    } > "$1"
    unplugged "$1" || fail 'USB, power or gauge state changed'
    grep -q '"piano-display-power" = Yes' "$1" && grep -q '"muyu-display-phase" = "active"' "$1" ||
        fail 'Panel is no longer active'
    grep -q '"piano-dpu-idle-bw-failures" = 0$' "$1" && grep -q ' failures=0 ' "$1" ||
        fail 'Display or bandwidth failure; restore 120 Hz before another attempt'
}
# Refuse tethered or reverse-powered USB. Wait for the user to unplug after
# launching the test locally. No boot argument, PM preference or brightness changes.
caffeinate -d -w "$$" >/dev/null 2>&1 &
hold=$!
trap restore EXIT
trap 'exit 1' HUP INT TERM
printf 'initial=%s\nseconds=%s\n' "$original" "$seconds" > "$out/plan"
tries=0
while :; do
    battery > "$out/initial"
    unplugged "$out/initial" && break
    tries=$((tries + 1))
    [ "$tries" -lt 24 ] || fail 'No detached battery reading within 120 seconds'
    sleep 5
done
round=0
for mode in 0 1 1 0; do
    round=$((round + 1))
    sysctl -w "$key=$mode" >/dev/null
    sleep 30
    tick=0
    while :; do
        snapshot "$out/$round-$tick.txt"
        [ "$tick" -lt "$seconds" ] || break
        gap=$((seconds - tick))
        [ "$gap" -lt 75 ] || gap=60
        sleep "$gap"
        tick=$((tick + gap))
    done
done
