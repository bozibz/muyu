# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reference for local MIL 1.3 quantized OCR layer tests. No system image data."""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path

import numpy as np


def decode(text, blob):
    tensors = {}
    for line in text.splitlines():
        if " = constexpr_blockwise_shift_scale(" not in line:
            continue
        name = line.split(" = ", 1)[0].split()[-1]
        args = line.split("(data = ")[1].split(")[groupId")[0]
        fields = re.split(r", (?:offset|scale) = (?=tensor)", args)
        parts = []
        for field in fields:
            kind, shape, body = re.fullmatch(r"tensor<(\w+), \[([\d, ]+)\]>\((.*)\)", field).groups()
            dims = tuple(map(int, shape.split(", ")))
            dtype = {"fp16": "<f2", "uint8": "u1"}[kind]
            if "BLOBFILE" in body:
                pos = int(re.search(r"uint64\((\d+)\)", body)[1])
                start = int.from_bytes(blob[pos+16:pos+24], "little")
                arr = np.frombuffer(blob, dtype, np.prod(dims), start)
            else:
                numbers = body.replace("[", "").replace("]", "").split(", ")
                arr = np.array([float.fromhex(x) if kind == "fp16" else int(x) for x in numbers], dtype)
            parts.append(arr.reshape(dims).astype(np.float64))
        data, zero, scale = parts
        tensors[name] = ((data-zero)*scale).astype("<f2")
    return tensors


def rejected(binary, text, data):
    with tempfile.TemporaryDirectory() as tmp:
        for needle, replacement in [
            ("offset = uint64(64)", "offset = uint64(0)"),
            ("tensor<uint8, [32]>", "tensor<uint8, [31]>"),
            ("offset = tensor<uint8, [32, 1, 1, 1]>", "offset = tensor<uint8, [32, 3, 1, 1]>"),
            ("const_2_to_fp160 =", "const_3_to_fp160 ="),
            ("[255, 255", "[256, 255"),
        ]:
            assert needle in text
            Path(tmp, "test.mil").write_text(text.replace(needle, replacement, 1))
            result = subprocess.run([binary, "test.mil", data], cwd=tmp)
            assert result.returncode == 1, needle
        Path(tmp, "test.mil").write_text(text)
        blob = data.read_bytes()
        for pos in [0, 4, 64, 68, 72, 80, 160, 385, len(blob)]:
            changed = bytearray(blob)
            if pos == len(blob):
                changed.pop()
            elif pos == 385:
                changed[pos] = 0x7c
            else:
                changed[pos] ^= 1
            Path(tmp, "bad.bin").write_bytes(changed)
            result = subprocess.run([binary, "test.mil", "bad.bin"], cwd=tmp)
            assert result.returncode == 1, pos


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--run", type=Path, help="run the host test and malformed input checks")
    args = p.parse_args()
    text = Path("model.mil").read_text()
    data = Path("weights1.bin").resolve()
    tensors = decode(text, data.read_bytes())
    if args.run:
        rejected(args.run.resolve(), text, data)
        # HWC values after normalization. Include negative and non-integral samples.
        x = np.random.default_rng(438).uniform(-2.25, 2.5, (480, 480, 3)).astype("<f2")
        x.tofile("input.bin")
        subprocess.run([args.run.resolve(), "model.mil", data], check=True)
    expected = b"".join(tensors[k].tobytes() for k in sorted(tensors))
    assert expected == Path("decoded.bin").read_bytes()
    print(f"exact constants={len(tensors)} coefficients={len(expected)//2}")
    x = np.fromfile("input.bin", "<f2").reshape(480, 480, 3)
    for i, name in enumerate(("first", "second", "branch", "grouped")):
        if i == 2:
            x = stem
        kernel = tensors[f"const_{2+2*i}_to_fp160"].astype(np.float64)
        bias = tensors[f"const_{3+2*i}_to_fp160"].astype(np.float64)
        if i in (0, 3):
            x = np.pad(x, ((1, 1), (1, 1), (0, 0)))
        step = 1 if i == 2 else 2
        patches = np.lib.stride_tricks.sliding_window_view(x, kernel.shape[2:], axis=(0, 1))[::step, ::step]
        groups = 6 if i == 3 else 1
        y = np.concatenate([
            np.einsum("hwcij,ocij->hwo", a.astype(np.float64), b)
            for a, b in zip(np.split(patches, groups, axis=2), np.split(kernel, groups))
        ], axis=2) + bias
        x = (np.maximum(y, 0) if i != 1 else y).astype("<f2")
        if i == 0:
            stem = x
        actual = np.fromfile(name+".bin", "<f2").reshape(x.shape)
        np.testing.assert_array_equal(actual, x)
        print(f"{name} exact={x.size} shape={x.shape}")


if __name__ == "__main__":
    main()
