# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Train a small random-feature classifier and encode a Core ML custom layer.

Run with Python 3.11+. The input is the scikit-learn 1.5.2 digits.csv.gz.
No model, samples or third-party runtime are bundled with the driver.
"""
import csv
import gzip
import hashlib
import json
import random
import struct
import sys
from pathlib import Path

DIGEST = "09f66e6debdee2cd2b5ae59e0d6abbb73fc2b0e0185d2e1957e9ebb51e23aa22"
K, H, N = 64, 64, 10


def half(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def dot(a, b):
    return sum(x * y for x, y in zip(a, b, strict=True))


def hidden(pixels, w, bias):
    return [half(max(0, dot(pixels, row) + offset)) for row, offset in zip(w, bias, strict=True)]


def train(samples):
    # Random ReLU projection followed by a regularized least-squares fit.
    rng = random.Random(8635)
    w = [[rng.randrange(-8, 9) / 16 for _ in range(K)] for _ in range(H)]
    bias = [rng.randrange(-4, 5) / 16 for _ in range(H)]
    features = [hidden(x, w, bias) + [1] for x, _ in samples]
    cols = list(zip(*features))
    targets = [[int(y == i) for _, y in samples] for i in range(N)]
    rows = [[dot(col, v) for v in cols + targets] for col in cols]
    for i in range(len(cols)):
        rows[i][i] += 0.5
    for i, row in enumerate(rows):
        pivot = row[i]
        rows[i] = [x / pivot for x in row]
        for j, other in enumerate(rows):
            if j != i:
                scale = other[i]
                rows[j] = [x - scale * y for x, y in zip(other, rows[i])]
    fit = [[half(row[H + 1 + j]) for row in rows] for j in range(N)]
    return w, bias, [row[:-1] for row in fit], [row[-1] for row in fit]


# Minimal length-delimited protobuf writer for Apple's mlmodel/format
# Model.proto, FeatureTypes.proto and NeuralNetwork.proto. Only unsigned
# varints, byte strings and embedded messages are used by this fixture.
def varint(n):
    result = bytearray()
    while n >= 128:
        result.append(128 | (n & 127))
        n >>= 7
    result.append(n)
    return bytes(result)


def field(tag, value):
    if isinstance(value, int):
        return varint(tag << 3) + varint(value)
    if isinstance(value, str):
        value = value.encode()
    return varint((tag << 3) | 2) + varint(len(value)) + value


def feature(name, count):
    array = field(1, count) + field(2, 65568)  # FLOAT32
    return field(1, name) + field(3, field(5, array))


def model(weights):
    desc = field(1, feature("pixels", K)) + field(10, feature("scores", N))
    custom = field(10, "MuyuDensePair")
    for values in weights:
        raw = struct.pack(f"<{len(values)}e", *values)
        custom += field(20, field(30, raw))
    for key, size in (("inputCount", K), ("hiddenCount", H), ("outputCount", N)):
        custom += field(30, field(1, key) + field(2, field(30, size)))
    layer = field(1, "dense_pair") + field(2, "pixels") + field(3, "scores") + field(500, custom)
    return field(1, 2) + field(2, desc) + field(500, field(1, layer))


def classifier(source):
    if hashlib.sha256(source.read_bytes()).hexdigest() != DIGEST:
        raise ValueError("Unexpected digits.csv.gz checksum")
    with gzip.open(source, "rt") as f:
        dataset = [([int(v) / 16 for v in row[:-1]], int(row[-1])) for row in csv.reader(f)]
    random.Random(9395).shuffle(dataset)
    test, training = dataset[:100], dataset[100:]
    w, bias, v, offset = train(training)
    cases = []
    for pixels, label in test:
        z = hidden(pixels, w, bias)
        scores = [half(dot(z, row) + b) for row, b in zip(v, offset)]
        cases.append(dict(pixels=pixels, label=label, scores=scores))
    correct = sum(r["scores"].index(max(r["scores"])) == r["label"] for r in cases)
    print(f"training={len(training)} held-out={len(test)} reference labels={correct}/{len(test)}")
    return w, bias, v, offset, cases


def main(source, out):
    w, bias, v, offset, cases = classifier(source)
    out.mkdir(exist_ok=True, parents=True)
    (out / "Digits.mlmodel").write_bytes(model([sum(w, []), bias, sum(v, []), offset]))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
