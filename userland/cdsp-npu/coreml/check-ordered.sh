#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# For a staged test kit only. The observe branch performs no inference
# and does not start, suspend, modify or stop the application.
set -euo pipefail
cd "$(dirname "$0")"
dir=$(pwd -P)
base=/private/var/db/muyu-npu
worker=${MUYU_ANE_TEST_DIR:-$base/ane}
probe=$base/muyu-npu-probe
app="/Applications/UniXNU Bench.app"
model="$app/Contents/Resources/NeuralMLP.mlmodelc"
tool="$dir/muyu-mlp-system"
[[ $# == 2 ]] || exit 64
mode=$1
frames=1
case $mode in
    resident|resident-async)
        pgrep -i bench >/dev/null && exit 3
        [[ $2 =~ ^[1-9][0-9]{0,2}$ ]] && (( $2 <= 128 )) || exit 64
        frames=$((6*$2))
        want=$((48*frames)) ;;
    observe)
        [[ $2 =~ ^[1-9][0-9]{0,2}$ ]] && (( $2<=600 )) || exit 64
        want=0 ;;
    url|async|memory|placement)
        pgrep -i bench >/dev/null && exit 3
        case $2 in
            t937|t938|t939) want=3200 ;;
            c937|c938|c939) want=5120 ;;
            *) exit 64 ;;
        esac ;;
    *) exit 64 ;;
esac
[[ -d "$model" && ! -L "$model" ]] || exit 71
check_model() {
    [[ $(shasum -a 256 "$model/model.mil" | awk '{print $1}') == 8e5c894594aa7b6b9cf54dc8575302c08e6591c2c4e0b1eafd9412b812b66741 &&
       $(shasum -a 256 "$model/weights/weight.bin" | awk '{print $1}') == dfbb7e9e71120f6625ad3e4dbc58b30a97c6bd676b83b96707fec27f7ad69063 ]] || exit 72
}
check_model
if [[ $mode == placement ]]; then
    # Separate processes, no plan load before the first default prediction.
    # Each child requires the matching submitter, graph, Finish and DSP delta.
    first=0
    for phase in first async memory repeated; do
        loader=$phase
        if [[ $phase == first || $phase == repeated ]]; then loader=url; fi
        rc=0
        result=$(bash "$dir/check-ordered.sh" "$loader" "$2" 2>&1) || rc=$?
        printf 'phase=%s exit=%d\n%s\n' "$phase" "$rc" "$result"
        case $rc in
            0) grep -Fxq "verified immediate submitter and ordered graph mode=$loader profile=compact" \
                    <<<"$result" || exit 18 ;;
            8|9) ;; # keep numerical rejection and absence of traffic distinct
            *) exit "$rc" ;;
        esac
        if [[ $phase == first ]]; then first=$rc; fi
        if [[ $phase == repeated ]]; then repeated=$rc; fi
    done
    user=$(stat -f '%Su' /dev/console)
    uid=$(id -u "$user")
    (( uid >= 501 )) || exit 65
    for loader in url memory; do
        pgrep -i bench >/dev/null && exit 3
        plan=$(caffeinate -di launchctl asuser "$uid" sudo -H -n -u "$user" "$tool" "plan-$loader" "$model")
        printf '%s\n' "$plan"
        grep -Eq "^plan_only=$loader preferred=[ACG?]{5} ane_supported=[0-5]/5$" <<<"$plan" || exit 18
    done
    check_model
    # A memory-only or post-warm success cannot qualify the first URL.
    (( !first )) || exit "$first"
    (( !repeated )) || exit "$repeated"
    echo "default URL controls confirmed, original application still requires independent observation"
    exit 0
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
snapshot() {
    local caps state owner pid v marker
    state=$(launchctl print system/org.muyu.ane)
    [[ $(awk '$1=="program" && $2=="=" {print $3}' <<<"$state") == "$worker/muyu-ane-model-worker" ]] || exit 65
    pid=$(awk '$1=="pid" && $2=="=" {print $3}' <<<"$state")
    cat "$worker/execution.stats" > "$tmp/$1"
    cat "$worker/observation.stats" > "$tmp/$1.observed"
    read -r marker _ < "$tmp/$1.observed"
    if [[ $marker == o2 ]]; then
        cat "$worker/traffic.stats" > "$tmp/$1.traffic" || exit 69
    fi
    read -r v owner _ < "$tmp/$1"
    [[ $v == v1 && $owner == "$pid" ]] || exit 66
    caps=$("$probe" --caps)
    grep -q 'boot_state *: ready (4)' <<<"$caps" || exit 67
    grep -q 'active .*buffers=0 invokes=0 mapped_bytes=0' <<<"$caps" || exit 68
    cmp -s "$tmp/$1" "$worker/execution.stats" && cmp -s "$tmp/$1.observed" "$worker/observation.stats" || exit 69
    if [[ $marker == o2 ]]; then
        cmp -s "$tmp/$1.traffic" "$worker/traffic.stats" || exit 69
    fi
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\) mmap=([0-9]+) munmap=([0-9]+).*/\1 \2 \3 \4 \5 \6/p' <<<"$caps" > "$tmp/$1.caps"
    [[ $(wc -l < "$tmp/$1.caps") -eq 1 ]] || exit 70
}
native_activity() {
    if [[ $profile == compact ]]; then
        [[ -s "$tmp/before.traffic" && -s "$tmp/after.traffic" ]] || return 18
        awk -f check-traffic.awk "$tmp/before" "$tmp/after" "$tmp/before.traffic" "$tmp/after.traffic"
    fi
}
if [[ $mode == observe ]]; then
    codesign --verify --strict --deep "$app" || exit 73
    executable=$(plutil -extract CFBundleExecutable raw -o - "$app/Contents/Info.plist")
    [[ $executable =~ ^[A-Za-z0-9_[:space:].-]+$ && $executable != .* && $executable != -* ]] || exit 73
    target=$(pgrep -x "$executable") || exit 74
    [[ $target =~ ^[1-9][0-9]*$ ]] || exit 74
    # Check the exact executable and its process birth time at both ends.
    procpath="$app/Contents/MacOS/$executable"
