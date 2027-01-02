# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate a standard ML Program and independent NumPy linear references."""
import argparse
import json
from pathlib import Path

import coremltools as ct
from coremltools.converters.mil import Builder as mb
import numpy as np


def export(out, inputs, layers):
    @mb.program(input_specs=[mb.TensorSpec(shape=(1, inputs))], opset_version=ct.target.iOS16)
    def program(samples):
        x = samples
        for i, (w, b) in enumerate(layers[:-1]):
            x = mb.linear(x=x, weight=w, bias=b, name=f"hidden{i}")
            x = mb.relu(x=x, name=f"relu{i}")
        return mb.linear(x=x, weight=layers[-1][0], bias=layers[-1][1], name="result")

    model = ct.convert(program, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                       minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
    model.save(str(out / "Standard.mlpackage"))


def main(out, inputs, outputs, seed, hidden=()):
    out.mkdir(parents=True, exist_ok=False)
    rng = np.random.default_rng(seed)
    layers = []
    width = inputs
    for size in (*hidden, outputs):
        weights = rng.integers(-2, 3, (size, width)).astype(np.float32)
        if layers:
            weights /= 8
        bias = rng.integers(-4, 5, size).astype(np.float32)
        layers.append((weights, bias))
        width = size

    export(out, inputs, layers)
    samples = rng.integers(-4, 5, (100, inputs)).astype(np.float32)
    references = samples
    for i, (w, b) in enumerate(layers):
        references = (references.astype(np.float64) @ w.T + b).astype(np.float16)
        if i + 1 < len(layers):
            references = np.maximum(references, 0)
    cases = [dict(pixels=x.tolist(), scores=y.tolist()) for x, y in zip(samples, references, strict=True)]
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("inputs", type=int, choices=range(1, 65))
    parser.add_argument("outputs", type=int, choices=range(1, 65))
    parser.add_argument("--seed", type=int, default=8635)
    parser.add_argument("--hidden", type=int, nargs="+", choices=range(1, 65), default=[])
    args = parser.parse_args()
    main(args.out, args.inputs, args.outputs, args.seed, args.hidden)
