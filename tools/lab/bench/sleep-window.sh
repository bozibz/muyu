#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Single on-tablet measurement. Run under nohup when the USB link will be unplugged.
set -eu
umask 077
manual=0
max_s=60
standby=0
usb_if=
usage() {
    echo "Usage: $0 [--manual] --battery|--connected NEW_DIRECTORY" >&2
    echo "       $0 --standby-seconds N [--wait-usb enN] --battery NEW_DIRECTORY" >&2
    exit 2
}
if [ "${1-}" = --manual ]; then
    manual=1
    shift
elif [ "${1-}" = --standby-seconds ]; then
    [ "$#" -ge 4 ] || usage
    case "$2" in ''|0*|*[!0-9]*) usage ;; esac
    [ "$2" -ge 60 ] && [ "$2" -le 86400 ] || usage
    max_s=$2
    standby=1
    shift 2
    if [ "$1" = --wait-usb ]; then
        [ "$#" -eq 4 ] || usage
        case "$2" in en[0-9]|en[0-9][0-9]|en[0-9][0-9][0-9]) usb_if=$2 ;; *) usage ;; esac
        shift 2
    fi
    [ "$1" = --battery ] || usage
fi
case "${1-}" in
    --battery|--connected) mode=$1 ;;
    *) usage ;;
esac
[ "$#" -eq 2 ] || exit 2
snap="$(dirname "$0")/sleep-snapshot.sh"
[ -r "$snap" ] || exit 2
out=$2
mkdir "$out"
fail() { echo "$*" > "$out/failed"; echo "$*" >&2; exit 1; }
count() { sed -nE 's/.*; suspends ([0-9]+) .*/\1/p'; }
release_display() {
    if [ -n "${display_hold-}" ]; then
        kill "$display_hold" 2>/dev/null || :
        wait "$display_hold" 2>/dev/null || :
        display_hold=
    fi
}
gauge_sequence() { sed -nE 's/.*"MuyuStandbyGauge" = .*"Sequence"=([0-9]+).*/\1/p' "$1"; }
usb_status() { ifconfig "$usb_if" 2>/dev/null | awk '$1=="status:" {print $2; exit}'; }
detached() { grep -Eq '"MuyuStandbyGauge" = .*"NowPort"=1([,}])' "$1"; }
battery() {
    date -u +epoch=%s
    pmset -g batt
    ioreg -rc AppleSmartBattery -w0 | awk '/"(UpdateTime|TelemetryValid|AppleRawCurrentCapacity|AppleRawMaxCapacity|CurrentCapacity|AppleRawExternalConnected|ExternalConnected|IsCharging|Voltage|InstantAmperage|PowerTelemetryData|MuyuStandbyGauge)" = /'
}
matches() {
    case "$mode" in
        --battery)
            grep -q "drawing from 'Battery Power'" "$1" &&
            grep -q '"AppleRawExternalConnected" = No' "$1" &&
            grep -q '"ExternalConnected" = No' "$1" &&
            grep -q '"IsCharging" = No' "$1" ;;
        --connected)
            grep -q "drawing from 'AC Power'" "$1" &&
            grep -q '"ExternalConnected" = Yes' "$1" ;;
    esac
}
state=$(sysctl -n machdep.piano_sleep)
case "$state" in
    "on;"*"max $max_s s;"*) ;;
    *) fail "Expected a $max_s-second bounded sleep image" ;;
esac
sysctl -n machdep.piano_sleep_votes >/dev/null || fail 'Missing readback support'
original=$(printf '%s\n' "$state" | count)
[ -n "$original" ] || fail 'No initial suspend number'
if [ "$standby" -eq 1 ]; then
    # Reject a short-test or older counter-only build while the operator can
    # still see the result over USB. An unplugged state is not required yet.
    battery > "$out/power.initial"
    grep -q '"TelemetryValid" = Yes' "$out/power.initial" || fail 'Battery gauge is not ready'
    grep -Eq '"MuyuStandbyGauge" = .*"NowPort"=[0-3]([,}])' "$out/power.initial" ||
        fail 'Missing USB role data. Check the MuyuPower build and muyu-standby-gauge=1'
fi
if [ -n "$usb_if" ]; then
    # A tablet supplying the host via USB-PD already reports Battery Power.
    # Wait for the selected NCM link to drop before starting the settling period.
    [ "$(usb_status)" = active ] || fail 'Expected a connected USB network interface'
    echo "waiting for $usb_if disconnect" > "$out/status"
    limit=$(( $(date +%s) + 900 ))
    while [ "$(usb_status)" != inactive ]; do
        [ "$(date +%s)" -lt "$limit" ] || fail 'USB disconnect timed out'
        sleep 2
    done
    date -u +detached=%s > "$out/usb"
fi
echo "waiting for $mode" > "$out/status"
limit=$(( $(date +%s) + 240 ))
stable=0
required=4
if [ "$standby" -eq 1 ]; then
    # Give USB negotiation and the battery gauge a full minute to settle.
    # Unplugging can immediately switch to an expired display idle timeout.
    # Hold the display only during setup, never during system sleep.
    caffeinate -d -w "$$" > /dev/null 2>&1 &
    display_hold=$!
    trap release_display EXIT
    required=31
    echo "$max_s" > "$out/standby-seconds"
