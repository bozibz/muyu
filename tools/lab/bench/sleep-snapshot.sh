#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run on muyu before and after one system sleep. No power state changes.
set -eu
case "${1-}" in
    ""|--with-votes) ;;
    *) echo 'Usage: sleep-snapshot.sh [--with-votes]' >&2; exit 2 ;;
esac
date
boot=$(sysctl kern.boottime)
power=$(sysctl machdep.piano_sleep)
printf '%s\n' "$boot" "$power"
sysctl machdep.sm8750_policy
sysctl machdep.muyu_gpu_suspend_stats 2>/dev/null || :
ioreg -rc MuyuAdspWakeAction -w0 | grep -E '"muyu-(adsp-(rails|sleepstate)|vx-(monitor|mode))"' || :
ioreg -rc MuyuDdrObservation -w0 | grep -E '"muyu-ddr-(entry|wake|report|sequence)"' || :
ioreg -rc MuyuSensors -w0 | grep -E '"muyu-sensors-(state|sleep|client|accel-rx)"' || :
ioreg -rc AppleVideoToolboxParavirtualizationDriver -d1 -w0 | grep -E '"piano-video-vt-(ready|quarantine|opens|closes|errors|dropped|refused|dec-frames-in|dec-frames|enc-frames|zc-hits|zc-misses)"' || :
ioreg -rc MuyuThermal -w0 | grep -E '"Bus(SleepSequence|ActiveSequence|SleepVoteResult|VoteResult|VoteConfirmed|VoteFailures|RetryPending|Tier|DdrIdx|LlccIdx)"' || :
pgrep -x WindowServer
ioreg -rc PianoDpu -w0 | grep -E '"muyu-display-|"piano-dpu-(frame-stalls|late-wakes|panel|cold-)|"piano-display-scanout'
ioreg -rc NativeGopDisplay -w0 | grep '"piano-display-power"'
ioreg -rc ErhaiBacklight -w0 | grep '"IODisplayParameters"'
# The initial snapshot has no wake properties.
ioreg -rc IOPMrootDomain -w0 | grep -E '"(muyu-wake-promoted|piano-wake-reason)"' || :
if [ "${1-}" = --with-votes ]; then
    # Read all three samples over one connection, before emitting the report.
    votes=$(sysctl -n machdep.piano_sleep_votes)
    count=$(printf '%s\n' "$power" | sed -nE 's/.*; suspends ([0-9]+) .*/\1/p')
    again=$(sysctl -n machdep.piano_sleep | sed -nE 's/.*; suspends ([0-9]+) .*/\1/p')
    if [ -z "$count" ] || [ "$count" != "$again" ] || [ "$boot" != "$(sysctl kern.boottime)" ]; then
        echo 'Sleep state changed during sampling' >&2
        exit 1
    fi
    printf '%s\n%s\n' '--- piano_sleep_votes ---' "$votes"
fi
