# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Train a ridge classifier on fixed convolutional features of local digits.csv.gz."""
import argparse
import csv
import gzip
import hashlib
import json
from pathlib import Path
import random

import numpy as np

from make_conv import feature
from make_digits import DIGEST, field
from make_wide import layer


def raw(values):
    return field(2, values.astype("<f2").tobytes())


def project(values, weights):
    padded = np.pad(values, ((0, 0), (0, 0), (1, 1), (1, 1)))
    windows = np.lib.stride_tricks.sliding_window_view(padded, (3, 3), axis=(2, 3))
    y = np.einsum("ncyxij,ocij->noyx", windows, weights, optimize=True)
    return np.maximum(y, 0).astype(np.float16).astype(np.float64)


def block(source, target, weights):
    n, k = weights.shape[:2]
    params = (field(1, n) + field(2, k) + field(10, 1) + field(20, 3) * 2
              + field(30, 1) * 2 + field(40, 1) * 2 + field(51, b"") + field(90, raw(weights)))
    return layer(source, target + "_linear", 100, params) + layer(target + "_linear", target, 130, field(10, b""))


def export_program(out, a, b, fit):
    import coremltools as ct
    from coremltools.converters.mil import Builder as mb

    @mb.program(input_specs=[mb.TensorSpec(shape=(1, 1, 8, 8))], opset_version=ct.target.iOS16)
    def graph(image):
        x = mb.conv(x=image, weight=a.astype(np.float32), pad_type="same")
        x = mb.max_pool(x=mb.relu(x=x), pad_type="valid", kernel_sizes=[2, 2], strides=[2, 2])
        x = mb.conv(x=x, weight=b.astype(np.float32), pad_type="same")
        x = mb.avg_pool(x=mb.relu(x=x), pad_type="valid", kernel_sizes=[4, 4])
        return mb.conv(x=x, weight=fit[:-1].T.astype(np.float32)[:, :, None, None],
                       bias=fit[-1].astype(np.float32), name="scores")

    model = ct.convert(graph, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                       minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
    model.save(str(out / "Standard.mlpackage"))


def main(source, out, program=False):
    if hashlib.sha256(source.read_bytes()).hexdigest() != DIGEST:
        raise ValueError("Unexpected digits.csv.gz checksum")
    with gzip.open(source, "rt") as f:
        data = [list(map(int, row)) for row in csv.reader(f)]
    random.Random(9395).shuffle(data)
    pixels = np.array(data)[:, :-1] / 16
    labels = np.array(data)[:, -1]
    rng = np.random.default_rng(8635)
    a = rng.integers(-2, 3, (8, 1, 3, 3)) / 2
    b = rng.integers(-2, 3, (64, 8, 3, 3)) / 8
    active = project(pixels.reshape(-1, 1, 8, 8), a)
    reduced = active.reshape(-1, 8, 4, 2, 4, 2).max(axis=(3, 5))
    pooled = project(reduced, b).mean(axis=(2, 3)).astype(np.float16).astype(np.float64)
    train = np.column_stack((pooled[100:], np.ones(len(data) - 100)))
    fit = np.linalg.solve(train.T @ train + 0.05 * np.eye(65), train.T @ np.eye(10)[labels[100:]])
    fit = fit.astype(np.float16).astype(np.float64)
    scores = (pooled[:100] @ fit[:-1] + fit[-1]).astype(np.float16)
    print("training", len(train), "held-out correct", sum(scores.argmax(axis=1) == labels[:100]), "/100")
    out.mkdir(parents=True, exist_ok=False)
    if program:
        export_program(out, a, b, fit)
    else:
        net = block("image", "active", a)
        net += layer("active", "reduced", 120, field(1, 0) + field(10, 2)*2 + field(20, 2)*2 + field(30, b""))
        net += block("reduced", "features", b)
        net += layer("features", "pooled", 120, field(1, 1) + field(30, b"") + field(60, 1))
        net += layer("pooled", "scores", 140, field(1, 64) + field(2, 10) + field(10, 1)
                     + field(20, raw(fit[:-1].T)) + field(21, raw(fit[-1])))
        desc = field(1, feature("image", 1, 8, 8)) + field(10, feature("scores", 10))
        (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    cases = [dict(pixels=pixels[i].tolist(), scores=scores[i].tolist(), label=int(labels[i])) for i in range(100)]
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--program", action="store_true")
    args = parser.parse_args()
    main(args.source, args.out, args.program)
