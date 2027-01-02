# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate standard dense chains and independent exact binary16 references."""
import argparse
import json
import random
import struct
from pathlib import Path

from make_digits import feature, field
from make_wide import layer


def main(out, depth, no_bias=False):
    out.mkdir(parents=True, exist_ok=False)
    rng = random.Random(8635)
    width = 64
    cases = []
    for _ in range(100):
        values = [rng.randrange(-32, 33) / 16 for _ in range(width)]
        cases.append(dict(pixels=values, scores=values))
    desc = field(1, feature("samples", width))
    source = "samples"
    net = b""
    for i in range(depth):
        n = (96, 48, 64)[i % 3]
        bias = 0 if no_bias else (0.25 if i % 2 == 0 else -0.125)
        indices = [(j + 7 * i + 3) % width for j in range(n)]
        weights = bytearray(2 * n * width)
        for j, col in enumerate(indices):
            struct.pack_into("<e", weights, 2 * (j * width + col), 1)
        params = field(1, width) + field(2, n) + field(20, field(2, bytes(weights)))
        if bias:
            params += field(10, 1) + field(21, field(2, struct.pack("<e", bias) * n))
        relu = i % 2 == 0
        name = "result" if i + 1 == depth else f"stage{i}"
        target = f"linear{i}" if relu else name
        net += layer(source, target, 140, params)
        if relu:
            net += layer(target, name, 130, field(10, b""))
        for case in cases:
            values = [case["scores"][j] + bias for j in indices]
            case["scores"] = [max(0, v) for v in values] if relu else values
        width, source = n, name
    desc += field(10, feature(source, width))
    (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("depth", type=int, choices=range(1, 17))
    parser.add_argument("--no-bias", action="store_true")
    args = parser.parse_args()
    main(args.out, args.depth, args.no_bias)
