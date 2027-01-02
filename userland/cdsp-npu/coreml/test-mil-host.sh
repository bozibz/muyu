#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Use the same local compiled fixtures as the device tests. No DSP transport.
set -euo pipefail
fixtures="$(cd "${1:?path to compiled ML Program fixtures}" && pwd -P)"
if [[ -n "${2:-}" ]]; then snapshots="$(cd "$2" && pwd -P)"; fi
if [[ -n "${NEURAL_MLP:-}" ]]; then neural="$(cd "$NEURAL_MLP" && pwd -P)"; fi
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=(-O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
       -I../include -I../../../drivers/soc/cdsp -DMUYU_CDSP_HOST_MOCK -ffunction-sections)
xcrun clang "${flags[@]}" -c ../tests/espresso_graph_host.c -o "$tmp/graph.o"
xcrun clang "${flags[@]}" -DMUYU_MIL_TEST -fobjc-arc -Wl,-dead_strip MuyuDensePair.m MuyuMIL.m espresso_test.m \
    "$tmp/graph.o" -framework Foundation -framework CoreML -o "$tmp/host"
models=(mproject mravg mrmax mrpost mdown mdownp mpoint msame9 msame10 gdw gdws g2 g4 g8)
for model in "${models[@]}"; do
    log="$(cd "$fixtures/$model" && "$tmp/host")"
    echo "$model ${log/HMX calls/simulated tiles}"
done
python3 - "$tmp" "$fixtures" <<'PY'
from pathlib import Path
import subprocess
import sys

tmp, fixtures = map(Path, sys.argv[1:])
src = fixtures / "mproject/Standard.mlmodelc"
dst = tmp / "Standard.mlmodelc"
(dst / "weights").mkdir(parents=True)
mil = (src / "model.mil").read_bytes()
blob = (src / "weights/weight.bin").read_bytes()

def check(text, weights, status=1):
    (dst / "model.mil").write_bytes(text)
    (dst / "weights/weight.bin").write_bytes(weights)
    run = subprocess.run([tmp / "host", "--validate"], cwd=tmp, capture_output=True)
    if run.returncode != status:
        raise RuntimeError((run.returncode, run.stdout, run.stderr))

check(mil, blob, 0)
for offset in [0, 4, 64, 68, 72, 80, 88]:
    broken = bytearray(blob)
    broken[offset] ^= 1
    check(mil, broken)
check(mil, blob[:-1])
check(mil, blob + b'X')
check(mil, blob[:128] + b'\\x00\\x7c' + blob[130:])
for old, new in [(b'(64)))', b'(128)))'), (b'weights/weight.bin', b'weights/other.bin'),
                 (b' = add(', b' = mul('), (b'x = conv_3_cast_fp16', b'x = missing'),
                 (b' = relu(', b' = tanh('), (b' -> (result);', b' -> (image);'),
                 (b'conv_1_groups_0 =', b'conv_0_groups_0 =')]:
    if old not in mil:
        raise ValueError(old)
    check(mil.replace(old, new, 1), blob)
print("MIL blob, edge and operator rejection checks passed")

# Two projections share the same matrix and bias. A stale input edge,
# aliasing the same external buffer, or skipping the ReLU changes the result.
# Rotate columns within each row to distinguish [batch, features] from CHW.
import json
import struct

blob = bytearray(struct.pack("<II56x", 2, 2))
def emit(name, shape, values):
    offset = len(blob)
    data = values if isinstance(values, bytes) else struct.pack(f"<{len(values)}e", *values)
    blob.extend(struct.pack("<IIQQ40x", 0xdeadbeef, 1, len(data), offset + 64))
    blob.extend(data)
    ty = f"tensor<fp16, [{shape}]>"
    return (f'            {ty} {name} = const()[name = tensor<string, []>("{name}"), val = {ty}'
            f'(BLOBFILE(path = tensor<string, []>("@model_path/weights/weight.bin"), '
            f'offset = tensor<uint64, []>({offset})))];')

def op(name, expr, shape="64, 256"):
    return f'            tensor<fp16, [{shape}]> {name} = {expr}[name = tensor<string, []>("{name}")];'

matrix = emit("W", "256, 256", [int((i+1)%256 == j) for i in range(256) for j in range(256)])
bias = emit("B", "256", [1]*256)
text = "\n".join(["program(1.0)", mil.splitlines()[1].decode(), "{",
    "    func main<ios16>(tensor<fp16, [64, 256]> x) {", matrix, bias,
    op("a", "linear(bias = B, weight = W, x = x)"), op("b", "relu(x = a)"),
    op("y", "linear(bias = B, weight = W, x = b)"), "        } -> (y);", "}"]).encode()
check(text, blob, 0)
pixels = [i % 7 - 3 for i in range(64*256)]
expected = [max(0, pixels[256*r+(c+2)%256]+1)+1 for r in range(64) for c in range(256)]
(tmp / "digits.json").write_text(json.dumps([dict(pixels=pixels, scores=expected)]))
subprocess.run([tmp / "host", "--first"], cwd=tmp, check=True)
for old, new in [(b"x = b)", b"x = x)"), (b"weight = W", b"weight = B"),
                 (b"bias = B", b"bias = W"), (b"relu(", b"tanh("),
                 (b"64, 256", b"63, 256"), (b"-> (y)", b"-> (b)")]:
    assert old in text
    check(text.replace(old, new, 1), blob)
