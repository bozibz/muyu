#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run as root on the tablet from the private staging directory.
set -euo pipefail
dir="$(pwd -P)"
[[ "$EUID" == 0 && "$dir" =~ ^/private/var/db/muyu-npu/[a-zA-Z0-9._-]+$ ]] || exit 2
[[ "$(stat -f '%u:%Lp' "$dir")" == 0:700 ]] || exit 2
for file in muyu-aned-xpc muyu-espresso-xpc-test libcdsprpc.dylib libmuyu_vector.so Standard.mlmodelc digits.json; do
    [[ -e "$file" ]] || exit 3
done
label=org.muyu.aned.espresso
tmp="$(mktemp -d "$dir/service.XXXXXXXX")"
plist="$tmp/$label.plist"
mode=--espresso
extra=""
if [[ -n "${MUYU_ANE_MODELS:-}" ]]; then
    mode=--espresso-ane
    extra="<key>org.muyu.aned.models</key><true/>"
fi
loaded=0
cleanup() {
    if (( loaded )); then launchctl bootout "system/$label"; fi
    rm -f "$plist"
    rmdir "$tmp"
}
trap cleanup EXIT
cat > "$plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array>
<string>$dir/muyu-aned-xpc</string><string>$mode</string><string>$dir</string>
</array>
<key>MachServices</key><dict><key>$label</key><true/>$extra</dict>
<key>StandardErrorPath</key><string>$dir/server.log</string>
</dict></plist>
PLIST
launchctl bootstrap system "$plist"
loaded=1
./muyu-espresso-xpc-test
