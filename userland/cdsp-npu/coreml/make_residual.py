# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate a residual block with an identity or projected path across two convolutions."""
import json
from pathlib import Path
import random
import struct
import argparse

from make_cnn import conv, spatial
from make_conv import feature
from make_digits import field
from make_wide import layer


def main(out, program=False, post_relu=False, project=False, spatial_project=False, pool=None):
    project = project or spatial_project
    out.mkdir(parents=True, exist_ok=False)
    rng = random.Random(8635)
    net, first = conv("image", "skip", 4, 8, rng)
    outputs = 16 if project else 8
    matrices = [[[rng.randint(-1, 1) for _ in range(8)] for _ in range(n)] for n in (8, outputs)]
    if project:
        shortcut = [[rng.randint(-1, 1) for _ in range(36 if spatial_project else 8)] for _ in range(16)]
    if program:
        import coremltools as ct
        from coremltools.converters.mil import Builder as mb
        import numpy as np

        @mb.program(input_specs=[mb.TensorSpec(shape=(1, 4, 6, 8))], opset_version=ct.target.iOS16)
        def graph(image):
            skip = mb.conv(x=image, weight=np.array(first, dtype=np.float32).reshape(8, 4, 3, 3))
            a, b = [np.array(m, dtype=np.float32).reshape(-1, 8, 1, 1) for m in matrices]
            branch = mb.conv(x=mb.relu(x=mb.conv(x=skip, weight=a)), weight=b)
            if spatial_project:
                skip = mb.conv(x=image, weight=np.array(shortcut, dtype=np.float32).reshape(16, 4, 3, 3))
            elif project:
                skip = mb.conv(x=skip, weight=np.array(shortcut, dtype=np.float32).reshape(16, 8, 1, 1))
            if pool:
                x = mb.add(x=skip, y=branch)
                if post_relu:
                    x = mb.relu(x=x)
                reduce = mb.max_pool if pool == "max" else mb.avg_pool
                return reduce(x=x, pad_type="valid", kernel_sizes=[4, 6], name="result")
            if post_relu:
                return mb.relu(x=mb.add(x=skip, y=branch), name="result")
            return mb.add(x=branch, y=skip, name="result")

        model = ct.convert(graph, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                           minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
        model.save(str(out / "Standard.mlpackage"))
    else:
        def convolution(source, target, matrix, channels=8, kernel=1):
            raw = b"".join(struct.pack(f"<{len(row)}e", *row) for row in matrix)
            params = (field(1, len(matrix)) + field(2, channels) + field(10, 1) + field(20, kernel) * 2
                      + field(30, 1) * 2 + field(40, 1) * 2 + field(50, b"")
                      + field(90, field(2, raw)))
            return layer(source, target, 100, params)

        net += convolution("skip", "linear0", matrices[0])
        net += layer("linear0", "positive", 130, field(10, b""))
        net += convolution("positive", "linear1", matrices[1])
        if spatial_project:
            net += convolution("image", "projection", shortcut, 4, 3)
        elif project:
            net += convolution("skip", "projection", shortcut)
        activation = "features" if pool else "result"
        target = "sum" if post_relu else activation
        net += field(1, field(1, target) + field(2, "linear1") + field(2, "projection" if project else "skip")
                     + field(3, target) + field(230, b""))
        if post_relu:
            net += layer("sum", activation, 130, field(10, b""))
        if pool:
            net += layer(activation, "result", 120, field(1, int(pool == "avg")) + field(30, b"") + field(60, 1))
        shape = (1, 1) if pool else (4, 6)
        desc = field(1, feature("image", 4, 6, 8)) + field(10, feature("result", outputs, *shape))
        (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    cases = []
    for _ in range(100):
        pixels = [rng.randint(-2, 2) for _ in range(192)]
        skip = spatial(pixels, 6, 8, first)
        values = skip
        for i, matrix in enumerate(matrices):
            values = [sum(w * values[c * 24 + j] for c, w in enumerate(row))
                      for row in matrix for j in range(24)]
            if not i:
                values = [max(0, v) for v in values]
        if spatial_project:
            skip = spatial(pixels, 6, 8, shortcut)
        elif project:
            skip = [sum(w * skip[c * 24 + j] for c, w in enumerate(row))
                    for row in shortcut for j in range(24)]
        scores = [a + b for a, b in zip(values, skip, strict=True)]
        if post_relu:
            scores = [max(0, v) for v in scores]
        if pool:
            planes = [scores[i:i+24] for i in range(0, len(scores), 24)]
            scores = [max(p) if pool == "max" else struct.unpack("<e", struct.pack("<e", sum(p)/24))[0]
                      for p in planes]
        cases.append(dict(pixels=pixels, scores=scores))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--program", action="store_true")
    parser.add_argument("--post-relu", action="store_true")
    parser.add_argument("--pool", choices=("max", "avg"))
    projection = parser.add_mutually_exclusive_group()
    projection.add_argument("--project", action="store_true")
    projection.add_argument("--spatial-project", action="store_true")
    main(**vars(parser.parse_args()))
