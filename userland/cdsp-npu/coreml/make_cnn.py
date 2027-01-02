# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate independent reference outputs for small multi-stage Core ML CNNs."""
import argparse
import json
from pathlib import Path
import random
import struct

from make_digits import field
from make_wide import layer
from make_conv import feature


def conv(source, target, channels, outputs, rng, same=False, stride=1):
    k = 9 * channels
    weights = [[rng.randint(-1, 1) for _ in range(k)] for _ in range(outputs)]
    matrix = b"".join(struct.pack(f"<{k}e", *row) for row in weights)
    params = (field(1, outputs) + field(2, channels) + field(10, 1)
              + field(20, 3) * 2 + field(30, stride) * 2 + field(40, 1) * 2
              + field(51 if same else 50, b"") + field(90, field(2, matrix)))
    return layer(source, target, 100, params), weights


def spatial(values, h, w, weights, same=False, stride=1):
    top = int(same and (stride == 1 or h % 2))
    left = int(same and (stride == 1 or w % 2))
    patches = [[values[(c * h + y + j - top) * w + x + i - left]
                if top <= y + j < h + top and left <= x + i < w + left else 0
                for c in range(len(values) // (h * w)) for j in range(3) for i in range(3)]
               for y in range(0, h if same else h - 2, stride) for x in range(0, w if same else w - 2, stride)]
    return [sum(x * a for x, a in zip(patch, row, strict=True)) for row in weights for patch in patches]


def main(out, mode):
    out.mkdir(parents=True, exist_ok=False)
    rng = random.Random(8635)
    same = mode in ("same", "down")
    stride = 2 if mode == "down" else 1
    first, a = conv("image", "linear", 4, 8, rng, same, stride)
    net = first + layer("linear", "active", 130, field(10, b""))
    h, w = (10 // stride, 12 // stride) if same else (8, 10)
    source = "active"
    if mode in ("avg", "max"):
        params = field(1, int(mode == "avg")) + field(10, 2) * 2 + field(20, 2) * 2 + field(30, b"")
        net += layer(source, "reduced", 120, params)
        source = "reduced"
        h, w = h // 2, w // 2
    last, b = conv(source, "result", 8, 12, rng, same)
    desc = field(1, feature("image", 4, 10, 12)) + field(10, feature("result", 12, h if same else h - 2, w if same else w - 2))
    (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net + last))
    cases = []
    for _ in range(100):
        pixels = [rng.randint(-2, 2) for _ in range(480)]
        values = [max(v, 0) for v in spatial(pixels, 10, 12, a, same, stride)]
        if mode in ("avg", "max"):
            windows = [[values[i+x] for x in (0, 1, 10, 11)]
                       for row in range(0, 64, 2) for i in range(row * 10, row * 10 + 10, 2)]
            values = [max(q) if mode == "max" else sum(q) / 4 for q in windows]
        cases.append(dict(pixels=pixels, scores=spatial(values, h, w, b, same)))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("mode", choices=("same", "down", "none", "max", "avg"))
    args = parser.parse_args()
    main(args.out, args.mode)
