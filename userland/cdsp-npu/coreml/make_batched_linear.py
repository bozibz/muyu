# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate rank-two FP16 and FP32 Core ML fixtures and per-layer rounded references."""
import argparse
import json
import math
from pathlib import Path

import coremltools as ct
import numpy as np
from coremltools.converters.mil import Builder as mb
from coremltools.converters.mil.mil import types


def generate(root, rows, width, output, biased=False, fp32=False, inputs=None, softmax=False, residual=None, gelu=None, tied=False):
    prefix = "b" if biased else "n"
    if fp32:
        prefix = "f" + prefix
    if softmax:
        prefix = "s" + prefix
    if gelu:
        prefix = {"EXACT": "ge", "TANH_APPROXIMATION": "gt", "SIGMOID_APPROXIMATION": "gs"}[gelu] + prefix
    inputs = width if inputs is None else inputs
    if tied:
        if inputs != width:
            raise ValueError("shared projections require equal input and hidden widths")
        prefix = "t" + prefix
    if residual:
        if residual not in ("input", "hidden") or inputs != width:
            raise ValueError("residual requires equal input and hidden widths")
        prefix = ("r" if residual == "input" else "h") + prefix
    dims = str(width) if inputs == width else f"{inputs}x{width}"
    dest = root / f"{prefix}{rows}x{dims}x{output}x3"
    dest.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(483)
    x = rng.integers(-1, 2, (rows, inputs)).astype(np.float16)
    y = x
    layers = []
    for index, size in enumerate((width, width, output)):
        w = rng.choice([-1, 1], (size, y.shape[1])).astype(np.float16) / np.float16(32)
        if tied and index == 1:
            w = layers[0][0].astype(np.float16)
        b = np.zeros(size, np.float16)
        if biased:
            b = ((np.arange(size) + index) % 9 - 4).astype(np.float16) / np.float16(64)
        layers.append((w.astype(np.float32), b.astype(np.float32)) if fp32 else (w, b))
        y = (y.astype(np.float64) @ w.T + b).astype(np.float16)
        if index == 1 and residual == "input":
            y = (y.astype(np.float64) + x).astype(np.float16)
        if index < 2:
            z = y.astype(np.float64)
            if gelu == "EXACT":
                y = (0.5 * z * np.vectorize(math.erfc)(-z / np.sqrt(2))).astype(np.float16)
            elif gelu == "TANH_APPROXIMATION":
                v = np.sqrt(2 / np.pi) * (z + 0.044715 * z**3)
                y = (0.5 * z * (1 + np.tanh(v))).astype(np.float16)
            elif gelu == "SIGMOID_APPROXIMATION":
                y = (z / (1 + np.exp(-1.702 * z))).astype(np.float16)
            else:
                y = np.maximum(y, 0)
        if index == 0:
            hidden = y
        if index == 1 and residual == "hidden":
            y = (y.astype(np.float64) + hidden).astype(np.float16)

    @mb.program(input_specs=[mb.TensorSpec(shape=x.shape, dtype=types.fp32 if fp32 else types.fp16)],
                opset_version=ct.target.iOS16)
    def net(image):
        value = image
        for i, (weight, bias) in enumerate(layers):
            value = mb.linear(x=value, weight=weight, bias=bias,
                              name=f"fc_{i}" if i < 2 else "features")
            if i == 1 and residual == "input":
                value = mb.add(x=value, y=image, name="residual")
            if i < 2:
                name = f"activation_{i}"
                value = mb.gelu(x=value, mode=gelu, name=name) if gelu else mb.relu(x=value, name=name)
            if i == 0:
                first = value
            if i == 1 and residual == "hidden":
                value = mb.add(x=first, y=value, name="residual")
        return mb.softmax(x=value, axis=-1, name="probabilities") if softmax else value

    model = ct.convert(net, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                       minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
    package = dest / "Standard.mlpackage"
    model.save(str(package))
    # The console user compiles this synthetic fixture after root stages it.
    (package / "Data/com.apple.CoreML/model.mlmodel").chmod(0o644)
    (package / "Data/com.apple.CoreML/weights").chmod(0o755)
    if softmax:
        exps = np.exp(y.astype(np.float64) - y.max(axis=1, keepdims=True))
        y = (exps / exps.sum(axis=1, keepdims=True)).astype(np.float16)
    sample = dict(pixels=x.flatten().tolist(), scores=y.flatten().tolist())
    if gelu:
        sample["halfReference"] = True
    if softmax:
        sample["probabilityRows"] = rows
    (dest / "digits.json").write_text(json.dumps([sample]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    generate(args.directory, 256, 512, 256, biased=True, tied=True)
    for fp32 in (False, True):
        for output in (10, 256):
            generate(args.directory, 256, 512, output, biased=True, fp32=fp32, inputs=784)
            generate(args.directory, 256, 512, output, biased=True, fp32=fp32, inputs=784, softmax=True)
        for mode in ("EXACT", "TANH_APPROXIMATION", "SIGMOID_APPROXIMATION"):
            generate(args.directory, 256, 512, 256, biased=True, fp32=fp32, gelu=mode)
        for skip in ("input", "hidden"):
            generate(args.directory, 256, 512, 256, biased=True, fp32=fp32, residual=skip)
        generate(args.directory, 256, 512, 256, fp32=fp32)
        generate(args.directory, 64, 1024, 512, fp32=fp32)
        for output in (10, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 768):
            generate(args.directory, 256, 512, output, biased=True, fp32=fp32)
        generate(args.directory, 64, 1024, 512, biased=True, fp32=fp32)
