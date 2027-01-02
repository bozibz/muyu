# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise sparse gathers with repeated rows, mixed signs and a tail."""
import argparse
import json
import random
import struct
from pathlib import Path

from make_digits import feature, field
from make_wide import layer


def half(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def projection(width, rows, bias):
    weights = bytearray(2 * width * len(rows))
    for i, row in enumerate(rows):
        for k, value in row:
            struct.pack_into("<e", weights, 2 * (i * width + k), value)
    return (field(1, width) + field(2, len(rows)) + field(10, 1)
            + field(20, field(2, bytes(weights)))
            + field(21, field(2, struct.pack(f"<{len(rows)}e", *bias))))


def main(out):
    out.mkdir(parents=True, exist_ok=False)
    rows = []
    for j in range(65):
        # First two groups of 16 share all coefficients. The third differs late.
        coeff = [1, -0.5] if j < 45 else [0.25, -1.5, 0.5, -0.125][:j % 5]
        rows.append([((17 * j) % 200 + 13 * t, v) for t, v in enumerate(coeff)])
    bias = [(j % 7 - 3) / 32 for j in range(65)]
    last = [[(j, 1), (j + 33, -0.75)] for j in range(32)]
    desc = field(1, feature("pixels", 256)) + field(10, feature("scores", 32))
    net = (layer("pixels", "hidden", 140, projection(256, rows, bias))
           + layer("hidden", "activated", 130, field(10, b""))
           + layer("activated", "scores", 140, projection(65, last, [0.125] * 32)))
    (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    rng = random.Random(8635)
    cases = []
    for _ in range(100):
        pixels = [rng.randrange(-1024, 1025) / 512 for _ in range(256)]
        hidden = [max(0, half(b + sum(pixels[k] * v for k, v in row)))
                  for row, b in zip(rows, bias)]
        scores = [half(0.125 + sum(hidden[k] * v for k, v in row)) for row in last]
        cases.append(dict(pixels=pixels, scores=scores))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    main(parser.parse_args().out)
