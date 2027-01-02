# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare a MIL 1.3 sequence model with an independent NumPy decode."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

from check_quantized import decode


def check(binary, mil, weights):
    text = mil.read_text()
    blob = weights.read_bytes()
    tensors = decode(text, blob)
    norms = {}
    for line in text.splitlines():
        if " = layer_norm(" not in line:
            continue
        name = line.split(" = ", 1)[0].split()[-1]
        vectors = re.findall(r'(?:beta|gamma) = tensor<fp16, \[(\d+)\]>\(BLOBFILE\(.*?offset = uint64\((\d+)\)', line)
        assert len(vectors) == 2
        norms[name] = b"".join(np.frombuffer(blob, "<f2", int(n), int(off) + 64).tobytes()
                               for n, off in vectors)
    assert norms and any(t.ndim == 2 for t in tensors.values())
    expected = b"".join(tensors[k].tobytes() for k in sorted(tensors))
    expected += b"".join(norms[k] for k in sorted(norms))
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([binary, mil, weights], cwd=tmp, check=True)
        assert Path(tmp, "sequence.bin").read_bytes() == expected
        bad = Path(tmp, "bad.bin")
        offset = int(vectors[0][1])
        for pos, value in [(offset, b"\x00"), (offset + 64, b"\x00\x7c")]:
            bad.write_bytes(blob[:pos] + value + blob[pos+len(value):])
            assert subprocess.run([binary, mil, bad], cwd=tmp).returncode == 1
        for before, after in [("gamma = ", "gamma2 = "), ("axes = tensor<int32, [1]>([-1])",
                                                         "axes = tensor<int32, [1]>([0])")]:
            assert before in text
            bad.write_text(text.replace(before, after, 1))
            assert subprocess.run([binary, bad, weights], cwd=tmp).returncode == 1
    print("Sequence weights match NumPy. Invalid records and axes rejected.")


if __name__ == "__main__":
    check(*(Path(arg).resolve() for arg in sys.argv[1:]))
