#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run from a staged fixture directory with other DSP workloads idle.
set -euo pipefail
probe="${1:-../muyu-npu-probe}"
snapshot() {
    local caps
    caps="$("$probe" --caps)"
    grep -q 'boot_state *: ready (4)' <<<"$caps" || return 1
    sed -nE 's/^ *stats *: .*faults=([0-9]+) invokes=([0-9]+) \(ok=([0-9]+) err=([0-9]+)\).*/\1 \2 \3 \4/p' <<<"$caps"
}
before="$(snapshot)" || { echo "CDSP unavailable" >&2; exit 20; }
read -r faults invokes ok errors <<<"$before"
[[ -n "$errors" ]] || exit 21
status=0
./muyu-coreml-plan || status=$?
after="$(snapshot)" || { echo "CDSP unavailable after prediction" >&2; exit 20; }
read -r faults2 invokes2 ok2 errors2 <<<"$after"
[[ -n "$errors2" ]] || exit 21
printf 'Core ML exit=%d CDSP delta invokes=%d ok=%d errors=%d faults=%d\n' \
    "$status" "$((invokes2-invokes))" "$((ok2-ok))" "$((errors2-errors))" "$((faults2-faults))"
(( faults2 == faults && invokes2 >= invokes && ok2 >= ok && errors2 >= errors )) || exit 22
(( status == 0 )) || exit "$status"
(( invokes2 > invokes && ok2 > ok )) || exit 23
echo 'DSP activity observed. Verify program-specific HMX calls separately.'
