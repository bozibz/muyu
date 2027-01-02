# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests of dispatch, half rounding and the mapped DSP protocol."""
import csv
import ctypes
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

from coremltools.proto import Model_pb2 as pb
import numpy as np

import make_native_rows
import make_placement


def command(args, allowed=(0,)):
    result = subprocess.run(args, capture_output=True, text=True, timeout=90)
    if result.returncode not in allowed:
        raise AssertionError((args[0], result.returncode, result.stdout[-200:], result.stderr[-1000:]))
    return result


def compile_model(source):
    command(["xcrun", "coremlcompiler", "compile", source, source.parent])
    return source.with_suffix(".mlmodelc")


def inputs(dest, weights):
    def case(name, values):
        folder = dest / name
        folder.mkdir(parents=True)
        x = values.astype("<f2")
        x.tofile(folder / "input.bin")
        for layer, w in enumerate(weights):
            x = (x.astype("f8") @ w.T).astype("<f2")
            if layer < 2:
                x = np.maximum(x, 0)
        x.tofile(folder / "expected.bin")
        return folder
    rng = np.random.default_rng(476)
    shape = (64, 256)
    return [case("ternary", rng.integers(-1, 2, shape)),
            case("continuous", rng.uniform(-1., 1., shape)),
            case("mixed", rng.normal(0, 1, shape)*rng.choice([2**-18, 2**-11, 0.125, 1, 8], shape)),
            case("tiny", rng.choice([0., 2**-24, -2**-24, -2**-14, 2**-14], shape)),
            case("zero", np.zeros(shape))]


def invalid_rows(folder):
    src = TEMP / "damaged.mlmodelc"
    shutil.copytree(folder, src)
    net, shape = src / "model.espresso.net", src / "model.espresso.shape"
    data = src / "model.espresso.weights"
    original = data.read_bytes()
    graph = json.loads(net.read_text())
    sizes = json.loads(shape.read_text())
    run = lambda code: command([TEMP/"replay", "--validate", src], (code,))
    run(0)
    for key, value in [("_rank", 3), ("k", 2), ("n", 2), ("h", 63), ("w", 128)]:
        bad = json.loads(json.dumps(sizes))
        bad["layer_shapes"][graph["layers"][1]["bottom"]][key] = value
        shape.write_text(json.dumps(bad))
        run(1)
    shape.write_text(json.dumps(sizes))
    for key, value, rc in [("bottom", graph["layers"][0]["bottom"], 1), ("has_relu", 0, 2),
                            ("blob_weights_f16", graph["layers"][0]["blob_weights_f16"], 1),
                            ("blob_weights", 3, 1)]:
        bad = json.loads(json.dumps(graph))
        bad["layers"][1][key] = value
        net.write_text(json.dumps(bad))
        run(rc)
    net.write_text(json.dumps(graph))
    count, = struct.unpack_from("<Q", original)
    pos = 8 + 16*count
    for i in range(count):
        key, length = struct.unpack_from("<QQ", original, 8+16*i)
        if key == graph["layers"][0]["blob_weights_f16"]:
            break
        pos += length
    for half, rc in [(0x7c00, 1), (0x7e00, 1), (0x2801, 2)]:
        data.write_bytes(original[:pos]+struct.pack("<H", half)+original[pos+2:])
        run(rc)
    data.write_bytes(original[:-1])
    run(1)


def replay(label, folder, cases, hwx="-"):
    result = command([TEMP/"replay", TEMP/"mock.elf", folder, hwx, *cases])
    rows = list(csv.DictReader(result.stdout.splitlines()))
    assert len(rows) == len(cases)
    assert all(r["outputs"] == "8192" and r["fused_rpc"] == "1" and int(r["fused_products"]) >= 160 for r in rows)
    (OUT / f"{label}.csv").write_text(result.stdout)
    print(label, len(rows), "predictions verified, one simulated RPC each")
    return rows


