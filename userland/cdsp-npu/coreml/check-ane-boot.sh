#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Check an already-running boot job on a quiet DSP. Never bootstrap it here.
set -euo pipefail
fixtures="$(cd "${1:?fixture directory required}" && pwd -P)"
probe=/private/var/db/muyu-npu/muyu-npu-probe
job_pid() {
    local state
    state="$(launchctl print system/org.muyu.ane)" || return 1
    grep -Fq 'path = /Library/LaunchDaemons/org.muyu.ane.plist' <<<"$state" || return 1
    grep -Fq 'program = /private/var/db/muyu-npu/ane/muyu-ane-model-worker' <<<"$state" || return 1
    grep -q 'state = running' <<<"$state" || return 1
    awk '$1 == "pid" {print $3; exit}' <<<"$state" || return 1
}
snapshot() {
    local caps
    caps="$("$probe" --caps)" || return 1
    grep -q 'boot_state *: ready (4)' <<<"$caps" || return 1
    grep -q 'active .*buffers=0 invokes=0 mapped_bytes=0' <<<"$caps" || return 1
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\) mmap=([0-9]+) munmap=([0-9]+).*/\1 \2 \3 \4 \5 \6/p' <<<"$caps"
}
pid="$(job_pid)"
[[ "$pid" =~ ^[0-9]+$ ]] || exit 1
sysctl -n kern.boottime
echo "org.muyu.ane pid=$pid"
stats=/private/var/db/muyu-npu/ane/idle.stats
# launchd can publish the new PID before the first atomic stats write.
# Never use the previous boot's counters as a baseline.
for attempt in {1..20}; do
    if [[ -r "$stats" ]] && read -r owner frames calls exits listener remote < "$stats" &&
       [[ "$owner" == "$pid" && -n "$remote" ]]; then
        break
    fi
    [[ "$attempt" != 20 && "$(job_pid)" == "$pid" ]] || exit 2
    sleep 0.25
done
# In a quiet run each UserPD contributes eleven successful lifecycle
# calls plus one explicit HMX power release. Retries and the listener
# shutdown response are accounted for separately in the nonzero count.
control_calls=12
read_rpcs() {
    local owner calls extra
    read -r owner calls extra < "${stats%/*}/products.stats" || return 1
    [[ "$owner" == "$pid" && "$calls" =~ ^[0-9]+$ && -z "$extra" ]] || return 1
    echo "$calls"
}
for pass in 1 2; do
    read -r owner frames calls exits listener remote < "$stats"
    [[ "$owner" == "$pid" && -n "$remote" ]] || exit 2
    rpc_before="$(read_rpcs)" || exit 18
    before="$(snapshot)"
    read -r f i ok e m u <<<"$before"
    log="$(cd "$fixtures/digitcnn" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
    grep -F 'prediction_ms ' <<<"$log" || true
    grep -Fx 'labels=90/100' <<<"$log"
    grep -Fx 'scores=1000/1000 max_delta=0 ANE_preferred=5/5' <<<"$log"
    sleep 2
    read -r owner2 frames2 calls2 exits2 listener2 remote2 < "$stats"
    [[ "$owner2" == "$pid" && -n "$remote2" ]] || exit 3
    after="$(snapshot)"
    read -r f2 i2 ok2 e2 m2 u2 <<<"$after"
    [[ -n "$u" && -n "$u2" && "$(job_pid)" == "$pid" ]] || exit 8
    printf 'pass=%d invokes=%d ok=%d nonzero=%d maps=%d unmaps=%d\n' "$pass" \
        "$((i2-i))" "$((ok2-ok))" "$((e2-e))" "$((m2-m))" "$((u2-u))"
    printf 'frames=%d HMX=%d exits=%d listener_retries=%d remotectl_retries=%d\n' \
        "$((frames2-frames))" "$((calls2-calls))" "$((exits2-exits))" \
        "$((listener2-listener))" "$((remote2-remote))"
    (( frames2-frames == 100 && calls2-calls == 1000 )) || exit 4
    rpc_after="$(read_rpcs)" || exit 18
    rpcs=$((rpc_after-rpc_before))
    (( rpcs > 0 && rpcs <= calls2-calls && calls2-calls <= 6*rpcs )) || exit 18
    (( f2 == f && ok2-ok == rpcs + control_calls*(exits2-exits) && i2-i == ok2-ok+e2-e )) || exit 5
    (( m2 > m && m2-m == u2-u && m2-m == 2*(exits2-exits) )) || exit 6
    (( e2-e == exits2-exits + listener2-listener + remote2-remote )) || exit 7
done

