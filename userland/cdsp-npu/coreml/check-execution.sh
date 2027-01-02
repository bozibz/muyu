#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# For a staged package on an idle tablet. Never launch a benchmark here.
set -euo pipefail
pgrep -i bench >/dev/null && exit 3
cd "$(dirname "$0")"
dir=$(pwd -P)
base=/private/var/db/muyu-npu
worker=${MUYU_ANE_TEST_DIR:-$base/ane}
probe=$base/muyu-npu-probe
[[ $# == 2 ]] || exit 64
kind=graph
want=
scores=65536
stages=3
fused=1
adopted=0
case $1 in
    dense3)
        kind=dense3 want=192/1 preferred=3/3
        case $2 in
            ep16|ep32) ;;
            n64x256x128x3) preferred=5/10 ;;
            *) exit 64 ;;
        esac
        sample_dir="$dir/$2"
        cmd=("$dir/muyu-coreml-plan" Standard.mlmodelc --default) ;;
    mlp-stock|mlp-direct|mlp-native|mlp-native-step|mlp-native-compact|mlp-route|mlp-metal|mlp-adaptive)
        kind=dense3
        case $2 in
            series) [[ "$1" == mlp-metal || "$1" == mlp-adaptive ]] || exit 64 ;;
            t937|t938|t939) want=192/1 ;;
            c937) want=520/1 ;;
            c938) want=528/1 ;;
            c939) want=512/1 ;;
            *) exit 64 ;;
        esac
        # This is a read-only external fixture. Never modify the application.
        source_model="/Applications/UniXNU Bench.app/Contents/Resources/NeuralMLP.mlmodelc"
        [[ -d "$source_model" ]] || exit 71
        [[ $(shasum -a 256 "$source_model/model.mil" | awk '{print $1}') == 8e5c894594aa7b6b9cf54dc8575302c08e6591c2c4e0b1eafd9412b812b66741 &&
           $(shasum -a 256 "$source_model/weights/weight.bin" | awk '{print $1}') == dfbb7e9e71120f6625ad3e4dbc58b30a97c6bd676b83b96707fec27f7ad69063 ]] || exit 72
        sample_dir="$dir/neural/$2"
        case $1 in
            mlp-metal|mlp-adaptive)
                [[ $2 == series ]] || exit 64
                mode=${1#mlp-}
                sample_dir="$dir/neural"
                cmd=("$dir/muyu-mlp-route" "$source_model" "$mode")
                for pass in 1 2; do
                    for seed in t937 t938 t939 c937 c938 c939; do cmd+=("$sample_dir/$seed"); done
                done ;;
            mlp-stock) cmd=("$dir/muyu-coreml-plan" "$source_model" --default) ;;
            mlp-direct) cmd=("$dir/muyu-coreml-plan" "$source_model" --direct-half) ;;
            mlp-native) cmd=("$dir/rows" "$source_model/model.mil" input.bin expected.bin) ;;
            mlp-native-step)
                kind=ordered
                if [[ $2 == t* ]]; then want=3200/1; else want=5120/1; fi
                cmd=("$dir/rows" "$source_model/model.mil" input.bin step.bin) ;;
            mlp-native-compact)
                kind=compact
                want=48/1
                cmd=("$dir/rows" "$source_model/model.mil" input.bin step.bin) ;;
            mlp-route) cmd=("$dir/muyu-mlp-route" "$source_model" all "$sample_dir") ;;
        esac ;;
    exact|original)
        case $2 in
            bigmid) scores=246016 stages=1 raw=2178/10 want="18/1 1134/6 2214/10 1116/5 18/1 18/1" ;;
            geb256x512x256x3) raw=6056/28 want="1024/5 7168/34 4608/22" ;;
            gtb256x512x256x3) raw=6048/28 want="1024/5 7168/34 4608/22" ;;
            gsfb256x512x256x3) raw=6096/28 want="1024/5 7168/34 4608/22" ;;
            n64x1024x512x3) scores=32768 raw=3072/15 want="1024/5 5120/24 3584/17" ;;
            sfb256x784x512x10x3) scores=2560 raw=2752/14 want="400/2 1600/8 400/2 3072/15 320/2" ;;
            *) exit 64 ;;
        esac
        if [[ $1 == original ]]; then want=$raw; fi ;;
    vision)
        case $2 in
            en-US) kind=latin sample=BLUE ;;
            zh-Hans) kind=cj sample=小米平板 ;;
            ja-JP) kind=cj sample=日本語 ;;
            *) exit 64 ;;
        esac ;;
    *) exit 64 ;;
esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
snapshot() {
    local caps state pid v owner
    state=$(launchctl print system/org.muyu.ane)
    [[ $(awk '$1=="program" && $2=="=" {print $3}' <<<"$state") == "$worker/muyu-ane-model-worker" ]] || exit 65
    pid=$(awk '$1=="pid" && $2=="=" {print $3}' <<<"$state")
    cat "$worker/execution.stats" > "$tmp/$1"
    read -r v owner _ < "$tmp/$1"
    [[ $v == v1 && $owner == "$pid" ]] || exit 66
    caps=$("$probe" --caps)
    grep -q 'boot_state *: ready (4)' <<<"$caps" || exit 67
    grep -q 'active .*buffers=0 invokes=0 mapped_bytes=0' <<<"$caps" || exit 68
    cmp -s "$tmp/$1" "$worker/execution.stats" || exit 69
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\) mmap=([0-9]+) munmap=([0-9]+).*/\1 \2 \3 \4 \5 \6/p' <<<"$caps" > "$tmp/$1.caps"
    [[ $(wc -l < "$tmp/$1.caps") -eq 1 ]] || exit 70
}
snapshot before
status=0
case $1 in
    dense3|mlp-stock|mlp-direct|mlp-native|mlp-native-step|mlp-native-compact|mlp-route|mlp-metal|mlp-adaptive)
        user=$(stat -f '%Su' /dev/console)
        uid=$(id -u "$user")
        (( uid >= 501 )) || exit 65
        log=$(cd "$sample_dir" && caffeinate -di launchctl asuser "$uid" sudo -H -n -u "$user" \
            "${cmd[@]}" 2>&1) || status=$?
        printf '%s\n' "$log"
        if (( !status )); then
            case $1 in
                mlp-metal|mlp-adaptive)
                    fused=$(awk -v mode="$mode" -f check-cooperation.awk <<<"$log") || status=$?
                    case "$mode/$fused" in
                        metal/0) kind=metal ;;
                        adaptive/9|adaptive/12)
                            sequence=(192 192 192 520 528 512)
                            for ((i=0;i<fused;i++)); do want+="${want:+ }${sequence[i%6]}/1"; done
                            adopted=$((fused-9)) ;;
                        *) (( status )) || status=18 ;;
                    esac ;;
                mlp-stock)
                    # Some plans fuse the ReLUs into preceding projections.
                    # Only absent usage can qualify, never an explicit CPU/GPU choice.
                    awk '/^linear_ane=/ {
                             ++plans
                             if ($0=="linear_ane=3/3 relu_ane=2/2 relu_unassigned=0") count=5
                             if ($0=="linear_ane=3/3 relu_ane=1/2 relu_unassigned=1") count=4
                             if ($0=="linear_ane=3/3 relu_ane=0/2 relu_unassigned=2") count=3
                         }
                         /^scores=/ {++scores; result=$0}
                         END {if (plans!=1 || scores!=1 || !count ||
                              result!="scores=8192/8192 max_delta=0 ANE_preferred=" count "/10") exit 5}' \
                        <<<"$log" || status=$? ;;
                mlp-direct)
                    awk '/^halfwords=/ {
                             ++records
                             if ($0 ~ /^halfwords=8192 unequal_layer=0 unequal_step=[1-9][0-9]* references_differ=[1-9][0-9]*$/) {
                                 split($3,a,"="); split($4,b,"=")
                                 ok=(a[2]+0<=8192 && a[2]==b[2])
                             }
                         }
                         /^scores=/ {++scores; result=$0}
                         END {if (records!=1 || !ok || scores!=1 ||
                              result!="scores=8192/8192 max_delta=0 direct=1") exit 5}' <<<"$log" || status=$? ;;
                mlp-native|mlp-native-step|mlp-native-compact)
                    grep -Fxq 'scores=8192/8192 max_delta=0 native=1' <<<"$log" || status=5 ;;
                mlp-route)
                    # Split/reference results can be numerically correct but do
                    # not demonstrate a successful one-request fusion.
                    awk -v mode=route -f check-cooperation.awk <<<"$log" || status=$? ;;
                *) grep -Fxq "scores=8192/8192 max_delta=0 ANE_preferred=$preferred" <<<"$log" || status=5 ;;
            esac
        fi
        sleep 2 ;;
    vision) bash check-vision.sh accurate "$2" "$sample" || status=$? ;;
    original) bash check-session-plan.sh "$dir/$2" "$2" || status=$? ;;
    exact)
        user=$(stat -f '%Su' /dev/console)
        uid=$(id -u "$user")
        (( uid >= 501 )) || exit 65
        log=$(cd "$dir/exact/$2" && caffeinate -di launchctl asuser "$uid" sudo -H -n -u "$user" \
            "$dir/muyu-exact-plan" Standard.mlmodelc --default 2>&1) || status=$?
        printf '%s\n' "$log"
        if (( !status )); then
            read -r -a projections <<<"$want"
            count=${#projections[@]}
            grep -Fxq "scores=$scores/$scores max_delta=0 ANE_preferred=$count/$count" <<<"$log" || status=5
            grep -Eq "^profile splits=$stages joins=$stages stage_ms=[0-9.]+ peak_rss_bytes=[1-9][0-9]* padded=0$" <<<"$log" || status=5
        fi
        sleep 2 ;;
esac
snapshot after
read -r f i ok err m u < "$tmp/before.caps"
read -r f2 i2 ok2 err2 m2 u2 < "$tmp/after.caps"
read -r _ _ _ _ _ _ _ r e _ < "$tmp/before"
read -r _ _ _ _ _ _ _ r2 e2 _ < "$tmp/after"
printf 'client_exit=%d invokes=%d maps=%d unmaps=%d\n' "$status" "$((i2-i))" "$((m2-m))" "$((u2-u))"
if [[ "$1" == mlp-metal || "$1" == mlp-adaptive ]]; then
    (( !status )) || exit "$status"
    if [[ "$kind" == metal ]]; then
        cmp -s "$tmp/before.caps" "$tmp/after.caps" || exit 18
        (( !f && !f2 )) || exit 18
        awk 'NR==1 {for (i=1;i<=15;i++) base[i]=$i}
             FNR==1 {if (NF!=15 || $1!="v1" || $2!=base[2] || ("e"$3)!=("e"base[3])) exit 18
                      for(i=5;i<=15;i++) if(i!=14 && $i!=base[i]) exit 18}' "$tmp/before" "$tmp/after"
        echo 'GPU control verified, no neural execution'
        exit 0
    fi
fi
receipt=0
awk -v kind="$kind" -v want="$want" -f check-execution.awk "$tmp/before" "$tmp/after" || receipt=$?
(( !status )) || exit "$status"
(( !receipt )) || exit "$receipt"
(( !f && !f2 && m2 > m && m2-m == u2-u && i2-i == ok2-ok+err2-err )) || exit 10
(( err2-err == e2-e && ok2-ok == r2-r+12*(e2-e) )) || exit 11
if [[ $kind == graph ]]; then (( m2-m == 5*(e2-e) )) || exit 12; fi
if [[ $kind == dense3 || $kind == ordered || $kind == compact ]]; then
    (( e2>e && e2-e <= fused && m2-m == 3*(e2-e) && r2-r == fused )) || exit 12
    if [[ $1 == mlp-adaptive ]]; then
        printf 'verified_neural_trials=%d adopted_after_calibration=%d\n' "$fused" "$adopted"
        (( adopted == 3 )) || exit 9
    fi
fi
echo "client and isolated worker window verified"
