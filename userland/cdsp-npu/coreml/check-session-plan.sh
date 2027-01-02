#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run as root on an idle tablet with the test client's console user logged in.
set -euo pipefail
dir="$(cd "${1:?directory with MuyuPlan.app or a compiled fixture}" && pwd -P)"
expected_frames=100
activation=relu
linear=${2-}
case "$linear" in
    g[est]*x3) linear=${linear#g[est]} ;;
    [srht]*x3) linear=${linear#[srht]} ;;
esac
case "${2:?expected fixture name required}" in
    sb256x784x512x10x3|sfb256x784x512x10x3|sb256x784x512x256x3|sfb256x784x512x256x3|\
    b256x784x512x10x3|fb256x784x512x10x3|b256x784x512x256x3|fb256x784x512x256x3)
        width=${2#*784x512x}
        width=${width%x3}
        scores=$((256 * width))
        products=$((1600 + 1024 + 128 * ((width + 31) / 32)))
        preferred=5/11
        if [[ "$2" == fb* ]]; then preferred=7/15; fi
        if [[ "$2" == sb* ]]; then preferred=6/13; fi
        if [[ "$2" == sfb* ]]; then preferred=8/17; fi
        expected_frames=1 ;;
    g[ets]b256x512x256x3|g[ets]fb256x512x256x3)
        expected_frames=1 scores=65536 preferred=5/13 activation=gelu
        if [[ "$linear" == fb* ]]; then preferred=7/17; fi
        case "$2" in
            ge*) products=6056 ;;
            gt*) products=6048 ;;
            gs*) products=6096 ;;
        esac ;;
    [rh]b256x512x256x3) scores=65536 preferred=6/12 products=3072 expected_frames=1 ;;
    [rh]fb256x512x256x3) scores=65536 preferred=8/16 products=3072 expected_frames=1 ;;
    b256x512*x3|fb256x512*x3)
        width=${2#*256x512x}
        width=${width%x3}
        case "$width" in
            10|16|24|32|48|64|96|128|192|256|384|768) ;;
            *) exit 64 ;;
        esac
        scores=$((256 * width))
        products=$((2048 + 128 * ((width + 31) / 32)))
        preferred=5/11
        if [[ "$2" == fb* ]]; then preferred=7/15; fi
        expected_frames=1 ;;
    fb64x1024x512x3) scores=32768 preferred=7/15 products=3072 expected_frames=1 ;;
    fn256x512x256x3) scores=65536 preferred=7/14 products=3072 expected_frames=1 ;;
    fn64x1024x512x3) scores=32768 preferred=7/14 products=3072 expected_frames=1 ;;
    b64x1024x512x3) scores=32768 preferred=5/11 products=3072 expected_frames=1 ;;
    n256x512x256x3|tb256x512x256x3) scores=65536 preferred=5/10 products=3072 expected_frames=1 ;;
    n64x1024x512x3) scores=32768 preferred=5/10 products=3072 expected_frames=1 ;;
    n64x256x128x3) scores=8192 preferred=5/10 products=192 expected_frames=1 ;;
    ep16|ep32) scores=8192 preferred=3/3 products=192 expected_frames=1 ;;
    chain1) scores=123008 preferred=5/19 products=1220 expected_frames=1 ;;
    chain3) scores=115200 preferred=5/19 products=2124 expected_frames=1 ;;
    chainbias) scores=115200 preferred=5/21 products=2124 expected_frames=1 ;;
    chainsame) scores=131072 preferred=5/19 products=2304 expected_frames=1 ;;
    bigmil|bigmid) scores=246016 preferred=3/11 products=1098 expected_frames=1
        if [[ "$2" == bigmid ]]; then products=2178; fi ;;
    bigesp) scores=246016 preferred=1/1 products=1098 expected_frames=1 ;;
    maxhead|maxodd) scores=1000 preferred=3/3 products=300 ;;
    digitcnn) scores=1000 preferred=5/5 products=1000 ;;
    epoint) scores=18000 preferred=2/2 products=200 ;;
    egdw|eg2|eg4|eg8) scores=9600 preferred=2/2 products=400 ;;
    egdws) scores=18000 preferred=2/2 products=400 ;;
    eravg|ermax) scores=1600 preferred=6/6 products=500 ;;
    erpost) scores=1600 preferred=7/7 products=500 ;;
    mravg) scores=1600 preferred=6/41 products=500 ;;
    mrmax) scores=1600 preferred=6/40 products=500 ;;
    mrpost) scores=1600 preferred=7/41 products=500 ;;
    eproject) scores=38400 preferred=6/6 products=500 ;;
    espatial) scores=38400 preferred=5/5 products=600 ;;
    mdown) scores=12800 preferred=1/12 products=300 ;;
    mdownp|gdw|g2|g4|g8) scores=9600 preferred=2/20 products=400 ;;
    msame9|msame10|gdws) scores=18000 preferred=2/20 products=400 ;;
    mpoint) scores=18000 preferred=2/20 products=200 ;;
    native-rows) scores=8192 preferred=unknown products=192 expected_frames=1 ;;
    mproject) scores=38400 preferred=6/35 products=500 ;;
    *) exit 64 ;;