def route(label, folder, cases):
    for policy in ["all", "all_main", "cpu_ne", "cpu", "cpu_gpu"]:
        result = command([TEMP/"route", folder, policy, *cases], (0, 9))
        (OUT / f"{label}-{policy}.log").write_text(result.stdout)
        trials = [dict(item.split("=", 1) for item in line.split()) for line in result.stdout.splitlines()]
        assert len(trials) == len(cases)
        rejected = 0
        for i, output in enumerate(trials):
            assert output["exact"] == "1" and int(output["sample"]) == i
            attempted = int(output["attempted"])
            assert not rejected & attempted
            rejected |= int(output["mismatched"]) | int(output["failed"])
            chosen = output["selected"]
            if policy in ("cpu", "cpu_gpu"):
                assert attempted & 14 == 0 and chosen in ("source", "reference")
            elif chosen != "reference":
                hit, num = map(int, output["original" if chosen == "source" else chosen].split("/"))
                assert (hit == num and hit) or (chosen in ("source","memory") and num == 5 and hit in (3,4))
            if chosen != "reference":
                bit = 1 << ("source", "dense", "split", "memory").index(chosen)
                assert attempted & bit and not rejected & bit
        if any(t["selected"] == "reference" for t in trials):
            assert result.returncode == 9
        print(label, policy, [t["selected"] for t in trials])


def ordered_replay(label, folder, cases, hwx="-"):
    result = command([TEMP/"step", "--ordered", TEMP/"mock.elf", folder, hwx, *cases])
    rows = list(csv.DictReader(result.stdout.splitlines()))
    assert len(rows) == len(cases)
    for row, sample in zip(rows, cases):
        assert row["outputs"] == "8192" and row["ordered_rpc"] == "1"
        a, b = (np.fromfile(sample/name, "<u2") for name in ("step.bin", "expected.bin"))
        assert int(row["layer_diff"]) == np.count_nonzero(a != b)
    (OUT / f"{label}.csv").write_text(result.stdout)
    compact = command([TEMP/"compact", "--compact", TEMP/"mock.elf", folder, hwx, *cases])
    new_rows = list(csv.DictReader(compact.stdout.splitlines()))
    assert len(new_rows)==len(rows)
    for original,new in zip(rows,new_rows):
        assert original["weight_bytes"]=="163840"
        assert new["weight_bytes"]==("40960" if label in ("retained-step","cache-step") else "81920")
        assert new["ordered_products"]=="48"
        assert new==dict(original,weight_bytes=new["weight_bytes"],ordered_products="48")
    (OUT / f"{label.replace('-step','-compact')}.csv").write_text(compact.stdout)
    print(label, len(rows), "ordered predictions verified, one simulated RPC each")
    return rows


