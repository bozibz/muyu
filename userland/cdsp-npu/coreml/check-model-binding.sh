#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run in the trusted staged fixture directory. Pass the directory of
# another model with the same shapes but different weights.
set -euo pipefail
here="$(pwd -P)"
other="$(cd "${1:?alternate fixture directory required}" && pwd -P)"
[[ "$other" != "$here" && "$EUID" == 0 ]] || exit 1
for d in "$here" "$other"; do
    [[ "$d" =~ ^/private/var/db/muyu-npu/[a-zA-Z0-9._-]+$ && "$(stat -f '%u:%Lp' "$d")" == 0:700 ]] || exit 2
    [[ -x "$d/muyu-coreml-plan" && -f "$d/digits.json" ]] || exit 3
done
for name in net shape; do
    cmp "Standard.mlmodelc/model.espresso.$name" "$other/Standard.mlmodelc/model.espresso.$name"
done
if cmp -s Standard.mlmodelc/model.espresso.weights "$other/Standard.mlmodelc/model.espresso.weights"; then
    echo "expected different weights" >&2
    exit 4
fi
tmp="$(mktemp -d "$here/binding.XXXXXXXX")"
mkfifo "$tmp/stop"
exec 4<>"$tmp/stop"
./muyu-ane-model-worker <"$tmp/stop" 4>&- >"$tmp/worker.log" 2>&1 &
pid=$!
close_worker() {
    echo stop >&4
    wait "$pid"
}
trap close_worker EXIT
for ((i=0; i<100; i++)); do
    if grep -q '^registered Espresso' "$tmp/worker.log"; then break; fi
    kill -0 "$pid" || break
    sleep 0.1
done
cat "$tmp/worker.log"
grep -q '^registered Espresso' "$tmp/worker.log" || exit 5
resident_status=0
check() {
    echo "$1"
    local rc=0
    (cd "$2" && bash "$here/check-native-plan.sh") || rc=$?
    [[ "$rc" == 0 || "$rc" == 9 ]] || return "$rc"
    if [[ "$1" == resident ]]; then
        resident_status=$rc
    elif [[ "$rc" != 9 ]]; then
        echo "unexpected DSP activity for $1" >&2
        return 24
    fi
}
check alternate "$other"
check resident "$here"
trap - EXIT
close_worker
check released "$here"
tail -1 "$tmp/worker.log"
if [[ "$resident_status" == 0 ]]; then
    grep -Eq '^native frames=100 HMX=[1-9][0-9]* status=0x0$' "$tmp/worker.log" || exit 25
fi
exit "$resident_status"