esac
user="$(stat -f '%Su' /dev/console)"
uid="$(id -u "$user")"
(( uid >= 501 )) || exit 65
base=/private/var/db/muyu-npu
stats=${MUYU_ANE_TEST_DIR:-$base/ane}/idle.stats
probe=$base/muyu-npu-probe
snapshot() {
    local caps
    caps="$("$probe" --caps)" || return 1
    grep -q 'boot_state *: ready (4)' <<<"$caps" || return 1
    grep -q 'active .*buffers=0 invokes=0 mapped_bytes=0' <<<"$caps" || return 1
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\) mmap=([0-9]+) munmap=([0-9]+).*/\1 \2 \3 \4 \5 \6/p' <<<"$caps"
}
cd "$dir"
model=Standard.mlmodelc
mode=--default
placement="ANE_preferred=$preferred"
if [[ $# == 3 && "$3" == --direct && ! -d MuyuPlan.app ]]; then
    mode=--direct
    placement=direct=1
elif [[ $# == 3 && "$3" == --compile && ! -d MuyuPlan.app ]]; then
    model=Standard.mlmodel
    case "$2" in
        maxhead|maxodd) ;;
        bigmil|bigmid|chain*|[bn]*x3|f[bn]*x3|[srht]b*x3|[srht]fb*x3|g[ets]*x3|m*|g*) model=Standard.mlpackage ;;
    esac
elif [[ $# != 2 ]]; then
    exit 64
fi
if [[ "$2" == native-rows ]]; then
    [[ $# == 2 && ! -d MuyuPlan.app ]] || exit 64
    mode=--direct
    placement=native=1
    client=( "$dir/../rows" "/Applications/UniXNU Bench.app/Contents/Resources/NeuralMLP.mlmodelc/model.mil"
             input.bin expected.bin )
elif [[ -d MuyuPlan.app ]]; then
    codesign --verify --strict MuyuPlan.app
    client=( "$dir/MuyuPlan.app/Contents/MacOS/MuyuPlan" )
else
    client=( "$dir/../muyu-coreml-plan" "$model" "$mode" )
fi
loads="${stats%/*}/loads.stats"
if [[ -f "$loads" ]]; then
    read -r -a previous < "$loads"
fi
# A successful prediction may use the legacy FP16 graph after a native
# load rejection. Require independent worker counters for both large graphs.
native="${stats%/*}/fp32.stats"
worker_pid() {
    launchctl print system/org.muyu.ane | awk '$1 == "pid" {print $3; exit}'
}
read_native() {
    local owner nf nc extra
    read -r owner nf nc extra < "$native" || return 1
    [[ "$owner" == "$pid" && "$nf" =~ ^[0-9]+$ && "$nc" =~ ^[0-9]+$ && -z "$extra" ]] || return 1
    echo "$nf $nc"
}
read_rpcs() {
    local owner calls extra
    read -r owner calls extra < "${stats%/*}/products.stats" || return 1
    [[ "$owner" == "$pid" && "$calls" =~ ^[0-9]+$ && -z "$extra" ]] || return 1
    echo "$calls"
}
pgrep -i bench >/dev/null && exit 15
before="$(snapshot)"
read -r f i ok e m u <<<"$before"
read -r pid frames calls exits listener remote < "$stats"
[[ -n "$u" && -n "$remote" ]] || exit 2
[[ "$pid" == "$(worker_pid)" ]] || exit 3
rpc_before="$(read_rpcs)" || exit 18
if [[ "$2" == bigmil || "$2" == bigmid || "$2" == bigesp || "$2" == chain* || "$linear" == f[bn]*x3 ]]; then
    native_before="$(read_native)" || exit 16
    read -r nf nc <<<"$native_before"
fi
status=0
log="$(caffeinate -di launchctl asuser "$uid" sudo -H -n -u "$user" "${client[@]}" 2>&1)" || status=$?
printf '%s\n' "$log"
sleep 2
after="$(snapshot)"
read -r f2 i2 ok2 e2 m2 u2 <<<"$after"
read -r pid2 frames2 calls2 exits2 listener2 remote2 < "$stats"
[[ -n "$u2" && -n "$remote2" && "$pid" == "$pid2" ]] || exit 3
printf 'exit=%d frames=%d HMX=%d invokes=%d faults=%d\n' "$status" "$((frames2-frames))" \
    "$((calls2-calls))" "$((i2-i))" "$((f2-f))"
[[ "$pid" == "$(worker_pid)" ]] || exit 3
if [[ -n "${native_before:-}" ]]; then
    native_after="$(read_native)" || exit 16
    read -r nf2 nc2 <<<"$native_after"
    printf 'FP32 frames=%d HMX=%d\n' "$((nf2-nf))" "$((nc2-nc))"
    if [[ "$2" != bigesp ]]; then
        (( nf2-nf == expected_frames && nc2-nc == products )) || exit 17
    else
        (( nf2 == nf && nc2 == nc )) || exit 17
    fi
fi
if [[ -n "${previous[0]:-}" ]]; then
    read -r -a current < "$loads"
    fields=(pid asset source program files espresso layout driver loaded)
    [[ "${#previous[@]}" == 9 && "${#current[@]}" == 9 &&
       "${previous[0]}" == "$pid" && "${current[0]}" == "$pid" ]] || exit 13
    printf 'load_delta'
    for ((j=1; j<9; ++j)); do
        [[ "${previous[j]}" =~ ^[0-9]+$ && "${current[j]}" =~ ^[0-9]+$ ]] || exit 13
        (( current[j] >= previous[j] )) || exit 13
        printf ' %s=%d' "${fields[j]}" "$((current[j]-previous[j]))"
    done
    printf '\n'
fi
if [[ "$2" == native-rows || "$linear" == [bn]*x3 || "$2" == chain* || "$linear" == f[bn]*x3 ||
      "$2" == ep16 || "$2" == ep32 ]]; then
    [[ -n "${previous[0]:-}" && "${current[8]}" -gt "${previous[8]}" ]] || exit 13
    for ((j=1; j<8; ++j)); do
        (( current[j] == previous[j] )) || exit 13
    done
    if [[ "$mode" != --direct && ( "$2" == ep16 || "$2" == ep32 ) ]]; then
        [[ "$(grep -Ec '^(linear0|linear1|features) preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 3 ]] || exit 9
    elif [[ "$mode" != --direct && "$2" == chain* ]]; then
        [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 2 &&
           "$(grep -Fc "ios16.$activation preferred=MLNeuralEngineComputeDevice " <<<"$log")" == 1 &&
           "$(grep -Fc 'ios16.cast preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 2 ]] || exit 9
    elif [[ "$mode" != --direct ]]; then
        if [[ "$2" == [rh]*x3 ]]; then
            [[ "$(grep -Fc 'ios16.add preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 1 ]] || exit 9
        fi
        if [[ "$2" == s*x3 ]]; then
            [[ "$(grep -Fc 'ios16.softmax preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 1 ]] || exit 9
        fi
        if [[ "$linear" == f[bn]*x3 ]]; then
            [[ "$(grep -Fc 'ios16.cast preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 2 ]] || exit 9
        fi
        [[ "$(grep -Fc 'ios16.linear preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 3 &&
           "$(grep -Fc "ios16.$activation preferred=MLNeuralEngineComputeDevice " <<<"$log")" == 2 ]] || exit 9
    fi
fi
if [[ ( "$2" == bigmil || "$2" == bigmid ) && "$mode" != --direct ]]; then
    [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 1 &&
       "$(grep -Fc 'ios16.cast preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 2 ]] || exit 9
fi
(( status == 0 )) || exit "$status"
if [[ "$model" != Standard.mlmodelc ]]; then
    grep -Fxq "compiled=$model" <<<"$log" || exit 14
fi
if [[ -d MuyuPlan.app ]]; then
    grep -Fxq 'container=org.muyu.CoreMLPlanTest' <<<"$log" || exit 4
fi
if [[ "$2" == s*x3 ]]; then
    grep -Fxq "normalized_rows=256" <<<"$log" || exit 5
fi
grep -Fxq "scores=$scores/$scores max_delta=0 $placement" <<<"$log" || exit 5
(( frames2-frames == expected_frames && calls2-calls == products && exits2 > exits )) || exit 6
rpc_after="$(read_rpcs)" || exit 18
rpcs=$((rpc_after-rpc_before))
printf 'HMX products=%d RPCs=%d\n' "$products" "$rpcs"
maps_per_exit=2
case "$2" in
    n64x256x128x3|ep16|ep32|native-rows)
        (( rpcs == 3 && exits2-exits == 1 && listener2 == listener && remote2 == remote )) || exit 18
        maps_per_exit=5 ;;
    [bn]*x3|f[bn]*x3|[srht]b*x3|[srht]fb*x3|g[ets]*x3)
        # Method 11 drains the 224-product bank at each operator and
        # scheduling slice. Count the actual partitions, not just the sum.
        case "$2" in
            g[ets]*x3) expected_rpcs=28 ;; # includes a 4096-work slice boundary
            *x784x512x*x3) expected_rpcs=$((8 + 5 + (products - 2624 + 223) / 224)) ;;
            *x512x768x3) expected_rpcs=25 ;; # 1024 + 1024 + (2048 + 1024)
            *) expected_rpcs=$((5 + 5 + (products - 2048 + 223) / 224)) ;;
        esac
        (( rpcs == expected_rpcs && exits2-exits == 1 )) || exit 18
        maps_per_exit=5 ;;
    chain*|bigmil|bigmid|bigesp)
        # Each convolution drains separately before the next operator.
        case "$2" in
            chain1) expected_rpcs=6 ;; # 1098 + 122
            chain3|chainbias) expected_rpcs=10 ;; # 1098 + 1026
            chainsame) expected_rpcs=12 ;; # 1152 + 1152
            *) expected_rpcs=$(((products + 223) / 224)) ;;
        esac
        (( rpcs == expected_rpcs && exits2-exits == 1 )) || exit 18
        maps_per_exit=5 ;;
    *) (( rpcs > 0 && rpcs <= products && products <= 6*rpcs )) || exit 18 ;;
esac
case "$2" in
    chain*|bigmil|bigmid|bigesp|[bn]*x3|f[bn]*x3|[srht]b*x3|[srht]fb*x3|g[ets]*x3) (( rpcs < products )) || exit 18 ;;
esac
(( f2 == f && ok2-ok == rpcs + 12*(exits2-exits) && i2-i == ok2-ok+e2-e )) || exit 10
(( m2-m == u2-u && m2-m == maps_per_exit*(exits2-exits) )) || exit 11
(( e2-e == exits2-exits + listener2-listener + remote2-remote )) || exit 12
