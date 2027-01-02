# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare independent row references for the 1.7.0 NeuralMLP fixture."""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np


def generate(model, dest, seed, continuous=False, compare_fma=False):
    # Tensor offsets are specific to this compiler output.
    mil = (model / "model.mil").read_bytes()
    blob = (model / "weights/weight.bin").read_bytes()
    if (hashlib.sha256(mil).hexdigest() != "8e5c894594aa7b6b9cf54dc8575302c08e6591c2c4e0b1eafd9412b812b66741"
            or hashlib.sha256(blob).hexdigest() != "dfbb7e9e71120f6625ad3e4dbc58b30a97c6bd676b83b96707fec27f7ad69063"):
        raise ValueError("unexpected NeuralMLP revision")
    rng = np.random.default_rng(seed)
    values = rng.uniform(-1, 1, (64, 256)) if continuous else rng.integers(-1, 2, (64, 256))
    x = values.astype("<f2")
    y = x
    step = x
    for matrix, bias, n in [(64, 131200, 256), (131776, 131200, 256), (262912, 328512, 128)]:
        w = np.frombuffer(blob, "<f2", n * 256, matrix + 64).reshape(n, 256)
        b = np.frombuffer(blob, "<f2", n, bias + 64)
        if compare_fma:
            # Independent diagnostic for ordered half FMA. With the bounded
            # dyadic coefficients and these samples, each multiply-add fits
            # exactly in binary64 before the one binary16 conversion.
            assert np.all(b == 0) and np.all(np.isin(w.astype("f8") * 32, [-3, -1, 1, 3]))
            src = step.astype("f8")
            step = np.zeros((64, n), dtype="<f2")
            for col in range(256):
                step = (src[:, col, None] * w[None, :, col] + step).astype("<f2")
            step = step + b
            if n == 256:
                step = np.maximum(step, 0)
            assert np.isfinite(step).all()
        y = (y.astype(np.float64) @ w.T + b).astype("<f2")
        if n == 256:
            y = np.maximum(y, 0)
    dest.mkdir(parents=True, exist_ok=True)
    x.tofile(dest / "input.bin")
    y.tofile(dest / "expected.bin")
    if compare_fma:
        step.tofile(dest / "step.bin")
    sample = dict(pixels=x.flatten().tolist(), scores=y.flatten().tolist(), halfReference=True)
    (dest / "digits.json").write_text(json.dumps([sample]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--seed", type=int, default=937)
    parser.add_argument("--continuous", action="store_true", help="use uniform FP16 samples instead of ternary inputs")
    parser.add_argument("--compare-fma", action="store_true")
    args = parser.parse_args()
    generate(args.model, args.destination, args.seed, args.continuous, args.compare_fma)
