# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Independent NumPy reference for the MIL orientation sequence encoder."""
import re
import sys
from pathlib import Path

import numpy as np

from check_quantized import decode


def half(x):
    return x.astype("<f2").astype(np.float64)


def encoder_reference(mil, weights, stem, positions):
    text = mil.read_text()
    blob = weights.read_bytes()
    tensors = decode(text, blob)
    x = stem.astype(np.float64).reshape(-1, 192)
    pe = np.fromfile(positions, "<f2").reshape(5000, 128)[:len(x)]
    ops = iter(line for line in text.splitlines()
               if " = linear(" in line or " = conv(" in line and "tensor<int32, [1]>" in line)
    norms = iter(line for line in text.splitlines() if " = layer_norm(" in line)

    def matrix(a):
        line = next(ops)
        w = tensors[re.search(r'weight = (\w+)', line)[1]].astype(np.float64)
        b = tensors[re.search(r'bias = (\w+)', line)[1]]
        return half(a @ w.reshape(len(b), -1).T + b)

    def norm(a):
        line = next(norms)
        beta, gamma = [np.frombuffer(blob, "<f2", 128, int(off) + 64)
                       for off in re.findall(r'offset = uint64\((\d+)\)', line)]
        eps = float.fromhex(re.search(r'epsilon = fp16\(([^)]+)', line)[1])
        return half((a - a.mean(-1, keepdims=True)) / np.sqrt(a.var(-1, keepdims=True) + eps) * gamma + beta)

    def correlate(a):
        kernel = tensors[re.search(r'weight = (\w+)', next(ops))[1]][:, 0, :]
        patches = np.lib.stride_tricks.sliding_window_view(
            np.pad(a, ((0, 0), (0, 0), (6, 6))), 13, axis=-1)
        local = half(np.einsum("hctk,ck->hct", patches, kernel))
        # The following MIL clip saturates large reductions at the half limit.
        with np.errstate(over="ignore"):
            total = half(a.sum(-1, keepdims=True))
            return np.clip(half(local + total), -65504, 65504)

    x = half(matrix(x) + pe)
    for _ in range(4):
        z = norm(x)
        k, q, v = (matrix(z).T.reshape(-1, 64, len(x)) for _ in range(3))
        k = half(np.exp(k.clip(-10, 10)))
        denom = correlate(k)
        numer = correlate(half(k * v).clip(-65504, 65504))
        gate = half(1 / (1 + np.exp(-q)))
        attended = half(half(gate * numer) / np.where(denom == 0, float.fromhex("0x1.1p-20"), denom))
        x = half(x + matrix(attended.reshape(128, -1).T))
        z = matrix(norm(x))
        z = half(z * 0.5 * (1 + np.tanh(np.sqrt(2 / np.pi) * (z + 0.044715 * z**3))))
        x = half(x + matrix(z))
    scores = matrix(x)
    assert next(ops, None) is None and next(norms, None) is None
    p = np.exp(scores - scores.max(-1, keepdims=True))
    return half(p / p.sum(-1, keepdims=True))


def check(mil, weights, stem, positions, result):
    expected = encoder_reference(mil, weights, np.fromfile(stem, "<f2"), positions)
    actual = np.fromfile(result, "<f2").reshape(expected.shape)
    assert np.isfinite(actual).all() and np.all(actual >= 0)
    np.testing.assert_allclose(actual.sum(-1, dtype=np.float64), 1, rtol=0, atol=0.0005)
    np.testing.assert_array_equal(actual, expected)
    print(f"exact={actual.size} shape={actual.shape}")


if __name__ == "__main__":
    check(*map(Path, sys.argv[1:]))
