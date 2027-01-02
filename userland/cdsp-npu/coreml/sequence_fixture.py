# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test sequence decoding and the orientation stem without a device compiler cache."""
from pathlib import Path
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np


def generate(root):
    rng = np.random.default_rng(4901)
    blob = bytearray(64)
    records = 0
    lines = ["program(1.3)"]

    def operand(array):
        nonlocal records
        records += 1
        blob.extend(bytes(-len(blob) % 64))
        offset = len(blob)
        fp = array.dtype == np.float16
        kind = "fp16" if fp else "uint8"
        blob.extend(struct.pack("<8Q", 0xdeadbeef | ((1 if fp else 3) << 32),
                                array.nbytes, offset + 64, 0, 0, 0, 0, 0))
        blob.extend(array.tobytes())
        return (f'tensor<{kind}, {list(array.shape)}>(BLOBFILE(path = '
                f'string("@model_path/weights1.bin"), offset = uint64({offset})))')

    def tensor(i, shape):
        axis = [shape[0]] + [1] * (len(shape) - 1)
        data = operand(rng.integers(124, 133, size=shape, dtype=np.uint8))
        zero = operand(np.full(axis, 128, dtype=np.uint8))
        scale = operand(np.full(axis, 1 / 128, dtype=np.float16))
        lines.append(f"            tensor<fp16, {shape}> const_{i}_to_fp160 = "
                     f"constexpr_blockwise_shift_scale(data = {data}, offset = {zero}, scale = {scale})"
                     "[groupId = dict<uint32, uint64>({{2, 1}, {7, 2}}), "
                     f"milId = uint64({i})];")

    channels = 1
    for layer, out in enumerate([24, 24, 48, 48, 96, 96, 96, 192, 192, 192, 192]):
        k = 2 if layer == 10 else 3
        tensor(2 * layer, [out, channels, k, k])
        tensor(2 * layer + 1, [out])
        channels = out
    tensor(22, [16, 32])
    beta = operand(np.zeros(16, dtype=np.float16))
    gamma = operand(np.ones(16, dtype=np.float16))
    lines.append("            tensor<fp16, [4, ?, 16]> norm = layer_norm("
                 f"axes = tensor<int32, [1]>([-1]), beta = {beta}, epsilon = fp16(0x1p-12), "
                 f'gamma = {gamma}, x = data)[milId = uint64(23), name = string("norm")];')
    tensor(24, [8, 16, 3])
    struct.pack_into("<II", blob, 0, records, 2)
    mil, weights = root / "model.mil", root / "weights1.bin"
    mil.write_text("\n".join(lines) + "\n")
    weights.write_bytes(blob)
    return mil, weights


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        inputs = generate(Path(tmp))
        for test in ("test-sequence-weights.sh", "test-sequence-stem.sh"):
            subprocess.run(["bash", Path(__file__).with_name(test), *inputs], check=True,
                           env=dict(os.environ, PYTHON=sys.executable, PYTHONDONTWRITEBYTECODE="1"))
