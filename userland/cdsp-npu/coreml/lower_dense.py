# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Core ML neuralNetwork -> MuyuDensePair lowering for opt-in apps."""
import argparse
from pathlib import Path

import numpy as np
from coremltools.proto import Model_pb2, FeatureTypes_pb2


def checked(condition, reason):
    if not condition:
        raise ValueError(reason)


def lower(source):
    checked(source.WhichOneof("Type") == "neuralNetwork", "expected neuralNetwork")
    layers = source.neuralNetwork.layers
    checked([x.WhichOneof("layer") for x in layers] == ["innerProduct", "activation", "innerProduct"],
            "expected dense / ReLU / dense")
    first, relu, last = layers
    a, b = first.innerProduct, last.innerProduct
    k, h, n = a.inputChannels, a.outputChannels, b.outputChannels
    checked(all(1 <= d <= 4096 for d in (k, h, n)), "unsupported dimensions")
    checked(len(source.description.input) == len(source.description.output) == 1, "expected one input/output")
    # Rebuild the entire accepted subset. Equality rejects extra transformations,
    # flexible shapes, quantization, unknown fields and disconnected edges.
    expected = Model_pb2.Model(specificationVersion=source.specificationVersion)
    checked(2 <= source.specificationVersion <= 10, "unsupported spec version")
    if source.description.HasField("metadata"):
        expected.description.metadata.CopyFrom(source.description.metadata)
    x, y = source.description.input[0].name, source.description.output[0].name
    for features, name, width in [(expected.description.input, x, k), (expected.description.output, y, n)]:
        array = features.add(name=name).type.multiArrayType
        array.dataType = FeatureTypes_pb2.ArrayFeatureType.FLOAT32
        array.shape.append(width)
    checked(len(first.output) == len(relu.output) == 1, "missing intermediate")
    names = [x, first.output[0], relu.output[0], y]
    checked(all(names) and len(set(names)) == 4, "invalid blob names")
    blobs = []
    for i, layer in enumerate(layers):
        dst = expected.neuralNetwork.layers.add(name=layer.name, input=[names[i]], output=[names[i+1]])
        if i == 1:
            dst.activation.ReLU.SetInParent()
            continue
        cols, rows = (k, h) if i == 0 else (h, n)
        dense = dst.innerProduct
        dense.inputChannels, dense.outputChannels, dense.hasBias = cols, rows, True
        for key, count in [("weights", rows * cols), ("bias", rows)]:
            raw = getattr(layer.innerProduct, key).float16Value
            checked(len(raw) == count * 2 and np.isfinite(np.frombuffer(raw, "<f2")).all(),
                    "expected finite FP16 weights and bias")
            getattr(dense, key).float16Value = raw
            blobs.append(raw)
    checked(expected == source, "unsupported properties or invalid connectivity")
    del expected.neuralNetwork.layers[:]
    custom = expected.neuralNetwork.layers.add(name="dense_pair", input=[x], output=[y]).custom
    custom.className = "MuyuDensePair"
    for key, size in [("inputCount", k), ("hiddenCount", h), ("outputCount", n)]:
        custom.parameters[key].intValue = size
    for raw in blobs:
        custom.weights.add(rawValue=raw)
    return expected


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    result = lower(Model_pb2.Model.FromString(args.source.read_bytes()))
    with args.output.open("xb") as out:
        out.write(result.SerializeToString())
