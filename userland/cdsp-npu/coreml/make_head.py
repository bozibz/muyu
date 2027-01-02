# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Convolution, global pooling and a biased dense classifier."""
import argparse
import json
import math
from pathlib import Path
import random
import struct

from make_cnn import conv, spatial
from make_conv import feature
from make_digits import field
from make_wide import layer


def half(value):
    return struct.unpack("<e", struct.pack("<e", value))[0]


def main(out, height=8, width=8, softmax=False, maximum=False, flatten=None):
    out.mkdir(parents=True, exist_ok=False)
    rng = random.Random(8635)
    net, matrix = conv("image", "linear", 4, 16, rng, same=True)
    net += layer("linear", "active", 130, field(10, b""))
    if flatten:
        net += layer("active", "pooled", 301, field(1, int(flatten == "hwc")))
    else:
        net += layer("active", "pooled", 120, field(1, 0 if maximum else 1) + field(30, b"") + field(60, 1))
    inputs = 16 * height * width if flatten else 16
    weights = [[rng.choice((-1, 0, 1)) for _ in range(inputs)] for _ in range(10)]
    bias = [i / 8 for i in range(10)]
    raw = b"".join(struct.pack(f"<{inputs}e", *row) for row in weights)
    params = (field(1, inputs) + field(2, 10) + field(10, 1) + field(20, field(2, raw))
              + field(21, field(2, struct.pack("<10e", *bias))))
    net += layer("pooled", "logits" if softmax else "result", 140, params)
    if softmax:
        net += layer("logits", "result", 175, b"")
    desc = field(1, feature("image", 4, height, width)) + field(10, feature("result", 10))
    (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    cases = []
    area = height * width
    for _ in range(100):
        pixels = [rng.randint(-2, 2) for _ in range(4 * area)]
        values = [max(0, x) for x in spatial(pixels, height, width, matrix, same=True)]
        if flatten == "chw":
            pooled = values
        elif flatten == "hwc":
            pooled = [values[c*area+i] for i in range(area) for c in range(16)]
        else:
            pooled = [max(values[i:i+area]) if maximum else half(sum(values[i:i+area]) / area) for i in range(0, len(values), area)]
        scores = [half(b + sum(x*y for x, y in zip(row, pooled, strict=True)))
                  for row, b in zip(weights, bias, strict=True)]
        if softmax:
            peak = max(scores)
            scaled = [math.exp(v - peak) for v in scores]
            total = math.fsum(scaled)
            probabilities = [v / total for v in scaled]
            cases.append(dict(pixels=pixels, scores=[half(v) for v in probabilities], probabilities=probabilities))
        else:
            cases.append(dict(pixels=pixels, scores=scores))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("height", type=int, nargs="?", default=8)
    parser.add_argument("width", type=int, nargs="?", default=8)
    parser.add_argument("--softmax", action="store_true")
    reduction = parser.add_mutually_exclusive_group()
    reduction.add_argument("--maximum", action="store_true")
    reduction.add_argument("--flatten", choices=("chw", "hwc"))
    args = parser.parse_args()
    main(args.out, args.height, args.width, args.softmax, args.maximum, args.flatten)
