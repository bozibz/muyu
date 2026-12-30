#!/bin/sh
# muyu-diag.sh [auto|ROUND] -- collect boot diagnostics into a readable text file
# on the desktop, so nobody has to type commands in Terminal.
# Installed at /Library/LaunchDaemons/muyu-diag.sh (Data volume), runs as root
# from org.muyu.diag. Every command is wrapped in a perl alarm() so a wedged
# subsystem (diskarbitration, display, ...) cannot block the report.
ROUND="${1:-auto}"
DESK=/Users/muyu/Desktop
REPORT="$DESK/muyu-diag.txt"
RAW=/var/tmp/muyu-diag
mkdir -p "$RAW" "$DESK" 2>/dev/null

emit() { printf '%s\n' "$*" >> "$REPORT"; }
sec() { emit ""; emit ">>> $*"; }
to() {
    _sec="$1"; shift
    if [ -x /usr/bin/perl ]; then
        /usr/bin/perl -e 'alarm shift; exec @ARGV' "$_sec" "$@" 2>&1
    else
        "$@" 2>&1
    fi
}

round() {
    _r="$1"
    [ "$_r" = "1" ] && : > "$REPORT"
    chown 501:20 "$REPORT" 2>/dev/null
    chmod 644 "$REPORT" 2>/dev/null
    emit "================ muyu diag round $_r  $(date '+%Y-%m-%d %H:%M:%S') ================"

    sec "system"
    emit "uptime: $(to 4 uptime | head -1)"
    to 4 uname -a | head -1 >> "$REPORT"
    emit "memsize/ncpu: $(to 4 sysctl -n hw.memsize hw.ncpu 2>&1 | tr '\n' ' ')"

    sec "memory"
    to 6 sysctl vm.swapusage 2>&1 | head -3 >> "$REPORT"
    to 6 vm_stat 2>&1 | head -12 >> "$REPORT"
    emit "top cpu:"
    to 6 ps -Ao pid,pcpu,pmem,rss,comm -r 2>&1 | head -12 >> "$REPORT"
    emit "top mem:"
    to 6 ps -Ao pid,pcpu,pmem,rss,comm -m 2>&1 | head -8 >> "$REPORT"

    sec "disks: diskutil list"
    to 20 diskutil list 2>&1 | head -45 >> "$REPORT"
    sec "disks: diskutil apfs list"
    to 20 diskutil apfs list 2>&1 | head -55 >> "$REPORT"
    sec "mount / df / Volumes"
    to 6 mount 2>&1 | head -15 >> "$REPORT"
    to 6 df -h 2>&1 | head -14 >> "$REPORT"
    to 6 ls -la /Volumes 2>&1 | head -12 >> "$REPORT"
    sec "ioreg IOMedia"
    to 12 ioreg -l -w0 -r -c IOMedia 2>&1 | grep -E '"(BSD Name|Whole|Content|Size)" =' | head -40 >> "$REPORT"

    sec "battery / power"
    to 10 ioreg -l -w0 -c AppleSmartBattery 2>&1 | grep -E '"(CurrentCapacity|MaxCapacity|IsCharging|ExternalConnected|DesignCapacity|InstantAmperage|Voltage)" =' | head -12 >> "$REPORT"
    to 6 ioreg -l -w0 -c IOPMPowerSource 2>&1 | head -10 >> "$REPORT"
    sec "audio"
    to 8 ioreg -l -w0 -r -c IOAudioDevice 2>&1 | head -25 >> "$REPORT"
    to 25 system_profiler SPAudioDataType 2>&1 | head -35 >> "$REPORT"

    sec "dmesg (filtered)"
    to 12 dmesg > "$RAW/dmesg.txt" 2>&1
    emit "dmesg lines: $(wc -l < "$RAW/dmesg.txt" 2>/dev/null | tr -d ' ')  first: $(head -1 "$RAW/dmesg.txt" 2>/dev/null | cut -c1-90)"
    grep -iE 'NativeRamBlock|NativeUfs|SHNG|store|persist|flatten|reset|seed|APFS|apfs|adsp|glink|battmgr|MuyuPower|PowerSource|Audio|AW882|CoreAudio|dpu|display|gop|IOMedia|disk|nfs' "$RAW/dmesg.txt" 2>/dev/null | tail -90 >> "$REPORT"

    if command -v log >/dev/null 2>&1; then
        sec "log show kernel (filtered, last 4m)"
        to 25 log show --last 4m --style compact --predicate 'process == "kernel"' 2>&1 \
            | grep -iE 'NativeRamBlock|NativeUfs|SHNG|store|persist|flatten|seed|apfs|adsp|glink|battmgr|MuyuPower|PowerSource|Audio|AW882|CoreAudio|dpu|display|gop|IOMedia' \
            | tail -60 >> "$REPORT"
    fi

    sec "launchd / crashes / island"
    to 8 launchctl list 2>&1 | grep -iE 'muyu|island|diag' | head -10 >> "$REPORT"
    to 6 ps -Ao pid,comm 2>&1 | grep -iE 'MuyuIsland|TextEdit' | head -6 >> "$REPORT"
    to 6 ls -la /Library/LaunchAgents /Library/LaunchDaemons 2>&1 | head -32 >> "$REPORT"
    to 6 ls -lt /Library/Logs/DiagnosticReports 2>&1 | head -8 >> "$REPORT"
    to 6 ls -lt /Users/muyu/Library/Logs/DiagnosticReports 2>&1 | head -8 >> "$REPORT"
    to 6 tail -12 /tmp/org.muyu.island.log 2>&1 | head -14 >> "$REPORT"
    sec "session / crash watch"
    to 6 ps -Ao pid,ppid,etime,pcpu,pmem,rss,comm 2>&1 | grep -iE 'WindowServer|loginwindow|Finder|Dock|caffeinate|ScreenSaver|SecurityAgent|launchd' | head -14 >> "$REPORT"
    to 6 launchctl print system/org.muyu.keep-awake 2>&1 | head -18 >> "$REPORT"
    to 6 ls -lt /Library/Logs/DiagnosticReports 2>&1 | head -12 >> "$REPORT"
    to 6 ls -lt /Users/muyu/Library/Logs/DiagnosticReports 2>&1 | head -12 >> "$REPORT"
    if command -v log >/dev/null 2>&1; then
        to 25 log show --last 5m --style compact --predicate 'process == "WindowServer" || process == "loginwindow" || process == "Finder" || process == "Dock" || process == "SecurityAgent" || eventMessage CONTAINS[c] "jetsam" || eventMessage CONTAINS[c] "crash"' 2>&1 | tail -40 >> "$REPORT"
    fi
    emit "=== end round $_r ==="
}

if [ "$ROUND" = "auto" ]; then
    sleep 20
    round 1
    sleep 40
    round 2
    sleep 60
    round 3
    # Keep watching for late session reloads / lock-screen jumps for 30 minutes.
    _r=4
    while [ "$_r" -le 9 ]; do
        sleep 300
        round "$_r"
        _r=$((_r + 1))
    done
else
    round "$ROUND"
fi