check(text, blob[:-1])
check(text, blob[:128]+b"\x00\x7c"+blob[130:])
print("MIL batched linear, shared coefficients and rejection checks passed")

# Keep scalar constants strongly typed. The two casts in a compiled FP32
# entry use operation names that differ from their output value names.
def literal(name, dtype, value):
    t = f'tensor<{dtype}, []>'
    return f'            {t} {name} = const()[name = tensor<string, []>("{name}"), val = {t}({value})];'

chain = "\n".join(["program(1.0)", mil.splitlines()[1].decode(), "{",
    "    func main<ios16>(tensor<fp32, [64, 256]> x) {", matrix, bias,
    literal("lo", "string", '"fp16"'), literal("hi", "string", '"fp32"'),
    op("h", "cast(dtype = lo, x = x)").replace('("h")', '("cast_1")'),
    op("a", "linear(bias = B, weight = W, x = h)"),
    literal("mode", "string", '"EXACT"'), op("b", "gelu(mode = mode, x = a)"),
    op("c", "linear(bias = B, weight = W, x = b)"),
    literal("axis", "int32", "-1"), op("p", "softmax(axis = axis, x = c)"),
    op("y", "cast(dtype = hi, x = p)").replace('("y")', '("cast_0")').replace('fp16', 'fp32'),
    "        } -> (y);", "}"]).encode()
for mode in (b"EXACT", b"TANH_APPROXIMATION", b"SIGMOID_APPROXIMATION"):
    check(chain.replace(b"EXACT",mode), blob, 0)
for old, new in [(b'EXACT', b'UNKNOWN'), (b'mode = mode,', b'mode = hi,'),
                 (b'axis = axis,', b'axis = mode,'), (b'(-1)', b'(0)'),
                 (b'int32', b'fp16'), (b'dtype = lo,', b'dtype = hi,'),
                 (b'dtype = hi,', b'dtype = lo,'), (b'hi, x = p', b'hi, x = c'),
                 (b'x = h)', b'x = x)'), (b'fp32, [64, 256]> y', b'fp16, [64, 256]> y'),
                 (b'            tensor<int32', (op("bad", "relu(x = b)")+"\n            tensor<int32").encode())]:
    assert old in chain
    check(chain.replace(old, new, 1), blob)
print("MIL cast pair, GELU modes, Softmax axis and stale edges checked")

# Three different 1024 x 1024 matrices exceed the old 4 MiB file cap.
# Four logical projections fit exactly, even though only three matrices
# are stored. A fifth must not allocate another copy of the first matrix.
blob = bytearray(struct.pack("<II56x", 4, 2))
defs = ["program(1.0)", mil.splitlines()[1].decode(), "{",
        "    func main<ios16>(tensor<fp16, [1, 1024]> x) {"]
for index in range(3):
    payload = struct.pack("<e", index+1) + bytes(1024*1024*2-2)
    defs.append(emit(f"W{index}", "1024, 1024", payload))
defs.append(emit("B", "1024", bytes(2048)))
assert 4*1024*1024 < len(blob) < 8*1024*1024
previous = "x"
for index in range(5):
    name = f"v{index}"
    defs.append(op(name, f"linear(bias = B, weight = W{index%3}, x = {previous})", "1, 1024"))
    previous = name
    if index >= 2:
        graph = "\n".join([*defs, f"        }} -> ({name});", "}"]).encode()
        check(graph, blob, int(index == 4))
        if index == 2:
            check(graph, blob[:-1])
            check(graph, blob.ljust(8*1024*1024+1, b"\0"))
print("MIL large weight file and expanded shared matrix limits passed")
PY

# Optional unmodified NeuralMLP. Keep generated inputs and scores outside the model.
if [[ -n "${neural:-}" ]]; then
    mkdir "$tmp/rows"
    ln -s "$neural" "$tmp/rows/Standard.mlmodelc"
    for seed in 937 938 939; do
        for distribution in ternary continuous; do
            opts=(--seed "$seed")
            if [[ "$distribution" == continuous ]]; then opts+=(--continuous); fi
            "${PYTHON:-python3}" make_native_rows.py "$neural" "$tmp/rows" "${opts[@]}"
            log="$(cd "$tmp/rows" && "$tmp/host" --first)"
            echo "NeuralMLP $seed $distribution ${log/HMX calls/simulated tiles}"
        done
    done
fi

# Optional trusted snapshots exported from this test client's compiler cache.
if [[ -n "${2:-}" ]]; then
    xcrun clang "${flags[@]}" -fobjc-arc -Wl,-dead_strip test_mil_cache.m MuyuMIL.m MuyuAneCache.m \
        -framework Foundation -framework CoreML -o "$tmp/cachecheck"
    for model in "${models[@]}"; do
        others=()
        for other in "${models[@]}"; do
            if [[ "$other" != "$model" ]]; then
                others+=("$fixtures/$other/Standard.mlmodelc")
            fi
        done
        "$tmp/cachecheck" "$snapshots/$model" "$fixtures/$model/Standard.mlmodelc" "${others[@]}"
    done
fi
