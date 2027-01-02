#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Bootstrap a temporary system job from a root-only staging directory.
set -euo pipefail
base="$(pwd -P)"
label=org.muyu.ane
[[ $EUID == 0 && "$base" =~ ^/private/var/db/muyu-npu/[a-zA-Z0-9._-]+$ ]] || exit 2
[[ "$(stat -f '%u:%Lp' "$base")" == 0:700 ]] || exit 3
case "${1:-}" in
    stop)
        job="$(launchctl print system/$label)"
        grep -Fq "program = $base/muyu-ane-model-worker" <<<"$job" || exit 4
        launchctl bootout system/$label
        exit 0 ;;
    start) ;;
    *) echo "usage: bash ane-service.sh start|stop" >&2; exit 64 ;;
esac
for f in muyu-ane-model-worker libcdsprpc.dylib libmuyu_vector.so; do
    [[ -f "$f" && ! -L "$f" && $(stat -f %u "$f") == 0 ]] || exit 5
    mode="$(stat -f %Lp "$f")"
    (( (8#$mode & 022) == 0 )) || exit 5
done
umask 077
run="$(mktemp -d "$base/service.XXXXXXXX")"
echo "$run"
cat > "$run/$label.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array>
<string>$base/muyu-ane-model-worker</string><string>--daemon</string>
</array>
<key>WorkingDirectory</key><string>$base</string>
<key>ProcessType</key><string>Interactive</string>
<key>RunAtLoad</key><true/>
<key>StandardOutPath</key><string>$run/worker.log</string>
<key>StandardErrorPath</key><string>$run/worker.err</string>
</dict></plist>
PLIST
launchctl bootstrap system "$run/$label.plist"
for ((i=0; i<50; i++)); do
    if grep -qs '^automatic Espresso worker ready' "$run/worker.log" &&
       ! grep -qs '^native frames=' "$run/worker.log"; then
        exit 0
    fi
    sleep 0.1
done
launchctl bootout system/$label
exit 6