def check_tag_and_system(model, weights, samples, ordered):
    def token(pid, epoch):
        coeffs = b"".join((matrix * 32).astype("i1").tobytes() for matrix in weights)
        return hashlib.sha256(b"muyu.ordered.fp16.rows.v1\0" + struct.pack("<QQQ", 2, epoch, pid) + coeffs).hexdigest()
    assert all(row["test_tag"] == token(222,123) for row in ordered)
    args = [TEMP/"stock", "identity", model, "000000000000007b", str(os.getpid())]
    # Framework Python may exec Python.app instead of the venv launcher.
    current=ctypes.create_string_buffer(4096)
    assert ctypes.CDLL("/usr/lib/libproc.dylib").proc_pidpath(os.getpid(), current, len(current))>0
    executable=Path(os.fsdecode(current.value))
    claim = command([*args, executable]).stdout.split()
    assert len(claim)==2 and claim[0]==token(os.getpid(),123)
    command([*args,TEMP/"stock"], (65,))
    command([*args[:3], "0000000000000000", *args[4:], executable], (64,))
    with (OUT/"system.csv").open("w") as f:
        w = csv.writer(f)
        w.writerow("mode sample unequal_step unequal_layer refs numeric_exit".split())
        for phase in ["url","async","memory","repeated-url"]:
            mode = "url" if phase == "repeated-url" else phase
            result = command([TEMP/"stock",mode,model,"000000000000007b",*samples],(0,8))
            rows = [dict(t.split("=",1) for t in s.split()) for s in result.stdout.splitlines()]
            assert len(rows)==len(samples) and len({r["tag"] for r in rows})==1
            for k,(r,expected) in enumerate(zip(rows,ordered)):
                assert r["sample"]==str(k) and r["mode"]==mode and r["halfwords"]=="8192"
                assert expected["layer_diff"]==r["references_differ"]
                w.writerow([phase,expected["sample"],r["unequal_step"],r["unequal_layer"],
                            r["references_differ"],result.returncode])
            assert bool(result.returncode)==any(int(r["unequal_step"]) for r in rows)
    # Never let plan inspection prewarm the first URL prediction.
    with (OUT/"plans.log").open("w") as f:
        for mode in ("url", "memory"):
            result = command([TEMP/"stock", "plan-"+mode, model])
            plan = dict(item.split("=") for item in result.stdout.strip().split())
            assert plan["plan_only"] == mode and len(plan["preferred"]) == 5
            assert set(plan["preferred"]) <= set("ACG?")
            assert plan["ane_supported"] in {f"{j}/5" for j in range(6)}
            f.write(result.stdout)


def check_direct(model, samples):
    # Core ML may schedule a different backend on another host. Only the
    # strict reference can pass, even if the other reference matches.
    with (OUT / "direct-rounding.csv").open("w") as f:
        writer = csv.writer(f)
        writer.writerow(["sample", "layer_diff", "step_diff", "oracle_diff", "exit"])
        for sample in samples:
            p = subprocess.run([TEMP/"ordinary", model, "--direct-half"], cwd=sample,
                               capture_output=True, text=True, timeout=90)
            assert p.returncode in (0, 8), (p.stdout, p.stderr)
            assert "preferred=" not in p.stdout
            line, = [s for s in p.stdout.splitlines() if s.startswith("halfwords=")]
            values = dict(word.split("=") for word in line.split())
            expected, step = [np.fromfile(sample/name, "<u2") for name in ("expected.bin","step.bin")]
            count = np.count_nonzero(expected != step)
            assert 0 < count == int(values["references_differ"]) <= 8192
            a, b = int(values["unequal_layer"]), int(values["unequal_step"])
            assert 0 <= a <= 8192 and 0 <= b <= 8192 and abs(a-b) <= count <= a+b
            assert (p.returncode == 0) == (a == 0) == ("direct=1" in p.stdout)
            writer.writerow([sample.parent.name+sample.name, a, b, count, p.returncode])
    bad = TEMP / "invalid-reference"
    shutil.copytree(samples[0], bad)
    for damage in (b"short", bytes.fromhex("007c")*8192):
        (bad/"step.bin").write_bytes(damage)
        p = subprocess.run([TEMP/"ordinary", model, "--direct-half"], cwd=bad,
                           capture_output=True, text=True, timeout=90)
        assert p.returncode == 4 and "direct=1" not in p.stdout
    # The zero-bias graph is exact for zero input under either convention.
    # A single altered sign bit in the layer reference must still fail.
    (bad/"digits.json").write_text(json.dumps([dict(pixels=[0]*16384, scores=[0]*8192, halfReference=True)]))
    (bad/"step.bin").write_bytes(bytes(16384))
    for sign in (0, 1):
        (bad/"expected.bin").write_bytes(bytes(16383) + bytes([sign << 7]))
        p = subprocess.run([TEMP/"ordinary", model, "--direct-half"], cwd=bad,
                           capture_output=True, text=True, timeout=90)
        assert p.returncode == 8*sign and f"unequal_layer={sign} unequal_step=0" in p.stdout


