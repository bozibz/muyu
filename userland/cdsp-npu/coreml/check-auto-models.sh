#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run in the worker directory with no other DSP clients.
set -euo pipefail
[[ $# == 3 ]] || { echo "expected digits, wide and alternate directories" >&2; exit 64; }
for d in "$@"; do
    path="$(cd "$d" && pwd -P)"
    [[ "$path" =~ ^/private/var/db/muyu-npu/[a-zA-Z0-9._-]+$ &&
       "$(stat -f '%u:%Lp' "$path")" == 0:700 ]] || exit 1
done
run="$(bash ane-service.sh start)"
trap 'bash ane-service.sh stop' EXIT
frames=0
calls=0
predict() {
    local log="$run/$frames.log"
    (cd "$1" && bash check-native-plan.sh) >"$log" 2>&1 || { cat "$log"; return 1; }
    grep -E "^scores=$2/$2 .*ANE_preferred=2/2$" "$log"
    grep '^Core ML exit=0 ' "$log"
    grep -q "^loaded .* after frames=$frames HMX=$calls$" "$run/worker.log"
    frames=$((frames+100))
    calls=$((calls+$3))
}
predict "$1" 1000 700
predict "$2" 102400 200
predict "$3" 102400 200
predict "$1" 1000 700
bash ane-service.sh stop
trap - EXIT
for ((i=0; i<50; i++)); do
    grep -q '^native frames=' "$run/worker.log" && break
    sleep 0.1
done
grep -Fx "native frames=$frames HMX=$calls status=0x0" "$run/worker.log"
rc=0
(cd "$1" && bash check-native-plan.sh) >"$run/released.log" 2>&1 || rc=$?
[[ "$rc" == 9 ]]
grep -Fx 'Core ML exit=9 CDSP delta invokes=0 ok=0 errors=0 faults=0' "$run/released.log"
