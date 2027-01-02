# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Export a separate Core ML pipeline for static power-of-two projections.

The original model and its input/output interface are preserved. Only the
source protobuf and its constant blob are read. The app must link
MuyuExactStage.m for the CPU transforms around ordinary convolution models.
"""
import argparse
from dataclasses import dataclass
import math
from pathlib import Path
import struct

import numpy as np
from coremltools.proto import FeatureTypes_pb2 as ft, MIL_pb2 as mil, Model_pb2 as pb


F16, F32 = ft.ArrayFeatureType.FLOAT16, ft.ArrayFeatureType.FLOAT32
GELU = ("EXACT", "TANH_APPROXIMATION", "SIGMOID_APPROXIMATION")
MAX_BYTES = 8 << 20


def require(condition, message):
    if not condition:
        raise ValueError(message)


def tensor(value):
    require(value.HasField("tensorType"), "expected tensor")
    t = value.tensorType
    sizes = tuple(dim.constant.size for dim in t.dimensions)
    require(t.rank == len(sizes) <= 4 and all(0 < n <= 4096 for n in sizes), "non-static tensor")
    return t.dataType, sizes


def interface(feature):
    a = feature.type.multiArrayType
    expected = ft.FeatureType()
    expected.multiArrayType.shape.extend(a.shape)
    expected.multiArrayType.dataType = a.dataType
    require(feature.type == expected and a.dataType in (F16, F32), "unsupported model interface")
    return (mil.FLOAT16 if a.dataType == F16 else mil.FLOAT32), tuple(a.shape)


class Constants:
    def __init__(self, blob):
        self.blob, self.pos, self.records = blob, 64, 0

    def decode(self, value, output):
        require(value.type == output.type, "constant type mismatch")
        kind, shape = tensor(value.type)
        if value.HasField("immediateValue"):
            literal = value.immediateValue.tensor
            if kind == mil.STRING and not shape and len(literal.strings.values) == 1:
                return literal.strings.values[0]
            if kind == mil.INT32 and len(literal.ints.values) == math.prod(shape):
                return np.asarray(literal.ints.values, dtype=np.int32).reshape(shape)
            raise ValueError("unsupported literal")
        ref = value.blobFileValue
        size = 2 * math.prod(shape)
        start = (self.pos + 63) & ~63
        require(kind == mil.FLOAT16 and ref.fileName == "@model_path/weights/weight.bin" and
                ref.offset == start and start + 64 + size <= len(self.blob) and
                not any(self.blob[self.pos:start]) and
                self.blob[start:start+64] == struct.pack("<IIQQ40x", 0xdeadbeef, 1, size, start+64),
                "invalid FP16 constant record")
        x = np.frombuffer(self.blob, "<f2", size//2, start+64).reshape(shape)
        require(np.isfinite(x).all(), "nonfinite coefficients")
        self.pos = start + 64 + size
        self.records += 1
        return x

    def finish(self):
        require(self.pos == len(self.blob) and self.blob[:64] == struct.pack("<II56x", self.records, 2),
                "wrong weights size or record count")


@dataclass
class Projection:
    weight: np.ndarray
    bias: np.ndarray
    activation: str = "none"


def parse(source, blob):
    require(len(blob) <= MAX_BYTES and source.specificationVersion == 7 and source.WhichOneof("Type") == "mlProgram" and
            not source.isUpdatable, "expected a static Core ML 6 ML Program")
    desc, graph = source.description, source.mlProgram
    require(len(desc.input) == len(desc.output) == 1 and graph.version == 1 and
            set(graph.functions) == {"main"}, "expected one input, output and function")
    f = graph.functions["main"]
    require(f.opset == "CoreML6" and set(f.block_specializations) == {f.opset} and
            len(f.inputs) == 1, "invalid main function")
    block = f.block_specializations[f.opset]
    require(not block.inputs and len(block.outputs) == 1 and len(block.operations) <= 128, "invalid block")
    current = f.inputs[0].name
    kind, shape = tensor(f.inputs[0].type)
    require(current and current == desc.input[0].name and (kind, shape) == interface(desc.input[0]) and
            len(shape) in (2, 4) and math.prod(shape) <= 1048576, "bad input")
    table = Constants(blob)
    seen, used, constants, layers = {current}, set(), {}, []
    ended = False
    expanded = 0
    for op in block.operations:
        require(not ended and len(op.outputs) == 1 and not op.blocks, "unsupported control flow")
        out = op.outputs[0]
        require(out.name and out.name not in seen, "duplicate value")
        seen.add(out.name)
        if op.type == "const":
            require(not op.inputs and set(op.attributes) == {"name", "val"}, "invalid constant")
            constants[out.name] = table.decode(op.attributes["val"], out)
            continue
        require(set(op.attributes) == {"name"} and "x" in op.inputs, "invalid operation")
        args = {}
        for key, binding in op.inputs.items():
            require(len(binding.arguments) == 1, "expected one operand")
            name = binding.arguments[0].name
            if key == "x":
                require(name == current, "nonsequential connection")
            else:
                require(name in constants, "unbound constant")
                used.add(name)
                args[key] = constants[name]
        for key, value in args.items():
            if key in ("weight", "bias"):
                require(isinstance(value, np.ndarray) and value.dtype == np.float16, "expected FP16 coefficients")
            elif key in ("groups", "axis", "pad", "strides", "dilations"):
                expected = {"groups": (), "axis": (), "pad": (4,), "strides": (2,), "dilations": (2,)}
                require(isinstance(value, np.ndarray) and value.dtype == np.int32 and value.shape == expected[key],
                        "incorrect integer constant")
                args[key] = tuple(value.ravel())
            else:
                require(isinstance(value, str), "expected a string constant")
        if "weight" in args:
            expanded += args["weight"].nbytes
            require(expanded <= MAX_BYTES, "expanded matrix limit exceeded")
        dtype, dims = tensor(out.type)
        if op.type == "cast":
            if not layers:
                require(kind == mil.FLOAT32 and dtype == mil.FLOAT16 and args == {"dtype": "fp16"},
                        "bad entry cast")
            else:
                require(kind == mil.FLOAT16 and dtype == mil.FLOAT32 and args == {"dtype": "fp32"},
                        "bad exit cast")
                ended = True
            require(dims == shape, "shape-changing cast")
        elif kind != mil.FLOAT16 or dtype != kind:
            raise ValueError("expected FP16 operator boundaries")
        elif op.type == "linear":
            require(len(shape) == len(dims) == 2 and dims[0] == shape[0] and
                    set(args) == {"bias", "weight"} and
                    np.shape(args["weight"]) == (dims[1], shape[1]) and
                    np.shape(args["bias"]) == (dims[1],), "invalid linear")
            layers.append(Projection(args["weight"], args["bias"]))
        elif op.type == "conv":
            w = args.pop("weight", None)
            require(not layers and len(shape) == 4 and shape[0] == 1 and len(dims) == 4 and
                    dims == (1, dims[1], shape[2]-2, shape[3]-2) and
                    np.shape(w) == (dims[1], shape[1], 3, 3) and
                    args == dict(groups=(1,), pad=(0,0,0,0), strides=(1,1), dilations=(1,1),
                                 pad_type="valid"), "expected one valid 3x3 convolution")
            layers.append(Projection(w, np.zeros(dims[1], "<f2")))
        else:
            require(layers and layers[-1].activation == "none" and len(shape) == 2 and
                    shape == dims, "invalid activation order")
            if op.type == "relu" and not args:
                layers[-1].activation = "relu"
            elif op.type == "gelu" and set(args) == {"mode"} and args["mode"] in GELU:
                layers[-1].activation = args["mode"]
            elif op.type == "softmax" and args == {"axis": (-1,)}:
                layers[-1].activation = "softmax"
            else:
                raise ValueError("unsupported activation")
        current, kind, shape = out.name, dtype, dims
    table.finish()
    require(0 < len(layers) <= 16 and used == set(constants) and
            current == block.outputs[0] == desc.output[0].name and
            (kind, shape) == interface(desc.output[0]) and
            not any(p.activation == "softmax" for p in layers[:-1]), "unsupported graph output")
    return layers


def feature(dst, name, shape, dtype=F32):
    a = dst.add(name=name).type.multiArrayType
    a.shape.extend(shape)
    a.dataType = dtype


def transform(pipeline, inputs, outputs, **args):
    sub = pipeline.models.add(specificationVersion=7)
    sub.customModel.className = "MuyuExactStage"
    for key, value in args.items():
        p = sub.customModel.parameters[key]
        if isinstance(value, str):
            p.stringValue = value
        elif isinstance(value, bytes):
            p.bytesValue = value
        else:
            p.intValue = int(value)
    for f in inputs:
        feature(sub.description.input, *f)
    for f in outputs:
        feature(sub.description.output, *f)


def convolution(pipeline, matrix, src, dst):
    sub = pipeline.models.add(specificationVersion=2)
    feature(sub.description.input, *src)
    feature(sub.description.output, *dst)
    layer = sub.neuralNetwork.layers.add(name="dot_"+dst[0], input=[src[0]], output=[dst[0]])
    conv = layer.convolution
    conv.outputChannels, conv.kernelChannels = matrix.shape[:2]
    conv.nGroups = 1
    conv.kernelSize.extend([3, 3] if matrix.ndim == 4 else [1, 1])
    conv.stride.extend([1, 1])
    conv.dilationFactor.extend([1, 1])
    conv.valid.SetInParent()
    conv.weights.float16Value = matrix.astype("<f2").tobytes()


def lower(source, blob):
    """Build one app model. Each learned operation becomes one or more native convolutions."""
    layers = parse(source, blob)
    spec = pb.Model(specificationVersion=7)
    inp, out = source.description.input[0], source.description.output[0]
    spec.description.input.add().CopyFrom(inp)
    spec.description.output.add().CopyFrom(out)
    require(inp.name != out.name and not any(f.name.startswith("mxp_") for f in (inp, out)),
            "reserved feature name")
    current = (inp.name, tuple(inp.type.multiArrayType.shape), inp.type.multiArrayType.dataType)
    total = 0
    for index, layer in enumerate(layers):
        weight = layer.weight
        n, c = weight.shape[:2]
        require(isinstance(weight, np.ndarray) and isinstance(layer.bias, np.ndarray) and
                max(n, c) <= 1024, "invalid projection weights")
        if weight.ndim == 4:
            h, w = current[1][-2:]
            require(3 <= h <= 256 and 3 <= w <= 64 and 9*c <= 4096, "invalid spatial input")
            halo = 2
        else:
            rows = current[1][0]
            require(rows <= 256 and rows % 32 == 0, "expected up to 256 rows in groups of 32")
            h, w, halo = rows//32, 32, 0
        # Factor out the largest common power of two, including when
        # the normalized coefficients have more than one magnitude.
        # With a balanced digit of magnitude <= 2^(bits-1), the L1 bound
        # keeps every partial dot exact even in an FP16 accumulator.
        units = np.ldexp(weight.astype(np.float64), 24).astype(np.int64)
        occupied = int(np.bitwise_or.reduce(np.abs(units).ravel()))
        require(occupied, "empty projection")
        shift = (occupied & -occupied).bit_length() - 1
        power = shift - 24
        integer = units >> shift
        bound = int(np.abs(integer.reshape(n, -1)).sum(axis=1).max())
        require(1 <= bound <= 1024, "row sum bound exceeded")
        bits = (2048//bound).bit_length()
        digits = 40//bits+1
        # Respect the tablet's 4 MiB per-surface and per-patch limits.
        cap = min(8192//(h*w), 256//h, (32768 if w > 32 else 65536)//(max(n,c)*h))
        if halo:
            cap = min(cap, (4194304//(9*c*(w-2))+2)//h)
        require(cap > 0, "projection exceeds spatial limits")
        parts = (digits+cap-1)//cap
        total += parts
        require(total <= 16, "ANE program handle limit exceeded")
        groups = [(digits+parts-1-i)//parts for i in range(parts)]
        planes = [(f"mxp_a{index}_{i:02d}", (c,h*g,w)) for i,g in enumerate(groups)]
        products = [(f"mxp_r{index}_{i:02d}", (n,h*g-halo,w-halo)) for i,g in enumerate(groups)]
        params = dict(bits=bits, h=h, w=w, offset=halo)
        transform(spec.pipeline, [current], planes, **params, join=0)
        for src, dst in zip(planes, products, strict=True):
            convolution(spec.pipeline, integer, src, dst)
        if index+1 == len(layers):
            current = (out.name, tuple(out.type.multiArrayType.shape), out.type.multiArrayType.dataType)
        else:
            current = (f"mxp_h{index}", (h*w, n), F16)
        transform(spec.pipeline, products, [current], **params, join=1, power=power,
                  activation=layer.activation, bias=layer.bias.astype("<f2").tobytes())
    return spec


def convert(package, output):
    folder = package / "Data/com.apple.CoreML"
    model, weights = folder/"model.mlmodel", folder/"weights/weight.bin"
    require(model.stat().st_size <= (1 << 20) and weights.stat().st_size <= MAX_BYTES,
            "source exceeds size limits")
    spec = lower(pb.Model.FromString(model.read_bytes()), weights.read_bytes())
    with output.open("xb") as dst:
        dst.write(spec.SerializeToString())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    convert(args.source, args.output)
