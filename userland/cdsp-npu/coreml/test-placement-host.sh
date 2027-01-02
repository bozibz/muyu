#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline projection tests. Core ML placement varies by hardware and OS.
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export PYTHONDONTWRITEBYTECODE=1
flags=(-O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
       -I../include -I../../../drivers/soc/cdsp -DMUYU_CDSP_HOST_MOCK -DMUYU_IMAGE_MAPPED_BATCH -ffunction-sections)
xcrun clang "${flags[@]}" -c ../tests/espresso_graph_host.c -o "$tmp/graph.o"
for format in Espresso MIL; do
    extra=()
    if [[ "$format" == MIL ]]; then extra+=(-DMUYU_MIL_TEST); fi
    xcrun clang "${flags[@]}" ${extra[@]+"${extra[@]}"} -fobjc-arc -Wl,-dead_strip \
        MuyuDensePair.m "Muyu$format.m" espresso_test.m "$tmp/graph.o" \
        -framework Foundation -framework CoreML -o "$tmp/$format"
done
"${PYTHON:-python3}" make_placement.py "$tmp"
for name in n64x256x128x3 ep16 ep32; do
    ext=mlmodel
    format=Espresso
    if [[ $name == n64x256x128x3 ]]; then ext=mlpackage; format=MIL; fi
    dir="$tmp/$name"
    xcrun coremlcompiler compile "$dir/Standard.$ext" "$dir" >/dev/null
    log=$(cd "$dir" && "$tmp/$format" --first)
    grep -Fxq "$format evaluations=1 HMX calls=192 scores=8192/8192" <<<"$log"
    grep -Fxq 'simulated mapped graphs=1 RPCs=3' <<<"$log"
    echo "$name matched 8192 scores with 192 simulated products in 3 mapped submissions"
done
python3 - "$tmp" <<'PY'
from pathlib import Path
import json
import struct
import subprocess
import sys

root = Path(sys.argv[1])
src = root / "ep32/Standard.mlmodelc"
net = json.loads((src / "model.espresso.net").read_bytes())
weights = (src / "model.espresso.weights").read_bytes()
layer = net["layers"][0]
key = layer["blob_weights"]
# Locate the real coefficient record, including any compiler padding slots.
count, = struct.unpack_from("<Q", weights)
pos = 8 + 16*count
for i in range(count):
    idx, size = struct.unpack_from("<QQ", weights, 8+i*16)
    if idx == key:
        break
    pos += size
else:
    raise RuntimeError("missing FP32 matrix")

def reject(blob):
    (src / "model.espresso.weights").write_bytes(blob)
    (src / "model.espresso.net").write_text(json.dumps(net))
    run = subprocess.run([root / "Espresso", "--validate"], cwd=src.parent, capture_output=True)
    if run.returncode != 1 or b"org.muyu.Espresso" not in run.stderr:
        raise RuntimeError((run.returncode, run.stdout, run.stderr))

for value in [1.0001, 65536., float("nan"), float("inf")]:
    reject(weights[:pos] + struct.pack("<f", value) + weights[pos+4:])
layer["blob_weights_f16"] = key
reject(weights)
del layer["blob_weights_f16"]
layer["blob_weights"] = net["layers"][1]["blob_weights"]
reject(weights)
print("Lossy, overflowing, nonfinite, ambiguous and aliased FP32 matrices rejected")
PY
