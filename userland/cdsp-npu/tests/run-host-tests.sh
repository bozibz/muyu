#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu

npu_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
repo_root=$(CDPATH= cd -- "$npu_dir/../.." && pwd)
abi_dir="$repo_root/drivers/soc/cdsp"

out=$(mktemp -d "${TMPDIR:-/tmp}/muyu-cdsp-npu-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

cc=${CC:-cc}
cxx=${CXX:-c++}
warn="-O2 -Wall -Wextra -Werror"
san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g"
inc="-I$npu_dir/include -I$abi_dir"

# 1. Compile C11 userland sources cleanly with ASan+UBSan (host mock mode)
"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK $inc \
  -c "$npu_dir/src/libcdsprpc.c" -o "$out/libcdsprpc.o"

"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK $inc \
  -c "$npu_dir/src/muyu_npud.c" -o "$out/muyu_npud.o"

"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK -DMUYU_NPU_PROBE_NO_MAIN $inc \
  -c "$npu_dir/src/muyu_npu_probe.c" -o "$out/muyu_npu_probe.o"

"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK $inc \
  -c "$npu_dir/src/muyu_compute.c" -o "$out/muyu_compute.o"

# 2. Compile C++20 ANE gate cleanly with ASan+UBSan
"$cxx" -std=c++20 $warn $san $inc \
  -c "$npu_dir/src/muyu_ane_gate.cpp" -o "$out/muyu_ane_gate.o"

# 3. Compile and run host verification binary
"$cxx" -std=c++20 $warn $san $inc \
  "$npu_dir/tests/cdsp_npu_host.cpp" \
  "$out/libcdsprpc.o" "$out/muyu_compute.o" "$out/muyu_npud.o" "$out/muyu_npu_probe.o" "$out/muyu_ane_gate.o" \
  -pthread -o "$out/cdsp_npu_host"

"$out/cdsp_npu_host"

"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK $inc \
  "$npu_dir/tests/loader_host.c" "$out/libcdsprpc.o" -pthread -o "$out/loader_host"
"$out/loader_host"

# All transport and HMX actions terminate in the in-memory mock.
printf '\177ELF%060d' 0 > "$out/fixture.elf"
"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK $inc \
  "$npu_dir/tests/dense3_mock.c" "$npu_dir/tests/dense3_host.c" "$abi_dir/MuyuCdspCore.c" \
  "$out/muyu_compute.o" "$out/libcdsprpc.o" -pthread -o "$out/dense3_host"
MUYU_CDSP_SHELL_PATH="$out/fixture.elf" "$out/dense3_host" "$out/fixture.elf"
# Run the device benchmark with the transport and the HMX ISA mocked.
"$cc" -std=c11 $warn $san $inc "$npu_dir/tests/dense3_accounting_host.c" -o "$out/dense3_accounting_host"
"$out/dense3_accounting_host"
"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK -DMUYU_DENSE3_TEST_MAIN $inc \
  "$npu_dir/tests/dense3_mock.c" "$npu_dir/tests/dense3_device.c" "$abi_dir/MuyuCdspCore.c" \
  "$out/muyu_compute.o" "$out/libcdsprpc.o" -pthread -o "$out/dense3_device_host"
MUYU_CDSP_SHELL_PATH="$out/fixture.elf" "$out/dense3_device_host" "$out/fixture.elf" > "$out/dense3_device.json"
python3 - "$out/dense3_device.json" <<'PYTEST'
import json, sys
r=json.load(open(sys.argv[1]))
assert r['backend']=='mock' and not r['hmx_proven'] and r['idle_after']
assert not r['transport_clean']
v=r['accounting']
assert v['predictions']==6 and v['clean_exits']>=2
assert v['balanced'] and v['ok']==r['calls_after']-r['calls_before']
assert v['nonzero']==v['total']-v['ok'] and v['maps']==v['unmaps']
assert not (v['listener_retries'] or v['remote_retries'] or v['faults'] or v['gate_rejections'])
assert [s['hash'] for s in r['seeds']]==['21cdb8d4882c3b0f','934b2d9ed6c55172']
assert all(s['products_per_inference']==164 and s['close_status']==0 for s in r['seeds'])
PYTEST
"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK -DMUYU_DENSE3_ORDERED $inc \
  "$npu_dir/tests/dense3_mock.c" "$npu_dir/tests/dense3_host.c" "$abi_dir/MuyuCdspCore.c" \
  "$out/muyu_compute.o" "$out/libcdsprpc.o" -pthread -o "$out/ordered_host"
MUYU_CDSP_SHELL_PATH="$out/fixture.elf" "$out/ordered_host" "$out/fixture.elf"
"$cc" -std=c11 $warn $san -DMUYU_CDSP_HOST_MOCK -DMUYU_DENSE3_COMPACT $inc \
  "$npu_dir/tests/dense3_mock.c" "$npu_dir/tests/dense3_host.c" "$abi_dir/MuyuCdspCore.c" \
  "$out/muyu_compute.o" "$out/libcdsprpc.o" -pthread -o "$out/compact_host"
MUYU_CDSP_SHELL_PATH="$out/fixture.elf" "$out/compact_host" "$out/fixture.elf"
"$cc" -std=c11 $warn $san $inc "$npu_dir/tests/compact_weights.c" -o "$out/compact_weights"
"$out/compact_weights"
if [ "$(uname -s)-$(uname -m)" = "Darwin-arm64" ]; then
  # Hardware-FMA oracle for every input/accumulator/coefficient triple.
  "$cc" -std=c11 -O3 -Wall -Wextra -Werror -fblocks "$npu_dir/tests/ordered_half_exhaustive.c" -o "$out/lanes"
  "$out/lanes"
fi

"$cc" -std=c11 $warn $san $inc "$npu_dir/coreml/test_ane_boot.c" -o "$out/ane_boot"
"$out/ane_boot"
