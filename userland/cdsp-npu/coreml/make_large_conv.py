# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Produce matching ML Program and Espresso convolutions for placement tests."""
import argparse
import json
from pathlib import Path

import coremltools as ct
from coremltools.converters.mil import Builder as mb
import numpy as np

from make_conv import feature
from make_digits import field
from make_wide import layer


def fractional_reference(rng, weights):
    # Exactly representable FP32 midpoints. Even and odd lower mantissas
    # exercise both directions of ties-to-even for each sign.
    lower = rng.integers(0, 1024, size=(1, 32, 64, 64), dtype=np.int32)
    signs = rng.choice([-1, 1], size=lower.shape).astype(np.int32)
    x = signs * (2049 + 2 * lower)
    rounded = signs * (1024 + lower + (lower & 1))
    patches = np.lib.stride_tricks.sliding_window_view(rounded[0], (3, 3), axis=(1, 2))
    # Exact integer reduction in units of 2^-10, then one output cast.
    y = weights.reshape(64, -1).astype(np.int32) @ patches.transpose(0, 3, 4, 1, 2).reshape(288, -1)
    scores = (y / 1024).astype(np.float16).astype(np.float32)
    return json.dumps([dict(pixels=(x / 2048).flatten().tolist(),
                            scores=scores.flatten().tolist(), midpoint=True)])


def main(out):
    rng = np.random.default_rng(8544)
    c, n, h, w = 32, 64, 64, 64
    weights = rng.integers(-1, 2, size=(n, c, 3, 3)).astype(np.float32)
    x = rng.integers(-1, 2, size=(1, c, h, w)).astype(np.float32)
    patches = np.lib.stride_tricks.sliding_window_view(x[0], (3, 3), axis=(1, 2))
    y = weights.reshape(n, -1) @ patches.transpose(0, 3, 4, 1, 2).reshape(c * 9, -1)
    reference = json.dumps([dict(pixels=x.astype(int).flatten().tolist(),
                                 scores=y.astype(int).flatten().tolist())])

    fractional = fractional_reference(rng, weights)

    @mb.program(input_specs=[mb.TensorSpec(shape=x.shape)], opset_version=ct.target.iOS16)
    def graph(image):
        return mb.conv(x=image, weight=weights, name="result")

    for name in ("bigmil", "bigesp"):
        d = out / name
        d.mkdir(parents=True)
        if name == "bigmil":
            model = ct.convert(graph, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                               minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
            package = d / "Standard.mlpackage"
            model.save(str(package))
            # The console user compiles these synthetic fixtures after root stages them.
            (package / "Data/com.apple.CoreML/model.mlmodel").chmod(0o644)
            (package / "Data/com.apple.CoreML/weights").chmod(0o755)
        else:
            params = (field(1, n) + field(2, c) + field(10, 1) + field(20, 3)*2 + field(30, 1)*2
                      + field(40, 1)*2 + field(50, b"") + field(90, field(2, weights.astype("<f2").tobytes())))
            desc = field(1, feature("image", c, h, w)) + field(10, feature("result", n, h-2, w-2))
            net = layer("image", "result", 100, params)
            (d / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
        (d / "digits.json").write_text(reference)
        (d / "midpoints.json").write_text(fractional)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    main(parser.parse_args().out)
