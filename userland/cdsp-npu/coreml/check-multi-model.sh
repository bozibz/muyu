#!/bin/bash
# Run as root with an absolute path to the staged client and fixtures.
set -euo pipefail
pgrep -i bench && exit 3
[[ $# -ge 1 && $# -le 2 && $1 == /* ]] || exit 64
dir=$1
models=("$dir/hb256x512x256x3" "$dir/geb256x512x256x3" "$dir/sfb256x784x512x10x3")
count=${2:-3}
# Three rounds. The 224-product transport drains at operator boundaries.
# Per model the first three need 15, 28 and 14 RPCs, then 28 each.
case $count in
    --parallel) count=3; products=35640; rpcs=171; expected_loads=3 ;;
    3) products=35640; rpcs=171; expected_loads=3 ;;
    4) products=53784; rpcs=255; expected_loads=16 ;;
    5) products=72072; rpcs=339; expected_loads=20 ;;
    *) exit 64 ;;
esac
if (( count >= 4 )); then models+=("$dir/gtb256x512x256x3"); fi
if (( count == 5 )); then models+=("$dir/gsfb256x512x256x3"); fi
expected=$((3 * ${#models[@]}))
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
before=$(snapshot)
read -r faults inv ok err maps unmaps <<<"$before"
read -r pid frames calls exits listener remote < "$stats"
read -r owner rpc < "${stats%/*}/products.stats"
read -r -a loads < "${stats%/*}/loads.stats"
[[ $owner == "$pid" && ${loads[0]} == "$pid" ]] || exit 4
client=("$dir/multi")
if [[ ${2:-} == --parallel ]]; then client+=(--parallel); fi
launchctl asuser "$uid" sudo -H -n -u "$user" "${client[@]}" "${models[@]}"
sleep 2
after=$(snapshot)
read -r faults2 inv2 ok2 err2 maps2 unmaps2 <<<"$after"
read -r pid2 frames2 calls2 exits2 listener2 remote2 < "$stats"
read -r owner rpc2 < "${stats%/*}/products.stats"
read -r -a current < "${stats%/*}/loads.stats"
[[ $pid2 == "$pid" && $owner == "$pid" && ${current[0]} == "$pid" ]] || exit 5
printf 'frames=%d products=%d RPCs=%d loads=%d exits=%d maps=%d unmaps=%d retries=%d/%d\n' \
    "$((frames2-frames))" "$((calls2-calls))" "$((rpc2-rpc))" "$((current[8]-loads[8]))" \
    "$((exits2-exits))" "$((maps2-maps))" "$((unmaps2-unmaps))" "$((listener2-listener))" "$((remote2-remote))"
(( frames2-frames == expected && calls2-calls == products && rpc2-rpc == rpcs &&
   current[8]-loads[8] == expected_loads )) || exit 6
(( exits2-exits == expected && maps2-maps == 5*expected && unmaps2-unmaps == 5*expected &&
   faults2 == faults )) || exit 7
(( listener2 == listener && remote2 == remote && err2-err == expected &&
   ok2-ok == rpcs+12*expected && inv2-inv == rpcs+13*expected )) || exit 8