def run(name, compiled, cases, weights):
    folder = TEMP / name
    folder.mkdir()
    plain = folder / "Dense.mlmodel"
    split = folder / "Split.mlmodel"
    memory = folder / "Memory.mlmodel"
    command([TEMP/"replay", "--emit", compiled, plain, split, memory])
    # Require equality of every ML Program operation, edge, shape and
    # blob offset, including reuse of the first bias. Ignore build metadata.
    package = compiled.with_suffix(".mlpackage")
    original = pb.Model.FromString((package / "Data/com.apple.CoreML/model.mlmodel").read_bytes())
    original.description.ClearField("metadata")
    original.mlProgram.attributes.pop("buildInfo", None)
    assert pb.Model.FromString(memory.read_bytes()) == original
    spec = pb.Model.FromString(plain.read_bytes())
    assert spec.WhichOneof("Type") == "neuralNetwork"
    assert list(spec.description.input[0].type.multiArrayType.shape) == [64, 256]
    assert list(spec.description.output[0].type.multiArrayType.shape) == [64, 128]
    ops = spec.neuralNetwork.layers
    assert [op.WhichOneof("layer") for op in ops] == [
        "innerProduct", "activation", "innerProduct", "activation", "innerProduct"]
    exact = pb.Model.FromString(split.read_bytes())
    assert spec.description == exact.description and len(exact.pipeline.models) == 9
    for i, w in enumerate(weights):
        assert w.astype("<f2").tobytes() == ops[2*i].innerProduct.weights.float16Value
        raw = exact.pipeline.models[3*i+1].neuralNetwork.layers[0].convolution.weights.float16Value
        np.testing.assert_array_equal(np.frombuffer(raw, "<f2").reshape(w.shape), w*32)
    native = compile_model(plain)
    base = replay(name+"-mil", compiled, cases)
    assert replay(name+"-dense", native, cases) == base
    if name == "generated":
        invalid_rows(native)
    for fp32 in (False, True):
        file = folder / ("Point32.mlmodel" if fp32 else "Point16.mlmodel")
        file.write_bytes(make_placement.pointwise(weights, fp32))
        assert replay(name+"-"+file.stem, compile_model(file), cases) == base
    route(name, compiled, cases)
    return base


def matrices(blob):
    return [np.frombuffer(blob, "<f2", n*256, off+64).reshape(n, 256)
            for off, n in [(64, 256), (131776, 256), (262912, 128)]]


def check_rounding_edges(template):
    rng = np.random.default_rng(228348)
    for label in ("finite", "lattice", "mixed"):
        d = TEMP / label
        pkg = d / "Model.mlpackage"
        shutil.copytree(template, pkg)
        coeff = pkg / "Data/com.apple.CoreML/weights/weight.bin"
        blob = bytearray(coeff.read_bytes())
        weights = matrices(blob)
        for i, w in enumerate(weights):
            if label != "finite":
                w[:] = rng.integers(-3, 4, size=w.shape) / 32
                continue
            # Both signs reach the final layer through disjoint ReLU paths.
            w[:] = 0
            idx = np.arange(len(w))
            w[idx, idx] = 1/32
            if i == 0:
                w[idx[128:], idx[128:]] = -1/32
            if i == 2:
                w[idx, idx+128] = -1/32
        coeff.write_bytes(blob)
        compiled = compile_model(pkg)
        if label == "finite":
            bits = np.arange(65536, dtype="<u2")
            bits[(bits & 0x7c00) == 0x7c00] = 0
            values = [np.tile(a.view("<f2").reshape(64,128), (1,2)) for a in np.split(bits,8)]
        elif label == "lattice":
            values = [rng.integers(-1, 2, size=(64,256))*2.**s for s in (-20,-19,11,12)]
        else:
            values = [rng.normal(size=(64,256))*2.**s for s in (-20,-4,6)]
            values.append(rng.choice([0.,-0.,2.**-24,-2.**-24,1.,-1.,0.55,-0.12,2048.,-2048.],(64,256)))
        cases = []
        for i, value in enumerate(values):
            case = d / str(i)
            case.mkdir()
            layer = step = value.astype("<f2")
            layer.tofile(case/"input.bin")
            for w in weights:
                layer = (layer.astype("f8") @ w.T).astype("<f2")
                x = step.astype("f8")
                step = np.zeros_like(layer)
                for k in range(256):
                    step = (step + x[:, k, None]*w[None, :, k]).astype("<f2")
                # Each linear here has a +0 bias even on the last layer.
                step = step + np.float16(0)
                if len(w)==256:
                    layer = np.maximum(layer, 0)
                    step = np.maximum(step, 0)
            assert np.isfinite(layer).all() and np.isfinite(step).all()
            layer.tofile(case/"expected.bin")
            step.tofile(case/"step.bin")
            cases.append(case)
        rows = ordered_replay(label+"-step", compiled, cases)
        if label == "lattice":
            assert [int(r["ordered_products"]) for r in rows] == [5120,3200,3200,5120]