fi
while :; do
    if [ -n "$usb_if" ] && [ "$(usb_status)" != inactive ]; then
        fail 'USB link changed while settling'
    fi
    battery > "$out/power.current"
    if matches "$out/power.current" && { [ "$standby" -eq 0 ] || detached "$out/power.current"; }; then
        stable=$((stable + 1))
        if [ "$standby" -eq 1 ]; then
            grep -E '^epoch=|"(UpdateTime|AppleRawCurrentCapacity|Voltage|MuyuStandbyGauge|TelemetryValid)" = ' "$out/power.current" >> "$out/settle.log"
        fi
        [ "$stable" -lt "$required" ] || break
    else
        if [ "$standby" -eq 1 ] && [ "$stable" -gt 0 ]; then
            fail 'External power returned during battery settling'
        fi
        stable=0
    fi
    [ "$(date +%s)" -lt "$limit" ] || fail 'Power condition timed out'
    sleep 2
done
if [ "$standby" -eq 1 ]; then
    # Restore an already blanked display before capturing the active baseline.
    caffeinate -u -t 1 || fail 'Cannot request an active display'
    for delay in 1 1 2 2; do
        if ioreg -rc PianoDpu -d1 -w0 | grep -q '"muyu-display-phase" = "active"'; then break; fi
        sleep "$delay"
    done
fi
sh "$snap" > "$out/before" || fail 'Failed before snapshot'
[ "$(count < "$out/before")" = "$original" ] || fail 'Another suspend intervened'
grep -q '"muyu-display-phase" = "active"' "$out/before" || fail 'Display not active at entry'
battery > "$out/power.before"
matches "$out/power.before" || fail 'Power changed before request'
if [ "$standby" -eq 1 ]; then
    detached "$out/power.before" || fail 'USB port not confirmed detached'
    grep -q '"TelemetryValid" = Yes' "$out/power.before" || fail 'No valid battery gauge'
    grep -Eq '"MuyuStandbyGauge" = .*"NowBattery"=1([,}])' "$out/power.before" || fail 'No raw battery counter'
    sequence=$(gauge_sequence "$out/power.before")
    case "$sequence" in ''|*[!0-9]*) fail 'Missing standby gauge sequence' ;; esac
    if [ -n "$usb_if" ] && [ "$(usb_status)" != inactive ]; then fail 'USB present before sleep'; fi
    release_display
fi
if [ "$manual" -eq 1 ]; then
    # An external press must initiate the transition. Never substitute a
    # software sleep for a missed key, even if the wait times out.
    echo 'ready for manual sleep' > "$out/status"
else
    echo requesting > "$out/status"
    pmset sleepnow || fail 'Sleep request failed'
fi
limit=$(( $(date +%s) + max_s + 180 ))
while :; do
    sleep 2
    current=$(sysctl -n machdep.piano_sleep | count)
    [ -n "$current" ] || fail 'Missing suspend number'
    [ "$current" -eq "$original" ] || break
    [ "$(date +%s)" -lt "$limit" ] || fail 'No completed suspend'
done
[ "$current" -eq $((original + 1)) ] || fail 'Multiple suspend attempts'
battery > "$out/power.wake"
sh "$snap" --with-votes > "$out/after" || fail 'Failed after snapshot'
[ "$(count < "$out/after")" = "$current" ] || fail 'Inconsistent report'
sleep 6
battery > "$out/power.after"
if [ "$standby" -eq 1 ]; then
    # A fresh BATTMGR cycle can lag the system wake. Never substitute
    # instantaneous charging current for a missing counter.
    for delay in 1 1 2 2 2 2 2 2; do
        if ! matches "$out/power.after" || ! detached "$out/power.after"; then break; fi
        if [ "$(gauge_sequence "$out/power.after")" = "$((sequence + 1))" ] &&
           grep -Eq '"MuyuStandbyGauge" = .*"ResumeMs"=[1-9][0-9]*([,}])' "$out/power.after"; then
            break
        fi
        sleep "$delay"
        battery > "$out/power.after"
    done
fi
# Keep the display and sensor evidence even if the power check is rejected.
sh "$snap" > "$out/awake" || fail 'Failed follow-up snapshot'
[ "$(count < "$out/awake")" = "$current" ] || fail 'Another suspend during wake sampling'
if [ "$standby" -eq 1 ]; then
    if [ -n "$usb_if" ]; then
        [ "$(usb_status)" = inactive ] || fail 'USB reconnected before sampling completed'
        date -u +verified=%s >> "$out/usb"
    fi
    detached "$out/power.wake" && detached "$out/power.after" || fail 'USB port changed during standby'
    [ "$(gauge_sequence "$out/power.after")" = "$((sequence + 1))" ] || fail 'Gauge sequence not refreshed'
    grep -Eq '"MuyuStandbyGauge" = .*"ResumePort"=1([,}])' "$out/power.after" || fail 'No unplugged resume cycle'
fi
matches "$out/power.wake" && matches "$out/power.after" || fail 'Power changed by the end of the window'
echo done > "$out/status"