# Optional model switches through the same boot worker without bootout.
if [[ "${2:-}" =~ ^(full|zero|width|groups|soft|program|deep|mildigits|sparse|mixed|milconv|milgroups|milstride|milstridegroups|milsame|milcnn|milrespool|milres|milproject)$ ]]; then
    before="$(snapshot)"
    read -r f i ok e m u <<<"$before"
    read -r owner frames calls exits listener remote < "$stats"
    [[ "$owner" == "$pid" && -n "$remote" ]] || exit 2
    rpc_before="$(read_rpcs)" || exit 18
    check_model() {
        local log
        log="$(cd "$fixtures/$1" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
        grep -F 'prediction_ms ' <<<"$log" || true
        grep -Fx "scores=$2/$2 max_delta=0 ANE_preferred=$3/$3" <<<"$log" || exit 9
    }
    if [[ "$2" == zero ]]; then
        check_model zero1 86400 1
        expected_frames=100
        expected_calls=100
    elif [[ "$2" == width ]]; then
        check_model width33 198400 1
        check_model width64 614400 1
        expected_frames=200
        expected_calls=1200
    elif [[ "$2" == groups ]]; then
        check_model depth 33600 2
        check_model group8 33600 2
        check_model group2 33600 2
        check_model group1x1 86400 1
        expected_frames=400
        expected_calls=1300
    elif [[ "$2" == mildigits ]]; then
        log="$(cd "$fixtures/mildigits" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
        [[ "$(grep -Fc 'ios16.linear preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 2 ]] || exit 9
        grep -F 'prediction_ms ' <<<"$log"
        grep -Fx 'labels=91/100' <<<"$log"
        grep -Fx 'scores=1000/1000 max_delta=0 ANE_preferred=2/11' <<<"$log"
        expected_frames=100
        expected_calls=700
    elif [[ "$2" == milrespool ]]; then
        for model in mrmax mravg mrpost; do
            log="$(cd "$fixtures/$model" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
            [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 4 ]] || exit 9
            grep -F 'ios16.add preferred=MLNeuralEngineComputeDevice ' <<<"$log"
            case "$model" in
                mrmax) preferred=6/40; pool=max ;;
                mravg) preferred=6/41; pool=avg ;;
                mrpost) preferred=7/41; pool=max
                    grep -F 'ios16.relu preferred=MLNeuralEngineComputeDevice ' <<<"$log" ;;
            esac
            grep -F "ios16.${pool}_pool preferred=MLNeuralEngineComputeDevice " <<<"$log"
            grep -Fx "scores=1600/1600 max_delta=0 ANE_preferred=$preferred" <<<"$log"
        done
        expected_frames=300
        expected_calls=1500
    elif [[ "$2" == milres || "$2" == milproject ]]; then
        models=(mres mresrelu)
        convolutions=3
        scores=19200
        expected_calls=800
        if [[ "$2" == milproject ]]; then
            models=(mproject mspatial)
            convolutions=4
            scores=38400
            expected_calls=1100
        fi
        for model in "${models[@]}"; do
            log="$(cd "$fixtures/$model" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
            [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == "$convolutions" ]] || exit 9
            grep -F 'ios16.add preferred=MLNeuralEngineComputeDevice ' <<<"$log"
            case "$model" in
                mres) preferred=4/27 ;;
                mresrelu) preferred=5/28 ;;
                mproject) preferred=6/35 ;;
                mspatial) preferred=5/34 ;;
            esac
            if [[ "$model" == mresrelu || "$model" == mproject ]]; then
                grep -F 'ios16.relu preferred=MLNeuralEngineComputeDevice ' <<<"$log"
            fi
            grep -F 'prediction_ms ' <<<"$log"
            grep -Fx "scores=$scores/$scores max_delta=0 ANE_preferred=$preferred" <<<"$log"
        done
        expected_frames=200
    elif [[ "$2" == milcnn ]]; then
        log="$(cd "$fixtures/mcnn" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
        [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == 3 ]] || exit 9
        grep -F 'ios16.max_pool preferred=MLNeuralEngineComputeDevice ' <<<"$log"
        grep -F 'ios16.avg_pool preferred=MLNeuralEngineComputeDevice ' <<<"$log"
        grep -F 'prediction_ms ' <<<"$log"
        grep -Fx 'labels=90/100' <<<"$log"
        grep -Fx 'scores=1000/1000 max_delta=0 ANE_preferred=5/41' <<<"$log"
        expected_frames=100
        expected_calls=1000
    elif [[ "$2" == milconv || "$2" == milgroups || "$2" == milstride || "$2" == milsame || "$2" == milstridegroups ]]; then
        check_conv() {
            local log
            log="$(cd "$fixtures/$1" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
            [[ "$(grep -Fc 'ios16.conv preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == "$3" ]] || exit 9
            grep -Fx "scores=$2/$2 max_delta=0 ANE_preferred=$3/$4" <<<"$log" || exit 9
        }
        if [[ "$2" == milstridegroups ]]; then
            for model in gdw g2 g4 g8; do
                check_conv "$model" 9600 2 20
            done
            check_conv gdws 18000 2 20
            expected_frames=500
            expected_calls=2000
        elif [[ "$2" == milsame ]]; then
            check_conv msame9 18000 2 20
            check_conv msame10 18000 2 20
            expected_frames=200
            expected_calls=800
        elif [[ "$2" == milstride ]]; then
            check_conv mdown 12800 1 12
            check_conv mdownp 9600 2 20
            check_conv mpoint 18000 2 20
            expected_frames=300
            expected_calls=900
        elif [[ "$2" == milconv ]]; then
            check_conv mconv8 35200 1 12
            check_conv mconv 44800 1 12
            expected_frames=200
            expected_calls=600
        else
            check_conv mdw 22400 1 12
            check_conv mg2 44800 1 12
            for model in msep mproj mg2p mg4 mg8; do
                check_conv "$model" 33600 2 20
            done
            expected_frames=700
            expected_calls=2600
        fi
    elif [[ "$2" == mixed ]]; then
        check_model mixed 3200 2
        expected_frames=100
        expected_calls=656
    elif [[ "$2" == sparse ]]; then
        check_model wide 102400 2
        check_model alternate 102400 2
        check_model wide 102400 2
        expected_frames=300
        expected_calls=600
    elif [[ "$2" == deep ]]; then
        check_chain() {
            local log
            log="$(cd "$fixtures/$1" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
            [[ "$(grep -Fc 'ios16.linear preferred=MLNeuralEngineComputeDevice ' <<<"$log")" == "$3" ]] || exit 9
            grep -F 'prediction_ms ' <<<"$log" || true
            grep -Fx "scores=$2/$2 max_delta=0 ANE_preferred=$3/$((4 * $3 + 3))" <<<"$log" || exit 9
        }
        check_chain multia 1600 2
        check_chain multib 3200 3
        check_chain multic 1600 4
        check_chain multid 1600 16
        expected_frames=400
        expected_calls=2800
    elif [[ "$2" == program ]]; then
        for model in mil3 mil1 mil2 mil3; do
            expected=3200
            if [[ "$model" == mil2 ]]; then expected=1600; fi
            log="$(cd "$fixtures/$model" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
            grep -F 'ios16.linear preferred=MLNeuralEngineComputeDevice ' <<<"$log"
            grep -Fx "scores=$expected/$expected max_delta=0 ANE_preferred=1/7" <<<"$log"
        done
        expected_frames=400
        expected_calls=700
    elif [[ "$2" == soft ]]; then
        log="$(cd "$fixtures/soft" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)"
        grep -Fx 'normalized=100/100' <<<"$log"
        grep -F 'result preferred=MLCPUComputeDevice ' <<<"$log"
        grep -E '^scores=1000/1000 max_delta=[0-9.e+-]+ ANE_preferred=3/4$' <<<"$log"
        expected_frames=100
        expected_calls=500
    else
        expected_frames=1300
        expected_calls=7700
        check_model convproj 33600 2
        check_model conv3 44800 1
        check_model conv1 86400 1
        check_model chain3 6400 4
        check_model residual 19200 4
        check_model cnnnone 57600 2
        check_model cnnmax 7200 3
        check_model cnnavg 7200 3
        check_model cnnsame 144000 2
        check_model cnndown 36000 2
        check_model head 1000 3
        check_model headodd 1000 3
        check_model digitcnn 1000 5
    fi
    sleep 2
    read -r owner2 frames2 calls2 exits2 listener2 remote2 < "$stats"
    [[ "$owner2" == "$pid" && -n "$remote2" && "$(job_pid)" == "$pid" ]] || exit 3
    after="$(snapshot)"
    read -r f2 i2 ok2 e2 m2 u2 <<<"$after"
    [[ -n "$u" && -n "$u2" ]] || exit 8
    printf 'frames=%d HMX=%d exits=%d retries=%d invokes=%d nonzero=%d maps=%d unmaps=%d\n' \
        "$((frames2-frames))" "$((calls2-calls))" "$((exits2-exits))" \
        "$((listener2-listener+remote2-remote))" "$((i2-i))" "$((e2-e))" "$((m2-m))" "$((u2-u))"
    (( frames2-frames == expected_frames && calls2-calls == expected_calls )) || exit 4
    rpc_after="$(read_rpcs)" || exit 18
    rpcs=$((rpc_after-rpc_before))
    (( rpcs > 0 && rpcs <= calls2-calls && calls2-calls <= 6*rpcs )) || exit 18
    (( f2 == f && ok2-ok == rpcs + control_calls*(exits2-exits) && i2-i == ok2-ok+e2-e )) || exit 5
    (( m2 > m && m2-m == u2-u && m2-m == 2*(exits2-exits) )) || exit 6
    (( e2-e == exits2-exits + listener2-listener + remote2-remote )) || exit 7
fi