fi
snapshot before
read -r contract _ < "$tmp/before.observed"
case "$contract" in
    o1) profile=ordered ;;
    o2) profile=compact; if (( want )); then want=$((48*frames)); fi ;;
    *) exit 18 ;;
esac
if (( frames>1 )) && [[ $profile != compact ]]; then exit 18; fi
read -r _ _ epoch _ < "$tmp/before"
if [[ $mode == observe ]]; then
    start=$("$tool" identity "$model" "$epoch" "$target" "$procpath") || exit 74
    read -r tag born <<<"$start"
    [[ -n $born ]] || exit 74
    echo "Observing existing process for $2 seconds. No test client is submitting work."
    sleep "$2"
    snapshot after
    end=$("$tool" identity "$model" "$epoch" "$target" "$procpath") || exit 74
    [[ "$start" == "$end" ]] || exit 74
    codesign --verify --strict --deep "$app" || exit 73
else
    user=$(stat -f '%Su' /dev/console)
    uid=$(id -u "$user")
    (( uid >= 501 )) || exit 65
    client=$mode
    samples=("$dir/neural/$2")
    if (( frames>1 )); then
        client=url
        if [[ $mode == resident-async ]]; then client=async; fi
        samples=()
        for ((j=0;j<$2;j++)); do
            samples+=("$dir/neural/"{t937,t938,t939,c937,c938,c939})
        done
    fi
    result=0
    log=$(cd "${samples[0]}" && caffeinate -di launchctl asuser "$uid" sudo -H -n -u "$user" \
        "$tool" "$client" "$model" "$epoch" "${samples[@]}" 2>&1) || result=$?
    if (( frames==1 || result )); then
        printf '%s\n' "$log" | sed -E 's/ tag=[0-9a-f]+$//'
    fi
    if (( result )); then
        # A bad client result can still reveal whether the request reached
        # the driver. Preserve the client's failure regardless of telemetry.
        sleep 2
        snapshot after
        native_activity || true
        exit "$result"
    fi
    tag=$(awk -v mode="$client" -v frames="$frames" '
        /^sample=/ {
            if (NF!=7 || $1!=("sample=" (rows+0)) || $2!="mode=" mode || $3!="halfwords=8192" ||
                $4!~/^unequal_layer=[1-9][0-9]*$/ || $5!="unequal_step=0" ||
                $6!~/^references_differ=[1-9][0-9]*$/ || $7!~/^tag=[0-9a-f]+$/) exit 5
            split($4,a,"="); split($6,b,"=")
            if (a[2]!=b[2] || a[2]+0>8192) exit 5
            if (!rows) token=$7
            if ($7!=token) exit 5
            ++rows
        }
        END {if(rows!=frames) exit 5; print substr(token,5)}' <<<"$log") || exit 5
    if (( frames>1 )); then
        printf 'single_model=%s predictions=%d exact_halfwords=%d\n' "$client" "$frames" "$((8192*frames))"
    fi
    sleep 2
    snapshot after
fi
check_model
native_activity
awk -v tag="$tag" -v want="$want" -v framesWanted="$frames" -v profile="$profile" -f check-ordered.awk \
    "$tmp/before" "$tmp/after" "$tmp/before.observed" "$tmp/after.observed" "$tmp/before.caps" "$tmp/after.caps"
echo "verified immediate submitter and ordered graph mode=$mode profile=$profile"
