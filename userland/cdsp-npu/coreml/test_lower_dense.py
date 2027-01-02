# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build an ordinary model from the fixture's coefficients and check conversion."""
import json
import sys
from pathlib import Path

import coremltools as ct
import numpy as np

from lower_dense import Model_pb2, lower


def main(directory):
    fixture = Model_pb2.Model.FromString((directory / "Digits.mlmodel").read_bytes())
    source = Model_pb2.Model(specificationVersion=2)
    source.description.CopyFrom(fixture.description)
    weights = iter(fixture.neuralNetwork.layers[0].custom.weights)
    layers = source.neuralNetwork.layers
    for x, y, k, n in [("pixels", "hidden", 64, 64), ("activated", "scores", 64, 10)]:
        if x == "activated":
            layers.add(name="relu", input=["hidden"], output=[x]).activation.ReLU.SetInParent()
        dense = layers.add(name=y, input=[x], output=[y]).innerProduct
        dense.inputChannels, dense.outputChannels, dense.hasBias = k, n, True
        dense.weights.float16Value = next(weights).rawValue
        dense.bias.float16Value = next(weights).rawValue
    assert lower(source) == fixture
    for mutate in [
        lambda ls: ls[1].activation.tanh.SetInParent(),
        lambda ls: ls[2].input.__setitem__(0, "pixels"),
        lambda ls: setattr(ls[2].innerProduct, "inputChannels", 63),
        lambda ls: setattr(ls[0].innerProduct.bias, "float16Value", b""),
        lambda ls: setattr(ls[0].innerProduct.bias, "float16Value", b"\x00\x7c" * 64),
        lambda ls: setattr(ls[2].innerProduct, "hasBias", False),
    ]:
        bad = Model_pb2.Model()
        bad.CopyFrom(source)
        mutate(bad.neuralNetwork.layers)
        try:
            lower(bad)
        except ValueError:
            continue
        raise AssertionError("accepted invalid model")
    model = ct.models.MLModel(source, compute_units=ct.ComputeUnit.CPU_ONLY)
    cases = json.loads((directory / "digits.json").read_text())
    assert len(cases) == 100
    worst = 0
    for case in cases:
        scores = model.predict({"pixels": np.array(case["pixels"], dtype=np.float32)})["scores"]
        np.testing.assert_allclose(scores, case["scores"], atol=0.001, rtol=0)
        worst = max(worst, np.max(np.abs(scores - case["scores"])))
    print(f"100 CPU predictions, max delta {worst}, exact custom model match, 6 rejections passed")
    (directory / "Standard.mlmodel").write_bytes(source.SerializeToString())


if __name__ == "__main__":
    main(Path(sys.argv[1]))
