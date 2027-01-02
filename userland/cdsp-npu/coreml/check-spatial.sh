#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run from the root-only worker staging directory on a quiet DSP.
set -euo pipefail
fixtures="$(cd "${1:?fixture directory required}" && pwd -P)"
suite="${2:-spatial}"
[[ "$suite" == spatial || "$suite" == cnn || "$suite" == pad || "$suite" == head ]] || exit 64
probe=../muyu-npu-probe
snapshot() {
    local caps
    caps="$("$probe" --caps)"
    grep -q 'boot_state *: ready (4)' <<<"$caps" || return 1
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\).*/\1 \2 \3 \4/p' <<<"$caps"
}
predict() {
    (cd "$fixtures/$1" && sudo -n -u nobody ../muyu-coreml-plan Standard.mlmodelc --default)
}
read -r initial_faults initial_calls initial_ok initial_errors <<<"$(snapshot)"
run="$(bash ane-service.sh start)"
echo "$run"
trap 'bash ane-service.sh stop' EXIT
check() {
    local log="$run/$1.log" before after f i ok e f2 i2 ok2 e2
    before="$(snapshot)"
    read -r f i ok e <<<"$before"
    predict "$1" >"$log" 2>&1 || { cat "$log"; return 1; }
    after="$(snapshot)"
    read -r f2 i2 ok2 e2 <<<"$after"
    [[ -n "$e" && -n "$e2" ]]
    (( f2 == f && i2 > i && ok2 > ok && e2 >= e ))
    grep -Fx "scores=$2/$2 max_delta=0 ANE_preferred=$3/$3" "$log"
    grep -q "^loaded .* after frames=$4 HMX=$5$" "$run/worker.log"
    printf '%s invokes=%d ok=%d nonzero=%d\n' "$1" "$((i2-i))" "$((ok2-ok))" "$((e2-e))"
}
frames=400
if [[ "$suite" == head ]]; then
    check head 1000 3 0 0
    check headodd 1000 3 100 500
    check digitcnn 1000 5 200 995
    grep -Fx 'labels=90/100' "$run/digitcnn.log"
    frames=300
    total=1995
    released=head
    expected='scores=1000/1000 max_delta=0 ANE_preferred=0/3'
elif [[ "$suite" == pad ]]; then
    check cnnsame 144000 2 0 0
    check cnndown 36000 2 100 1400
    frames=200
    total=1900
    released=cnndown
    expected='scores=36000/36000 max_delta=0 ANE_preferred=0/2'
elif [[ "$suite" == cnn ]]; then
    check residual 19200 4 0 0
    check cnnnone 57600 2 100 400
    check cnnmax 7200 3 200 1300
    check cnnavg 7200 3 300 2200
    total=3100
    released=residual
    expected='scores=19200/19200 max_delta=0 ANE_preferred=0/4'
else
    check convproj 33600 2 0 0
    check conv3 44800 1 100 400
    check conv1 86400 1 200 700
    check chain3 6400 4 300 900
    total=2200
    released=convproj
    expected='scores=33600/33600 max_delta=0 ANE_preferred=0/2'
fi
bash ane-service.sh stop
trap - EXIT
for ((i=0; i<50; i++)); do
    grep -q '^native frames=' "$run/worker.log" && break
    sleep 0.1
done
grep -Fx "native frames=$frames HMX=$total status=0x0" "$run/worker.log"
before="$(snapshot)"
read -r faults calls ok errors <<<"$before"
read -r batches finished <<<"$(awk '
    /^UserPD batch frames=[0-9]+ listener=0x8000040d released=1 status=0$/ {
        split($3, a, "="); frames += a[2]; batches++
    }
    END { print batches+0, frames+0 }
' "$run/worker.err")"
printf 'batches=%d completed=%d invokes=%d ok=%d nonzero=%d\n' "$batches" "$finished" \
    "$((calls-initial_calls))" "$((ok-initial_ok))" "$((errors-initial_errors))"
(( faults == initial_faults && finished == frames && batches > 0 && batches < frames ))
(( errors - initial_errors == batches && ok - initial_ok >= total ))
"$probe" --caps | grep -E 'active .*buffers=0 invokes=0 mapped_bytes=0'
rc=0
predict "$released" >"$run/released.log" 2>&1 || rc=$?
after="$(snapshot)"
[[ -n "$before" && "$before" == "$after" && "$rc" == 9 ]]
grep -Fx "$expected" "$run/released.log"
