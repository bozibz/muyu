# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Produce weight-identical public Core ML graphs for placement and transport tests."""
import argparse
import json
from pathlib import Path

import coremltools as ct
import numpy as np
from coremltools.converters.mil import Builder as mb
from coremltools.converters.mil.mil import types

from make_conv import feature
from make_digits import field
from make_wide import layer


def pointwise(weights, fp32):
    """Map independent rows to 8x8, using one projection per pixel."""
    graph = b""
    src = "image"
    for i, matrix in enumerate(weights):
        outputs, inputs = matrix.shape
        dst = f"linear{i}" if i < len(weights) - 1 else "features"
        # Espresso distinguishes storage precision from computation precision.
        raw = matrix.astype("<f4" if fp32 else "<f2").tobytes()
        params = (field(1, outputs) + field(2, inputs) + field(10, 1) +
                  field(20, 1)*2 + field(30, 1)*2 + field(40, 1)*2 +
                  field(50, b"") + field(90, field(1 if fp32 else 2, raw)))
        graph += layer(src, dst, 100, params)
        src = dst
        if i < len(weights) - 1:
            src = f"relu{i}"
            graph += layer(dst, src, 130, field(10, b""))
    desc = (field(1, feature("image", 256, 8, 8)) +
            field(10, feature("features", 128, 8, 8)))
    return field(1, 2) + field(2, desc) + field(500, graph)


def generate(root):
    x = np.random.default_rng(937).integers(-1, 2, (64, 256)).astype(np.float16)
    rng = np.random.default_rng(483)
    weights = [(rng.choice([-1, 1], (n, 256))/32).astype(np.float16) for n in (256, 256, 128)]
    y = x
    for i, matrix in enumerate(weights):
        y = (y.astype(np.float64) @ matrix.T).astype(np.float16)
        if i != 2:
            y = np.maximum(y, 0)

    @mb.program(input_specs=[mb.TensorSpec(shape=x.shape, dtype=types.fp16)], opset_version=ct.target.iOS16)
    def net(image):
        value = image
        for i, matrix in enumerate(weights):
            value = mb.linear(x=value, weight=matrix, bias=np.zeros(len(matrix), np.float16),
                              name=f"fc_{i}" if i < 2 else "features")
            if i < 2:
                value = mb.relu(x=value, name=f"activation_{i}")
        return value

    model = ct.convert(net, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                       minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
    dest = root / "n64x256x128x3"
    dest.mkdir(parents=True)
    package = dest / "Standard.mlpackage"
    model.save(str(package))
    (package / "Data/com.apple.CoreML/model.mlmodel").chmod(0o644)
    (package / "Data/com.apple.CoreML/weights").chmod(0o755)
    (dest / "digits.json").write_text(json.dumps([dict(pixels=x.ravel().tolist(), scores=y.ravel().tolist())]))
    # The two spatial models use CHW features. Their packed HWC bytes must
    # match the original rank-two input and reference without a permutation.
    sample = dict(pixels=x.T.ravel().tolist(), scores=y.T.ravel().tolist())
    for name, fp32 in (("ep16", False), ("ep32", True)):
        dest = root / name
        dest.mkdir(parents=True)
        (dest / "Standard.mlmodel").write_bytes(pointwise(weights, fp32))
        (dest / "digits.json").write_text(json.dumps([sample]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    generate(parser.parse_args().directory)
