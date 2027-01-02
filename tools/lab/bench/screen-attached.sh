#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Boot-specific wired measurement. No root, refresh changes or network calls.
# Volatile on-device single-boot screen-on trial. Each request runs once.
set -eu
umask 077
[ "$#" -eq 1 ] || { echo 'Usage: screen-attached.sh NEW_DIRECTORY' >&2;exit 2; }
dest=$1
case "$dest" in ''|-*) exit 2;; esac
mkdir "$dest"
cd "$dest"
seconds=600
interval=10
echo "$seconds" >length
echo "starting" >status
caffeinate -di -w "$$" >assertion.log 2>&1 &
hold=$!
finish(){
    rc=$?
    trap - EXIT INT HUP TERM
    if [ "$rc" != 0 ];then echo failed >>status;fi
    kill "$hold" 2>/dev/null || :
    wait "$hold" 2>/dev/null || :
    exit "$rc"
}
trap finish EXIT
trap 'exit 1' INT HUP TERM
power(){
   ioreg -rc AppleSmartBattery -d1 -w0 | awk '/"(UpdateTime|TelemetryValid|AppleRawCurrentCapacity|AppleRawMaxCapacity|AppleRawExternalConnected|ExternalConnected|IsCharging|Voltage|InstantAmperage|PowerTelemetryData|Temperature|MuyuStandbyGauge)" = /'
}
usb_device(){
   # Wi-Fi and NCM may enumerate in either order on this board. Take
   # only the interface below the gadget driver, never the default route.
   ioreg -lrc PianoUsbNet -w0 | awk -F'"' '
      $2=="BSD Name" && $4 ~ /^en[0-9]+$/ { if (!seen[$4]++) {ifname=$4; n++} }
      END { if (n != 1) exit 2; print ifname }'
}
port(){
   ifconfig "$usb" 2>/dev/null|awk '/status:/{print $2; exit}'
}
snap(){
   # Sample the bus before the display and process census.
   ioreg -rc MuyuThermal -d1 -w0|awk '/"(Mm0VoteWord|Mm0VoteResult|ThermalStage|BusTier|BusVoteFailures|BusVoteConfirmed|FrameFloor|BusDdrMHz|BusLlccMHzX10|muyu-bus-burst|muyu-bus-burst-mode)" = /'
   date -u +power_begin=%s
   power
   date -u +epoch=%s
   printf 'usb=%s\nusb_if=%s\n' "$(port)" "$usb"
   ioreg -rc MuyuSensors -d1 -w0 | awk -F'"' '
      $2=="muyu-sensors-state" { state=$4; n++ }
      END { if(n!=1 || state!="streaming") exit 2; print "sensors="state }'
   printf 'windowserver=%s\n' "$(pgrep -x WindowServer)"
   sysctl kern.boottime
   printf 'idle=%s\n' "$(sysctl -n machdep.piano_dpu_idle_stats 2>/dev/null || echo legacy)"
   ioreg -rc PianoDpu -d1 -w0|awk '/"(piano-dpu-(refresh-hz|idle-bw-reduced|idle-bw-failures|frame-stalls|late-wakes|panel)|muyu-display-(phase|restored)|piano-display-scanout)" = /'
   ioreg -rc NativeGopDisplay -d1 -w0|awk '/"(piano-display-power|frames-shown)" = /'
   ioreg -rc ErhaiBacklight -d1 -w0|awk '/"IODisplayParameters" = /'
   sysctl machdep.muyu_gpu_gx_mhz
   uptime
}
usb=$(usb_device)
echo settling >status
sleep 60
echo measuring >status
t=0
while [ "$t" -le "$seconds" ];do
    if [ "$(port)" != active ]; then echo disconnected > status;exit 2;fi
    snap >"$t.txt"
    if [ "$t" -eq "$seconds" ];then break;fi
    t=$((t+interval))
    sleep "$interval"
done
[ "$(usb_device)" = "$usb" ] || { echo changed-interface >status; exit 2; }
echo done >status
