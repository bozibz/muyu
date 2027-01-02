# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Independent NCHW reference for a local quantized MIL image graph."""
import argparse
from pathlib import Path
import re
import subprocess
import struct
import tempfile

import numpy as np

from check_quantized import decode


def convolution(x, w, bias, args):
    step = int(re.search(r"strides = .*?\(\[(\d+)", args)[1])
    groups = int(re.search(r"groups = int32\((\d+)", args)[1])
    pad = int(re.search(r"pad = .*?\(\[(\d+)", args)[1])
    if 'string("same")' in args:
        pad = w.shape[-1]//2
    if pad:
        x = np.pad(x, ((0, 0), (pad, pad), (pad, pad)))
    tiles = np.lib.stride_tricks.sliding_window_view(x, w.shape[-2:], axis=(1, 2))[:, ::step, ::step]
    c, h, width, kh, kw = tiles.shape
    cols = tiles.transpose(0, 3, 4, 1, 2).reshape(groups, c*kh*kw//groups, h*width)
    y = w.reshape(groups, len(w)//groups, -1) @ cols
    return y.reshape(len(w), h, width) + bias[:, None, None]


def resize(x):
    for axis in (1, 2):
        size = x.shape[axis]
        coords = np.clip((np.arange(size*2)+0.5)/2-0.5, 0, size-1)
        low, high = np.floor(coords).astype(int), np.ceil(coords).astype(int)
        weight = (coords-low).reshape((-1, 1) if axis == 1 else (1, -1))
        x = np.take(x, low, axis=axis)*(1-weight) + np.take(x, high, axis=axis)*weight
    return x


def evaluate(text, constants, image):
    lines = text.splitlines()
    values = {}
    outputs = lines[-2].split("(")[1].split(")")[0].split(", ")
    last = {key: index for index, line in enumerate(lines)
            for key in re.findall(r"\b[A-Za-z0-9_]+\b", line)}
    for i, line in enumerate(lines[4:-2], 4):
        lhs, expr = line.split(" = ", 1)
        key = lhs.split()[-1]
        op, args = expr.split("(", 1)
        if op == "constexpr_blockwise_shift_scale":
            continue
        dims = tuple(map(int, re.search(r"\[([\d, ]+)\]", lhs)[1].split(", ")))[-3:]
        inputs = dict(re.findall(r"\b(x|y|weight|bias) = (\w+)", args))
        x = values.get(inputs.get("x"))
        if x is not None:
            x = x.astype(np.float64)
        if op == "pixel_buffer_to_tensor":
            out = image.transpose(2, 0, 1)
        elif op in ("expand_dims", "cast"):
            out = x
        elif op == "conv":
            out = convolution(x, constants[inputs["weight"]].astype(np.float64),
                              constants[inputs["bias"]].astype(np.float64), args)
        elif op == "relu":
            out = np.maximum(x, 0)
        elif op == "sigmoid":
            out = 1/(1+np.exp(-x))
        elif op == "clip":
            out = np.clip(x, *map(float.fromhex, re.findall(r"fp16\(([^)]+)\)", args)))
        elif op == "softmax":
            exp = np.exp(x-x.max(axis=0))
            out = exp/exp.sum(axis=0)
        elif op == "reduce_mean":
            out = x.mean(axis=(1, 2), keepdims=True)
        elif op in ("avg_pool", "max_pool"):
            blocks = x.reshape(len(x), dims[1], 2, dims[2], 2)
            out = (np.mean if op == "avg_pool" else np.max)(blocks, axis=(2, 4))
        elif op == "concat":
            out = np.concatenate([values[k] for k in re.search(r"values = \(([^)]+)", args)[1].split(", ")])
        elif op == "slice_by_index":
            start = int(re.search(r"\(\[0, (\d+),", args)[1])
            out = x[start:start+dims[0]]
        elif op == "upsample_bilinear":
            out = resize(x)
        elif op in ("add", "mul", "sub"):
            y = values.get(inputs["y"])
            if y is None:
                y = np.array([float.fromhex(v) for v in re.findall(r"0x[0-9a-f.]+p[+-]\d+", args)])[:, None, None]
            out = {"mul": np.multiply, "sub": np.subtract, "add": np.add}[op](x, y)
        else:
            raise ValueError(op)
        assert out.shape == dims and np.isfinite(out).all(), (key, out.shape, dims)
        values[key] = out.astype("<f2")
        for name in list(values):
            if last[name] <= i:
                del values[name]
    return [values[name].transpose(1, 2, 0) for name in outputs]


def negative(binary, text, weights):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp, "test.mil")
        # E5RT adds group 5 in All mode. Keep the allowed key order closed.
        group = re.search(r"groupId = dict<uint32, uint64>\(.*?\), ", text)
        assert group
        for keys, expected in [([2, 7], 0), ([2, 3, 7, 8, 9], 0), ([2, 3, 5, 7, 8, 9], 0),
                               ([2, 3, 6, 7, 8, 9], 1), ([2, 3, 5, 5, 7, 8, 9], 1)]:
            entries = ", ".join("{%d, %d}" % (k, k + 1) for k in keys)
            path.write_text(text.replace(group[0], "groupId = dict<uint32, uint64>({" + entries + "}), ", 1))
            assert subprocess.run([binary, path, weights], capture_output=True).returncode == expected
        for old, new in [("FMT_32BGRA", "FMT_32RGBA"), ("groups = int32(6)", "groups = int32(7)"),
                         ("(slice_r,", "(missing,"),
                         ("align_corners = bool(false)", "align_corners = bool(true)"),
                         ("milId = uint64(30)", "milId = uint64(31)"), ("axis = int32(1)", "axis = int32(0)"),
                         ("} -> (", "} -> (undefined, ")]:
            assert old in text
            path.write_text(text.replace(old, new, 1))
            result = subprocess.run([binary, path, weights], stderr=subprocess.PIPE)
            assert result.returncode == 1, old


def check_layout(binary, weights):
    metadata = Path("metadata").read_bytes()
    mil = Path("model.mil").resolve()
    commands = []
    pos = 32
    for _ in range(struct.unpack_from("<I", metadata, 16)[0]):
        cmd, size, kind = struct.unpack_from("<III", metadata, pos)
        if cmd == 4 and kind == 3:
            commands.append(pos)
        pos += size
    assert len(commands) == 8
    with tempfile.TemporaryDirectory() as tmp:
        def verify(data, expected):
            Path(tmp, "metadata").write_bytes(data)
            result = subprocess.run([binary, mil, weights, "--layout"], cwd=tmp, stdout=subprocess.PIPE)
            assert result.returncode == expected

        verify(metadata, 0)
        verify(metadata[:pos-1], 6)
        # Roles, data types, channel counts, row strides, pixel packing, feature names and capacities.
        for idx, field in [(0, 9), (0, 30), (1, 5), (2, 8), (3, 11), (4, 24), (5, 31), (6, 32), (7, 13)]:
            changed = bytearray(metadata)
            changed[commands[idx]+field*4] ^= 1
            verify(changed, 6)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--validate", type=Path)
    p.add_argument("--generate", action="store_true")
    p.add_argument("--compare", type=Path)
    p.add_argument("--compare-surfaces", type=Path)
    p.add_argument("--compare-coreml", type=Path)
    args = p.parse_args()
    text = Path("model.mil").read_text()
    weights = Path("weights1.bin").resolve()
    if args.validate:
        subprocess.run([args.validate.resolve(), "model.mil", weights], check=True)
        negative(args.validate.resolve(), text, weights)
        check_layout(args.validate.resolve(), weights)
    if args.generate:
        image = np.random.default_rng(762).integers(0, 256, (480, 480, 4), dtype=np.uint8)
        image.tofile("image.bin")
        results = evaluate(text, decode(text, weights.read_bytes()), image)
        for i, output in enumerate(results):
            print(i, output.shape, output.min(), output.max())
            output.tofile(f"ref{i}.bin")
    if args.compare_coreml:
        folder = args.compare_coreml
        assert Path("image.bin").read_bytes() == (folder / "image.bin").read_bytes()
        for i in range(7):
            ref = Path(f"ref{i}.bin").read_bytes()
            values = (folder / f"coreml{i}.bin").read_bytes()
            if not ref or values != ref:
                raise ValueError(f"Core ML output {i} differs from the FP16 reference")
            print(i, len(ref) // 2, "exact")
    if args.compare_surfaces:
        folder = args.compare_surfaces
        assert Path("image.bin").read_bytes() == (folder / "image.bin").read_bytes()
        header = Path("metadata").read_bytes()
        assert header == (folder / "metadata").read_bytes()
        table = (folder / "descriptors.bin").read_bytes()
        assert len(table) == 8 * 660 + 0xb40
        proc = table[8 * 660:]
        assert proc[:512].split(b"\0")[0] == b"main_ane"
        assert struct.unpack_from("<I", proc, 0x600)[0] == 1
        assert struct.unpack_from("<I", proc, 0xa00)[0] == 7
        assert struct.unpack_from("<7I", proc, 0x604) == tuple(range(7))
        pos, index, buffers = 32, 0, 0
        for _ in range(struct.unpack_from("<I", header, 16)[0]):
            cmd, size, kind = struct.unpack_from("<III", header, pos)
            if cmd == 4 and kind == 3:
                base, count, j = (660, 7, buffers - 1) if buffers else (0, 1, 0)
                name = base + 44 * count + 512 * j
                layout = base + 556 * count + 104 * j
                symbol = struct.unpack_from("<I", header, pos + 32)[0]
                assert table[name:name + 512].split(b"\0")[0] == header[pos + symbol:pos + size].split(b"\0")[0]
                assert table[base + 4*j:base + 4*j + 4] == header[pos + 128:pos + 132]
                assert table[layout:layout + 24] == header[pos + 36:pos + 60]
                assert table[layout + 44:layout + 84] == header[pos + 80:pos + 120]
                buffers += 1
            if cmd == 4 and kind == 3 and struct.unpack_from("<I", header, pos + 20)[0] == 2:
                c, h, w = struct.unpack_from("<III", header, pos + 44)
                row = struct.unpack_from("<Q", header, pos + 96)[0]
                assert row >= w * 2 and row % 64 == 0
                ref = np.fromfile(f"ref{index}.bin", "<u2").reshape(h, w, c)
                raw = np.fromfile(folder / f"surface{index}.bin", "<u2").reshape(c, h, row // 2)
                assert not raw[:, :, w:].any(), "nonzero surface padding"
                np.testing.assert_array_equal(raw[:, :, :w], ref.transpose(2, 0, 1))
                print(index, c, h, w, row, "exact")
                index += 1
            pos += size
        assert index == 7 and buffers == 8
    if args.compare:
        assert Path("image.bin").read_bytes() == (args.compare/"image.bin").read_bytes()
        for i in range(7):
            ref = np.fromfile(f"ref{i}.bin", "<f2")
            actual = np.fromfile(args.compare/f"result{i}.bin", "<f2")
            assert ref.shape == actual.shape and np.isfinite(actual).all()
            print(i, len(ref), np.count_nonzero(ref != actual), np.max(np.abs(ref-actual)))
            np.testing.assert_array_equal(ref, actual)


if __name__ == "__main__":
    main()