def main():
    make_placement.generate(TEMP)
    template = TEMP / "n64x256x128x3/Standard.mlpackage"
    local = compile_model(template)
    weights = matrices((local / "weights/weight.bin").read_bytes())
    cases = inputs(TEMP / "generated-cases", weights)
    run("generated", local, cases, weights)
    check_rounding_edges(template)
    # A valid all-zero prediction can select the primary candidate, then
    # a differing later input must still trigger verification and rejection.
    route("zero-first", local, [cases[-1], *cases[:-1]])
    invalid = TEMP / "bad-input"
    invalid.mkdir()
    x = np.zeros((64,256),"<f2")
    x[0,0] = np.inf
    x.tofile(invalid / "input.bin")
    command([TEMP/"route",local,"all",invalid],(4,))
    if not os.environ.get("NEURAL_MLP"):
        return
    reference = Path(os.environ["NEURAL_MLP"])
    samples = []
    for distribution in ("t", "c"):
        for seed in (937,938,939):
            sample = TEMP / distribution / str(seed)
            make_native_rows.generate(reference,sample,seed,continuous=distribution=="c",compare_fma=True)
            samples.append(sample)
    # A retained snapshot need only contain model.mil and weight.bin.
    # Rebuild the container from the identical generated graph in scratch.
    d = TEMP / "container"
    d.mkdir()
    package = d / "Standard.mlpackage"
    shutil.copytree(template, package)
    blob = (reference / "weights/weight.bin").read_bytes()
    (package / "Data/com.apple.CoreML/weights/weight.bin").write_bytes(blob)
    compiled = compile_model(package)
    with (OUT / "source.sha256").open("w") as f:
        for path in ("model.mil", "weights/weight.bin"):
            payload = (reference / path).read_bytes()
            assert payload == (compiled / path).read_bytes()
            print(hashlib.sha256(payload).hexdigest(), path, file=f)
    check_direct(compiled, samples)
    ordered = ordered_replay("retained-step", compiled, samples)
    assert [int(r["ordered_products"]) for r in ordered] == [3200]*3 + [5120]*3
    check_tag_and_system(compiled, matrices(blob), samples, ordered)
    rows = run("retained", compiled, samples, matrices(blob))
    assert [(int(r["fused_products"]),int(r["original_rpc"])) for r in rows] == [
        (192,3),(192,3),(192,3),(520,3),(528,4),(512,3)]
    if os.environ.get("NEURAL_HWX"):
        assert replay("cache", reference.parent, samples, os.environ["NEURAL_HWX"]) == rows
        assert ordered_replay("cache-step", reference.parent, samples, os.environ["NEURAL_HWX"]) == ordered
    print("Retained reference matched 49152 FP16 results per route")


if __name__ == "__main__":
    TEMP, OUT = map(Path, sys.argv[1:])
    main()
