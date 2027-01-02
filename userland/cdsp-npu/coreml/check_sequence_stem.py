# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Independent HWC reference for the orientation model convolutional stem."""
import json
import sys
from pathlib import Path

import numpy as np

from check_quantized import decode


def stem_reference(mil, weights, image):
    tensors = decode(mil.read_text(), weights.read_bytes())
    return evaluate(tensors, image)


def espresso_reference(net, weights, image):
    layers = json.loads(net.read_text())["layers"][:16]
    data = weights.read_bytes()
    count = int.from_bytes(data[:8], "little")
    table = np.frombuffer(data, "<u8", 2*count, 8).reshape(-1, 2)
    pos = 8 + 16 * count
    blobs = {}
    for index, size in table[:64].tolist():
        blobs[index] = data[pos:pos+size]
        pos += size
    tensors = {}
    for i, layer in enumerate(x for x in layers if x["type"] == "convolution"):
        shape = tuple(layer[k] for k in ("C", "K", "Ny", "Nx"))
        if "blob_weights" in layer:
            w = np.frombuffer(blobs[layer["blob_weights"]], "<f4").reshape(shape)
        else:
            q = np.frombuffer(blobs[layer["quantization_lut_weights_blob"]], "u1").reshape(shape)
            lo, hi = np.frombuffer(blobs[layer["quantization_ranges_blob"]], "<f4").reshape(2, -1)
            np.testing.assert_allclose(hi, -lo * (127/128), rtol=2e-7)
            w = (q.astype(np.float32)-128) * (-lo[:, None, None, None]/128)
        b = np.frombuffer(blobs[layer["blob_biases"]], "<f4")
        tensors[f"const_{2*i}_to_fp160"] = w.astype("<f2")
        tensors[f"const_{2*i+1}_to_fp160"] = b.astype("<f2")
    return evaluate(tensors, image)


def evaluate(tensors, image):
    x = image.reshape(32, -1, 1)
    layer = 0
    windows = np.lib.stride_tricks.sliding_window_view
    for depth, kernel, stride, pad in [(2, 2, 2, 0), (2, 2, 2, 0), (3, 2, 1, 1),
                                       (3, 2, 1, 0), (1, 1, 1, 0)]:
        for _ in range(depth):
            w = tensors[f"const_{2*layer}_to_fp160"].astype(np.float64)
            b = tensors[f"const_{2*layer+1}_to_fp160"].astype(np.float64)
            layer += 1
            k = w.shape[2]
            border = ((k-1)//2, k//2)
            padded = np.pad(x, (border, border, (0, 0)))
            patches = windows(padded, (k, k), axis=(0, 1))
            y = np.einsum("hwcij,ocij->hwo", patches.astype(np.float64), w) + b
            x = np.maximum(y, 0).astype("<f2")
        padded = np.pad(x, ((0, 0), (pad, pad), (0, 0)), constant_values=-np.inf)
        x = windows(padded, (2, kernel), axis=(0, 1))[::2, ::stride].max(axis=(-2, -1))
    return x


def check(mil, weights, source, result):
    reference = espresso_reference if mil.suffix in (".net", ".json") else stem_reference
    x = reference(mil, weights, np.fromfile(source, "<f2"))
    assert np.isfinite(x).all() and np.any(x)
    actual = np.fromfile(result, "<f2").reshape(x.shape)
    np.testing.assert_array_equal(actual, x)
    print(f"exact={x.size} shape={x.shape}")


if __name__ == "__main__":
    check(*map(Path, sys.argv[1:]))
