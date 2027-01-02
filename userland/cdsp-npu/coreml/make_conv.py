# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate a spatial Core ML convolution with exact independent references."""
import argparse
import json
from pathlib import Path
import random
import struct

from make_digits import field
from make_wide import layer


def feature(name, *dims):
    array = b"".join(field(1, d) for d in dims) + field(2, 65568)
    return field(1, name) + field(3, field(5, array))


def main(out, kernel, project=False, zero=False, width=9, groups=1, outputs=16, program=False, stride=1, same=False):
    out.mkdir(parents=True, exist_ok=False)
    channels, height = 8, 6
    per_group = channels // groups
    span = 1 if same else kernel
    oh, ow = (height - span) // stride + 1, (width - span) // stride + 1
    top = max(0, (oh - 1) * stride + kernel - height) // 2
    left = max(0, (ow - 1) * stride + kernel - width) // 2
    desc = field(1, feature("image", channels, height, width))
    desc += field(10, feature("response", 12 if project else outputs, oh, ow))
    rng = random.Random(8635)
    k = per_group * kernel * kernel
    weights = [[rng.randrange(-2, 3) for _ in range(k)] for _ in range(outputs)]
    bias = [rng.randrange(-4, 5) for _ in range(outputs)]
    matrix = b"".join(struct.pack(f"<{k}e", *row) for row in weights)
    params = (field(1, outputs) + field(2, per_group) + field(10, groups)
              + field(20, kernel) * 2 + field(30, stride) * 2 + field(40, 1) * 2
              + field(51 if same else 50, b"") + field(70, 1) + field(90, field(2, matrix))
              + field(91, field(2, struct.pack(f"<{outputs}e", *bias))))
    net = layer("image", "features" if project else "response", 100, params)
    if project:
        net += layer("features", "positive", 130, field(10, b""))
        projection = [[rng.randrange(-1, 2) for _ in range(outputs)] for _ in range(12)]
        packed = b"".join(struct.pack(f"<{outputs}e", *row) for row in projection)
        pointwise = (field(1, 12) + field(2, outputs) + field(10, 1) + field(20, 1) * 2
                     + field(30, 1) * 2 + field(40, 1) * 2 + field(50, b"")
                     + field(90, field(2, packed)))
        net += layer("positive", "response", 100, pointwise)
    if program:
        import coremltools as ct
        from coremltools.converters.mil import Builder as mb
        import numpy as np

        shape = (1, channels, height, width)
        w = np.array(weights, dtype=np.float32).reshape(outputs, per_group, kernel, kernel)
        b = np.array(bias, dtype=np.float32)

        @mb.program(input_specs=[mb.TensorSpec(shape=shape)], opset_version=ct.target.iOS16)
        def graph(image):
            x = mb.conv(x=image, weight=w, bias=b, groups=groups, strides=[stride, stride],
                        pad_type="same" if same else "valid", name="features" if project else "response")
            if project:
                point = np.array(projection, dtype=np.float32).reshape(12, outputs, 1, 1)
                x = mb.conv(x=mb.relu(x=x), weight=point, name="response")
            return x

        model = ct.convert(graph, convert_to="mlprogram", compute_precision=ct.precision.FLOAT16,
                           minimum_deployment_target=ct.target.iOS16, skip_model_load=True)
        model.save(str(out / "Standard.mlpackage"))
    else:
        (out / "Standard.mlmodel").write_bytes(field(1, 2) + field(2, desc) + field(500, net))
    cases = []
    for _ in range(100):
        pixels = [0] * (channels * height * width) if zero else [rng.randrange(-4, 5) for _ in range(channels * height * width)]
        scores = []
        for index, (row, b) in enumerate(zip(weights, bias)):
            start = index // (outputs // groups) * per_group
            for y in range(oh):
                for x in range(ow):
                    patch = [pixels[(c * height + y * stride + j - top) * width + x * stride + i - left]
                             if top <= y * stride + j < height + top and left <= x * stride + i < width + left else 0
                             for c in range(start, start + per_group) for j in range(kernel) for i in range(kernel)]
                    scores.append(b + sum(v * w for v, w in zip(patch, row)))
        if project:
            scores = [sum(max(0, scores[c * oh * ow + pos]) * weight for c, weight in enumerate(row))
                      for row in projection for pos in range(oh * ow)]
        cases.append(dict(pixels=pixels, scores=scores))
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("kernel", type=int, choices=(1, 3))
    parser.add_argument("--project", action="store_true", help="append ReLU and a bias-free 1x1 convolution")
    parser.add_argument("--zero", action="store_true", help="use all-zero activations and retain bias")
    parser.add_argument("--width", default=9, type=int, choices=range(3, 65))
    parser.add_argument("--groups", type=int, choices=(1, 2, 4, 8), default=1)
    parser.add_argument("--outputs", type=int, choices=(8, 16), default=16)
    parser.add_argument("--program", action="store_true", help="export as NCHW ML Program")
    parser.add_argument("--stride", type=int, choices=(1, 2), default=1)
    parser.add_argument("--same", action="store_true", help="use SAME_UPPER zero padding")
    args = parser.parse_args()
    if args.same and args.kernel != 3:
        parser.error("--same requires a 3x3 kernel")
    main(args.out, args.kernel, args.project, args.zero, args.width, args.groups, args.outputs, args.program, args.stride, args.same)
