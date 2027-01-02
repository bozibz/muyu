#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run inside the staged package as root on an idle tablet.
set -euo pipefail
pgrep -i bench && exit 3
cd "$(dirname "$0")"
dir=$(pwd -P)
user=$(stat -f '%Su' /dev/console)
uid=$(id -u "$user")
(( uid >= 501 )) || exit 65
base=/private/var/db/muyu-npu
worker=${MUYU_ANE_TEST_DIR:-$base/ane}
probe=$base/muyu-npu-probe
bundle=/System/Library/PrivateFrameworks/TextRecognition.framework/Resources/cr_td_model_v3_e5.mlmodelc.bundle
app=$dir/boxed/MuyuPlan.app
res=$app/Contents/Resources
case ${1:-} in
    plain|boxed) codesign --verify --strict "$app" ;;
    detect) [[ $# == 1 ]] || exit 64 ;;
    fast|accurate) [[ $# == 1 || $# == 3 ]] || exit 64 ;;
    *) exit 64 ;;
esac
client=(launchctl asuser "$uid" sudo -H -n -u "$user")
snapshot() {
    local owner
    read -r pid frames products exits listener remote < "$worker/idle.stats"
    read -r owner rpc < "$worker/products.stats"
    [[ $owner == "$pid" && $(ps -p "$pid" -o comm=) == "$worker/muyu-ane-model-worker" ]]
    caps=$("$probe" --caps)
    grep -q 'active .*buffers=0 invokes=0 mapped_bytes=0' <<<"$caps"
    grep -q 'stats .*faults=0 ' <<<"$caps"
}
snapshot
oldpid=$pid f=$frames p=$products r=$rpc e=$exits
rc=0
case $1 in
    plain)
        out=$(mktemp -d /private/tmp/vision-result.XXXXXXXX)
        chown "$uid" "$out"
        echo "results=$out"
        (cd "$out" && "${client[@]}" "$dir/plain/vision" "$bundle" "$res/image.bin" --all) || rc=$?
        if (( rc == 0 )); then
            for i in {0..6}; do
                "${client[@]}" cmp "$out/coreml$i.bin" "$res/ref$i.bin" || rc=9
            done
        fi ;;
    boxed) "${client[@]}" "$app/Contents/MacOS/MuyuPlan" "$bundle" || rc=$? ;;
    *) "${client[@]}" "$dir/text" "$@" || rc=$? ;;
esac
sleep 2
snapshot
[[ $pid == "$oldpid" ]] || exit 10
printf 'exit=%d frames=%d products=%d RPCs=%d exits=%d\n' "$rc" "$((frames-f))" "$((products-p))" "$((rpc-r))" "$((exits-e))"
(( rc == 0 )) || exit "$rc"
(( frames > f && products > p && rpc > r && exits > e )) || exit 11
