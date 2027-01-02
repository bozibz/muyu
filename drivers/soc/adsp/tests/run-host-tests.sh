#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/adsp-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
cc=${CC:-cc}
cxx=${CXX:-c++}
san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/FatVolume.c" -o "$out/fat.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/QcomMdt.c" -o "$out/mdt.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/QcomQmp.c" -o "$out/qmp.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/QcomSmem.c" -o "$out/smem.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/Sm8750Scm.c" -o "$out/scm.o"
"$cxx" -std=c++20 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -I"$root/common/include" \
  "$root/soc/adsp/tests/adsp_parsers_host.cpp" \
  "$out/fat.o" "$out/mdt.o" "$out/qmp.o" "$out/smem.o" "$out/scm.o" -o "$out/adsp_parsers_host"
"$out/adsp_parsers_host"

"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/QcomGlink.c" -o "$out/glink.o"
"$cxx" -std=c++20 -Wall -Wextra -Werror $san -I"$root/soc/adsp" \
  "$root/soc/adsp/tests/adsp_progress_host.cpp" "$out/glink.o" -o "$out/adsp_progress_host"
"$out/adsp_progress_host"

"$cc" -std=c11 -Wall -Wextra -Werror -DSAR_CHECK $san -I"$root/soc/adsp" -c "$root/soc/adsp/SensorsArena.c" -o "$out/arena.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/SensorsPack.c" -o "$out/pack.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/SensorsLoad.c" -o "$out/load.o"
"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/SensorsRpc.c" -o "$out/rpc.o"
"$cxx" -std=c++20 -Wall -Wextra -Werror -DSAR_CHECK $san -I"$root/soc/adsp" -I"$root/common/include" \
  "$root/soc/adsp/tests/sensors_rpc_host.cpp" \
  "$out/arena.o" "$out/pack.o" "$out/load.o" "$out/rpc.o" "$out/fat.o" -o "$out/sensors_rpc_host"
"$out/sensors_rpc_host"

"$cxx" -std=c++20 -Wall -Wextra -Werror $san -I"$root/soc/adsp" \
  "$root/soc/adsp/tests/adsp_handover_host.cpp" -o "$out/adsp_handover_host"
"$out/adsp_handover_host"

"$cc" -std=c11 -Wall -Wextra -Werror $san -I"$root/soc/adsp" -c "$root/soc/adsp/QcomSmp2p.c" -o "$out/smp2p.o"
"$cxx" -std=c++20 -Wall -Wextra -Werror $san -I"$root/soc/adsp" \
  "$root/soc/adsp/tests/adsp_sleepstate_host.cpp" "$out/smp2p.o" -o "$out/adsp_sleepstate_host"
"$out/adsp_sleepstate_host"

"$cxx" -std=c++20 -Wall -Wextra -Werror $san -I"$root/soc/adsp" \
  "$root/soc/adsp/tests/adsp_power_clients_host.cpp" -o "$out/adsp_power_clients_host"
"$out/adsp_power_clients_host"
