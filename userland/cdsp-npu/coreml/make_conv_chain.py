# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate FP32 Core ML convolution chains with FP16 intermediates."""
import argparse
import json
from pathlib import Path

import coremltools as ct
from coremltools.converters.mil import Builder as mb
import numpy as np


def generate(root, name, kernel, padding, biased):
    dest = root / name
    dest.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(2531)
    x = rng.integers(-1, 2, (1, 32, 64, 64)).astype(np.float32)
    y = x[0]
    layers = []
    for inputs, outputs, size in [(32, 64, 3), (64, 32, kernel)]:
        w = rng.integers(-1, 2, (outputs, inputs, size, size)).astype(np.float32) / 16
        b = rng.integers(-4, 5, outputs).astype(np.float32) / 16 if biased else None
        layers.append((w, b))
        if padding == "same" and size == 3:
            y = np.pad(y, ((0, 0), (1, 1), (1, 1)))
        patches = np.lib.stride_tricks.sliding_window_view(y, (size, size), axis=(1, 2))
        matrix = patches.transpose(0, 3, 4, 1, 2).reshape(inputs * size * size, -1)
        result = w.reshape(outputs, -1).astype(np.float64) @ matrix
        if biased:
            result += b[:, None]
        y = result.astype(np.float16).reshape(outputs, *patches.shape[1:3])
        if len(layers) == 1:
            y = np.maximum(y, 0)

    @mb.program(input_specs=[mb.TensorSpec(shape=x.shape)], opset_version=ct.target.iOS16)
    def graph(image):
        hidden = mb.conv(x=image, weight=layers[0][0], bias=layers[0][1], pad_type=padding, name="hidden")
        value = mb.relu(x=hidden, name="activation")
        return mb.conv(x=value, weight=layers[1][0], bias=layers[1][1], pad_type=padding, name="features")

    model = ct.convert(graph, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                       minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
    package = dest / "Standard.mlpackage"
    model.save(str(package))
    # The console user compiles these synthetic fixtures after root stages them.
    (package / "Data/com.apple.CoreML/model.mlmodel").chmod(0o644)
    (package / "Data/com.apple.CoreML/weights").chmod(0o755)
    sample = dict(pixels=x.flatten().tolist(), scores=y.flatten().tolist())
    (dest / "digits.json").write_text(json.dumps([sample]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    root = parser.parse_args().directory
    generate(root, "chain3", 3, "valid", False)
    generate(root, "chain1", 1, "valid", False)
    generate(root, "chainsame", 3, "same", False)
    generate(root, "chainbias", 3, "valid", True)
