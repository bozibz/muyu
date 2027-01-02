# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate a larger scheduling control with exact binary16 outputs."""
import argparse
import json
import random
import struct
from pathlib import Path

from make_digits import feature, field

WIDTH = 1024


def layer(source, target, kind, params):
    return field(1, field(1, target) + field(2, source) + field(3, target) + field(kind, params))


def dense(shift, bias, width):
    weights = bytearray(2 * width * width)
    for i in range(width):
        struct.pack_into("<e", weights, 2 * (i * width + (i + shift) % width), 1)
    return (field(1, width) + field(2, width) + field(10, 1)
            + field(20, field(2, bytes(weights)))
            + field(21, field(2, struct.pack("<e", bias) * width)))


def main(out, alternate=False, renamed=False):
    width = 128 if renamed else WIDTH
    source, target = ("features", "logits") if renamed else ("pixels", "scores")
    first_shift = 19 if alternate else 17
    rotation = first_shift + 31
    out.mkdir(parents=True, exist_ok=False)
    desc = field(1, feature(source, width)) + field(10, feature(target, width))
    net = (layer(source, "hidden", 140, dense(first_shift, 0.25, width))
           + layer("hidden", "activated", 130, field(10, b""))
           + layer("activated", target, 140, dense(31, -0.125, width)))
    model = field(1, 2) + field(2, desc) + field(500, net)
    (out / ("Rotation.mlmodel" if renamed else "Standard.mlmodel")).write_bytes(model)
    rng = random.Random(8635)
    cases = []
    for _ in range(100):
        pixels = [rng.randrange(-32, 33) / 16 for _ in range(width)]
        scores = [max(0, x + 0.25) - 0.125 for x in pixels[rotation:] + pixels[:rotation]]
        cases.append(dict(pixels=pixels, scores=scores))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--alternate", action="store_true",
                        help="keep graph, shapes and inputs identical but change first-layer weights")
    parser.add_argument("--renamed", action="store_true",
                        help="generate a 128-channel Rotation model with features and logits")
    args = parser.parse_args()
    main(args.out, args.alternate, args.renamed)
