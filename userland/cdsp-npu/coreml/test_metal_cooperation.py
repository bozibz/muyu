# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Real host Metal + public Core ML. The optional DSP transport is a mock."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

import numpy as np
from make_placement import generate
from make_native_rows import generate as native_rows
from test_dense3 import matrices, inputs

temp, out = map(Path, sys.argv[1:3])


def run(cmd, codes=(0,)):
    result = subprocess.run(cmd, text=True, capture_output=True, timeout=120)
    if result.returncode not in codes:
        raise RuntimeError((cmd[0], result.returncode, result.stdout[-600:], result.stderr[-600:]))
    return result


def compile_package(pkg):
    run(["xcrun", "coremlcompiler", "compile", pkg, pkg.parent])
    return pkg.with_suffix(".mlmodelc")


def create_inputs(d, x, weights):
    d.mkdir(parents=True)
    x = x.astype("<f2")
    x.tofile(d/"input.bin")
    for layer, matrix in enumerate(weights):
        x = (x.astype(np.float64) @ matrix.T).astype("<f2")
        if layer != 2:
            x = np.maximum(x, 0)
    if not np.isfinite(x).all():
        raise ValueError("nonfinite reference")
    x.tofile(d/"expected.bin")
    return d


def evaluate(name, model, mode, cases):
    p = run([temp/"client", model, mode, *cases])
    (out/f"{name}-{mode}.log").write_text(p.stdout)
    def lines(key):
        return [dict(x.split("=", 1) for x in line.split()) for line in p.stdout.splitlines()
                if line.startswith(key+"=")]
    scores, frames = lines("sample"), lines("frame")
    assert len(scores) == len(frames) == len(cases)
    quarantined = False
    for i, (s, f) in enumerate(zip(scores, frames)):
        assert s["exact"] == "1" and int(f["frame"]) == i+1 and f["selected"] == s["selected"]
        assert f["failed"] == f["timeout"] == f["gpu_wrong"] == "0"
        assert f["selected"] in ("gpu", "memory", "source", "dense", "split")
        if mode == "metal" or quarantined:
            assert f["attempted"] == "1" and f["selected"] == "gpu"
        if int(f["mismatch"]):
            assert f["mismatch"] == "2" and f["attempted"] == "3" and f["selected"] == "gpu"
            assert f["next"] == "3"
            quarantined = True
        if f["selected"] != "gpu":
            assert int(f["attempted"]) == 2 and int(f["cycles"]) > 0
            assert int(f["median_gpu_ns"])*95 >= int(f["median_neural_ns"])*100 > 0
    print(name, mode, len(frames), "exact, GPU", sum(f["selected"] == "gpu" for f in frames),
          "neural candidate", sum(f["selected"] != "gpu" for f in frames),
          "mismatch frames", [f["frame"] for f in frames if int(f["mismatch"])], flush=True)


def main():
    generate(temp)
    pkg = temp/"n64x256x128x3/Standard.mlpackage"
    generated = compile_package(pkg)
    weights = matrices((generated/"weights/weight.bin").read_bytes())
    cases = inputs(temp/"generated", weights)
    evaluate("generated", generated, "metal", cases)
    evaluate("generated", generated, "adaptive", cases*3)
    run([temp/"pair", generated, temp/"mock.elf", *cases])
    rng = np.random.default_rng(7558)
    for kind in ("structured", "signed", "limits"):
        path = temp/kind/"Model.mlpackage"
        shutil.copytree(pkg, path)
        file = path/"Data/com.apple.CoreML/weights/weight.bin"
        blob = bytearray(file.read_bytes())
        w = matrices(blob)
        for j, matrix in enumerate(w):
            if kind == "signed":
                matrix[:] = rng.integers(-3, 4, size=matrix.shape)/32
            else:
                matrix[:] = 0
                for col in range(len(matrix)):
                    if kind == "limits":
                        matrix[col,col] = (3 if j == 0 else 1)/32
                    else:
                        for k in range(4):
                            matrix[col,(col*3 + 5*k + 7*j)%256] = (-1 if (k+col+j)%4==1 else 1)/32
        file.write_bytes(blob)
        compiled = compile_package(path)
        if kind == "structured":
            # Nontrivial exact initial inputs followed by continuous ones.
            # Hardware timing is observed, never prescribed by the harness.
            cases = []
            for i in range(27):
                x = rng.integers(-4,5,(64,256))*32 if i<24 else rng.uniform(-1.,1.,(64,256))
                cases.append(create_inputs(temp/kind/str(i), x, w))
        elif kind == "limits":
            bits = np.arange(65536, dtype=np.uint16)
            bits[(bits&0x7c00)==0x7c00] = 0
            # Duplicate each input column into the second half. Rotate
            # signs and all finite encodings through the active 128 columns.
            cases = [create_inputs(temp/kind/str(i), np.tile(x.view("<f2").reshape(64,128), (1,2)), w)
                     for i,x in enumerate(np.split(bits,8))]
        else:
            cases = inputs(temp/kind/"samples", w)
        evaluate(kind, compiled, "metal", cases)
        evaluate(kind, compiled, "adaptive", cases)
    if not os.environ.get("NEURAL_MLP"):
        return
    reference = Path(os.environ["NEURAL_MLP"])
    cases = []
    for dist in ("t", "c"):
        for seed in (937,938,939):
            folder = temp/"retained"/(dist+str(seed))
            native_rows(reference,folder,seed,continuous=dist=="c")
            cases.append(folder)
    retained = temp/"retained/Standard.mlpackage"
    shutil.copytree(pkg,retained)
    shutil.copyfile(reference/"weights/weight.bin",retained/"Data/com.apple.CoreML/weights/weight.bin")
    compiled = compile_package(retained)
    for rel in ("model.mil","weights/weight.bin"):
        data = (reference/rel).read_bytes()
        assert data == (compiled/rel).read_bytes()
        print(rel,hashlib.sha256(data).hexdigest())
    for mode in ("metal", "adaptive", "adaptive_split"):
        evaluate("retained",compiled,mode,cases*2)
    paired = run([temp/"pair", reference, temp/"mock.elf", *cases])
    print(paired.stdout.strip())


if __name__=="__main__":
    main()
