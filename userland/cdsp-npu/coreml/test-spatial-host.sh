#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The reference tile is CPU-only. These results cannot establish DSP usage.
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=(-O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
       -I../include -I../../../drivers/soc/cdsp -DMUYU_CDSP_HOST_MOCK -ffunction-sections)
xcrun clang "${flags[@]}" -c ../tests/espresso_graph_host.c -o "$tmp/graph.o"
xcrun clang "${flags[@]}" -fobjc-arc -Wl,-dead_strip MuyuDensePair.m MuyuEspresso.m espresso_test.m \
    "$tmp/graph.o" -framework Foundation -framework CoreML -o "$tmp/host"
for k in 1 3; do
    for w in 9 10; do
        dir="$tmp/k$k-w$w"
        python3 make_conv.py "$dir" "$k" --width "$w" --stride 2 --project
        xcrun coremlcompiler compile "$dir/Standard.mlmodel" "$dir" >/dev/null
        log=$(cd "$dir" && "$tmp/host")
        echo "host k=$k width=$w ${log/HMX calls/simulated tiles}"
    done
done
for dims in "8 8" "7 9"; do
    read -r h w <<<"$dims"
    dir="$tmp/max-$h-$w"
    python3 make_head.py "$dir" "$h" "$w" --maximum
    xcrun coremlcompiler compile "$dir/Standard.mlmodel" "$dir" >/dev/null
    log=$(cd "$dir" && "$tmp/host")
    echo "host global max ${h}x$w ${log/HMX calls/simulated tiles}"
done
for order in chw hwc; do
    dir="$tmp/flat-$order"
    python3 make_head.py "$dir" 5 7 --flatten "$order"
    xcrun coremlcompiler compile "$dir/Standard.mlmodel" "$dir" >/dev/null
    log=$(cd "$dir" && "$tmp/host")
    echo "host flatten $order ${log/HMX calls/simulated tiles}"
done
python3 - "$dir" "$tmp/host" <<'NEGATIVE'
from pathlib import Path
import json
import subprocess
import sys

root, host = map(Path, sys.argv[1:])
net = root / "Standard.mlmodelc/model.espresso.net"
original = net.read_bytes()
try:
    for key, value in [("mode", 2), ("nd_axis", 1), ("bottom", "image"), ("extra", 1)]:
        obj = json.loads(original)
        layer = next(x for x in obj["layers"] if x["type"] == "flatten")
        layer[key] = value
        net.write_text(json.dumps(obj))
        run = subprocess.run([host, "--validate"], cwd=root, capture_output=True)
        if run.returncode != 1:
            raise RuntimeError((key, run.returncode, run.stderr))
finally:
    net.write_bytes(original)
print("host invalid flatten modes, axes and edges rejected")
NEGATIVE
for mode in avg max post; do
    dir="$tmp/res-$mode"
    opts=(--pool "$mode")
    if [[ "$mode" == post ]]; then opts=(--post-relu --pool max); fi
    python3 make_residual.py "$dir" --project "${opts[@]}"
    xcrun coremlcompiler compile "$dir/Standard.mlmodel" "$dir" >/dev/null
    log=$(cd "$dir" && "$tmp/host")
    echo "host residual $mode ${log/HMX calls/simulated tiles}"
done
xcrun clang "${flags[@]}" -fobjc-arc -Wl,-dead_strip -DMUYU_IMAGE_MAPPED_BATCH MuyuDensePair.m test_batched_linear.m \
    "$tmp/graph.o" -framework Foundation -framework CoreML -o "$tmp/linear"
"$tmp/linear"
