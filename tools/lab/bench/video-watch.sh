#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Observation only. Pipe stdout to a different computer so a restart cannot
# remove the partial trace. Does not open a codec or request a power change.
set -eu
case "$#:${1:-}" in
    1:before) count=1 ;;
    1:after) count=31 ;;
    *) echo "usage: video-watch.sh before|after" >&2; exit 2 ;;
esac
while [ "$count" -gt 0 ];do
    date -u +epoch=%s
    # Stream the last close and power transition even if a later query
    # loses the device. Older kernels predate this read-only counter.
    sysctl -n machdep.piano_video_lifecycle 2>/dev/null || :
    sysctl kern.boottime
    pgrep -x WindowServer
    sysctl -n machdep.muyu_thermal | awk '{print $1}'
    sysctl machdep.piano_video_enc_10bit
    ioreg -rc AppleVideoToolboxParavirtualizationDriver -d1 -w0 |
        awk -F'"' '$2 ~ /^piano-video-vt-(ready|quarantine|errors|dropped|refused|enc-frames|dec-frames|last-error-stage|hevc10-enabled)$/ {print}'
    ioreg -rc MuyuSensors -d1 -w0 | awk -F'"' '$2=="muyu-sensors-state" {print}'
    ioreg -rc AppleSmartBattery -d1 -w0 | awk -F'"' '$2=="TelemetryValid" {print}'
    ioreg -rc PianoDpu -d1 -w0 | awk -F'"' '$2=="muyu-display-phase" || $2=="piano-dpu-frame-stalls" {print}'
    count=$((count - 1))
    if [ "$count" -gt 0 ];then sleep 2;fi
done
