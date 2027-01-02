# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare original Core ML, portable pipeline and both Muyu graph paths offline."""
import argparse
import csv
import ctypes
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import coremltools as ct
import numpy as np

from exact_pipeline import F16, convert, lower, pb, require

MODELS = ("bigmid", "geb256x512x256x3", "gtb256x512x256x3", "gsfb256x512x256x3",
          "n64x1024x512x3", "sfb256x784x512x10x3")
UNITS = (ct.ComputeUnit.ALL, ct.ComputeUnit.CPU_AND_NE, ct.ComputeUnit.CPU_ONLY)


def compile_model(path):
    subprocess.run(["xcrun", "coremlcompiler", "compile", path, path.parent],
                   check=True, stdout=subprocess.DEVNULL)


def generate(root):
    from make_batched_linear import generate as linear
    from make_large_conv import main as conv

    conv(root)
    (root / "bigmil").rename(root / "bigmid")
    shutil.copyfile(root / "bigmid/midpoints.json", root / "bigmid/digits.json")
    for mode in ("EXACT", "TANH_APPROXIMATION", "SIGMOID_APPROXIMATION"):
        linear(root, 256, 512, 256, biased=True, fp32=mode.startswith("SIGMOID"), gelu=mode)
    linear(root, 64, 1024, 512)
    linear(root, 256, 512, 10, inputs=784, fp32=True, biased=True, softmax=True)
    for name in MODELS:
        compile_model(root / name / "Standard.mlpackage")


def samples(x):
    rng = np.random.default_rng(8635)
    yield "fixture", x
    yield "zero", np.zeros_like(x)
    for i in range(3):
        yield f"random{i}", rng.uniform(-2, 2, x.shape).astype(x.dtype)
    grid = rng.integers(0, 0x4000, x.shape, dtype=np.uint16)
    low = grid.view(np.float16).astype("f4")
    high = (grid+1).view(np.float16).astype("f4")
    yield "midpoint", ((low+high)*0.5*rng.choice([-1., 1.], x.shape)).astype(x.dtype)
    yield "stride", rng.normal(0, 0.25, (*x.shape[:-1], x.shape[-1]*3)).astype(x.dtype)[..., 1::3]
    yield "tiny", rng.choice([0., 2**-24, -2**-24, 2**-14, -2**-14], x.shape).astype(x.dtype)


def oracle(compiled):
    # Read the compiler's textual program independently of the exporter.
    # The oracle covers the six known fixtures, not arbitrary MIL.
    text = (compiled / "model.mil").read_text()
    blob = (compiled / "weights/weight.bin").read_bytes()
    arrays, ops = {}, []
    for line in text.splitlines():
        if "BLOBFILE" in line:
            dims, key, offset = re.search(
                r"tensor<fp16, \[([, 0-9]+)\]> (\w+) = .*offset = tensor<uint64, \[\]>\(([0-9]+)\)", line).groups()
            shape = tuple(map(int, dims.split(", ")))
            arrays[key] = np.frombuffer(blob, "<f2", math.prod(shape), int(offset)+64).reshape(shape)
        if " = linear(" in line:
            bias, weight = re.search(r"linear\(bias = (\w+), weight = (\w+),", line).groups()
            ops.append(("linear", arrays[weight], arrays[bias]))
        if " = conv(" in line:
            ops.append(("conv", arrays[re.search(r"weight = (\w+),", line)[1]], None))
        for op in ("gelu", "relu", "softmax"):
            if " = "+op+"(" in line:
                ops.append((op, None, None))
    require(ops and ops[0][0] in ("linear", "conv"), "missing projection")

    def predict(x):
        y = x.astype("f2")
        for op, w, b in ops:
            a = y.astype("f8")
            if op == "linear":
                v = a @ w.T + b
            elif op == "conv":
                patches = np.lib.stride_tricks.sliding_window_view(a[0], (3, 3), axis=(1, 2))
                v = np.einsum("ochw,cijhw->oij", w, patches, optimize=True)[None]
            elif op == "relu":
                v = np.maximum(a, 0)
            elif op == "softmax":
                e = np.exp(a-a.max(1, keepdims=True))
                v = e/e.sum(1, keepdims=True)
            elif '"EXACT"' in text:
                v = 0.5*a*np.vectorize(math.erfc)(-a/np.sqrt(2))
            elif '"TANH_APPROXIMATION"' in text:
                v = 0.5*a*(1+np.tanh(np.sqrt(2/np.pi)*(a+0.044715*a**3)))
            else:
                require('"SIGMOID_APPROXIMATION"' in text, "unknown GELU mode")
                v = a/(1+np.exp(-1.702*a))
            y = v.astype("f2")
        require(np.isfinite(y).all(), "reference overflow")
        return y

    return predict, ops[-1][0] == "softmax"


def simulate(exe, folder, x, shape):
    # evaluatePacked uses HWC, whereas Core ML exposes CHW (or batch of one).
    if x.ndim == 4:
        x = x[0]
    if x.ndim == 3:
        x = np.moveaxis(x, 0, -1)
    run = subprocess.run([exe, folder], input=x.astype("<f2").tobytes(), capture_output=True)
    if run.returncode:
        raise RuntimeError((folder, run.returncode, run.stderr.decode()))
    stats = re.search(rb"simulated products=(\d+) mapped=(\d+) mapped_rpcs=(\d+) inline=(\d+)", run.stderr)
    products, mapped, rpcs, inline = map(int, stats.groups())
    require(products > 0 and mapped == 1 and rpcs > 0 and not inline, "unexpected transport")
    y = np.frombuffer(run.stdout, "<f2")
    if len(shape) >= 3:
        y = np.moveaxis(y.reshape(shape[-2], shape[-1], shape[-3]), -1, 0)
    return y.reshape(shape), products, rpcs


def replay(exe, folder, spec, x, dump):
    # Execute the actual custom stages. Replace only the native convolution
    # children by the production loader/packer and simulated U8 x S8 tile.
    live = {spec.description.input[0].name: x}
    with tempfile.TemporaryDirectory() as scratch:
        for i, part in enumerate(spec.pipeline.models):
            child = folder / f"model{i}"
            link = Path(scratch) / f"stage{i}.mlmodelc"
            link.symlink_to(child)
            model = ct.models.CompiledMLModel(str(link), compute_units=ct.ComputeUnit.CPU_ONLY)
            args = {f.name: live.pop(f.name) for f in part.description.input}
            prediction = model.predict(args)
            if part.HasField("neuralNetwork"):
                output = part.description.output[0]
                actual, products, rpcs = simulate(exe, child, next(iter(args.values())),
                                                  output.type.multiArrayType.shape)
                np.testing.assert_array_equal(actual, prediction[output.name])
                dump(i, actual.size, products, rpcs)
                prediction = {output.name: actual.astype("f4")}
            live.update(prediction)
    require(set(live) == {spec.description.output[0].name}, "dangling pipeline result")
    return next(iter(live.values()))


def reject_cases(folder, output):
    package = folder / "Standard.mlpackage"
    data = package / "Data/com.apple.CoreML"
    raw = (data / "model.mlmodel").read_bytes()
    blob = (data / "weights/weight.bin").read_bytes()

    def reject(spec, coefficients=blob):
        try:
            lower(spec, coefficients)
        except ValueError:
            return
        raise AssertionError("malformed model accepted")

    source = pb.Model.FromString(raw)
    require(lower(source, blob).description.input == source.description.input and
            lower(source, blob).description.output == source.description.output, "signature changed")
    for b in [blob[:-1], blob+b"X", bytes(64)+blob[64:], blob[:128]+b"\0\x7c"+blob[130:],
              blob[:128]+b"\x01\x00"+blob[130:]]:
        reject(source, b)
    block = source.mlProgram.functions["main"].block_specializations["CoreML6"]
    linear = next(op for op in block.operations if op.type == "linear")
    old = linear.inputs["x"].arguments[0].name
    linear.inputs["x"].arguments[0].name = "missing"
    reject(source)
    linear.inputs["x"].arguments[0].name = old
    op = next(op for op in block.operations if op.type != "const")
    op.outputs[0].name = source.description.input[0].name
    reject(source)
    before = output.read_bytes()
    try:
        convert(package, output)
    except FileExistsError:
        require(output.read_bytes() == before, "overwrote an existing file")
    else:
        raise AssertionError("overwrote an existing file")


def reject_tensors(compiled, spec):
    with tempfile.TemporaryDirectory() as temp:
        for index, invalid in [(0, [np.inf, np.nan, 65520]), (len(spec.pipeline.models)-1, [0.5, 2049, np.inf, np.nan])]:
            link = Path(temp) / f"stage{index}.mlmodelc"
            link.symlink_to(compiled / f"model{index}")
            model = ct.models.CompiledMLModel(str(link), compute_units=ct.ComputeUnit.CPU_ONLY)
            part = spec.pipeline.models[index]
            values = {f.name: np.zeros(tuple(f.type.multiArrayType.shape), "f4") for f in part.description.input}
            for value in invalid:
                next(iter(values.values())).flat[0] = value
                try:
                    model.predict(values)
                except RuntimeError as exc:
                    require("Invalid tensor" in str(exc), str(exc))
                else:
                    raise AssertionError("invalid runtime tensor accepted")


def profile(root, folder, converted, log):
    client = root / ("plan" if converted else "original")
    for flag in (["--default", "", "--cpu", "--strided"] if converted else ["--default", ""]):
        run = subprocess.run([client, "Standard.mlmodelc"] + ([flag] if flag else []), cwd=folder,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        plan = re.findall(r"preferred=(\w+) supported=", run.stdout)
        preferred = sum(p == "MLNeuralEngineComputeDevice" for p in plan)
        label = flag or "cpu_and_ne"
        log.write(f"\n{folder.name} converted={converted} mode={label} rc={run.returncode}\n{run.stdout}")
        log.flush()
        if converted:
            require(run.returncode in (0, 9) and "max_delta=0 " in run.stdout and plan, run.stdout)
            require(flag != "--cpu" or not preferred, "unexpected ANE preference in CPU-only control")
            if flag == "--default":
                print(f"{folder.name} default ANE preference {preferred}/{len(plan)}", flush=True)
        else:
            require(run.returncode in (0, 8, 9) and plan, run.stdout)


def neural_reference(root, ref):
    """Optional local reference. Leave the app and all its files untouched."""
    from make_native_rows import generate as native_rows
    from make_placement import generate as placement

    with tempfile.TemporaryDirectory() as scratch, (root / "neural.csv").open("x") as f, \
            (root / "neural-plan.log").open("x") as log:
        temp = Path(scratch)
        # native_rows checks both file digests before using any offsets.
        native_rows(ref, temp, 937)
        placement(temp)
        template = temp / "n64x256x128x3"
        compile_model(template / "Standard.mlpackage")
        require((template / "Standard.mlmodelc/model.mil").read_bytes() == (ref / "model.mil").read_bytes(),
                "compiler graph or coefficient layout differs from reference")
        src = template / "Standard.mlpackage/Data/com.apple.CoreML/model.mlmodel"
        spec = lower(pb.Model.FromString(src.read_bytes()), (ref / "weights/weight.bin").read_bytes())
        model = temp / "Standard.mlmodel"
        model.write_bytes(spec.SerializeToString())
        compile_model(model)
        profile(root, temp, True, log)
        copies = [(u.name, ct.models.CompiledMLModel(str(temp / "Standard.mlmodelc"), compute_units=u))
                  for u in UNITS]
        writer = csv.writer(f)
        writer.writerow("input seed path elements bit_differences simulated_products mapped_rpcs".split())
        for mode in ("ternary", "continuous"):
            for seed in (937, 938, 939):
                native_rows(ref, temp, seed, continuous=mode == "continuous")
                x = np.fromfile(temp / "input.bin", "<f2").reshape(64, 256)
                y = np.fromfile(temp / "expected.bin", "<f2").reshape(64, 128)
                actual, calls, rpcs = simulate(root / "sim", ref, x, y.shape)
                for path, result in [("MIL", actual), *[(n, m.predict({"image": x})["features"]) for n, m in copies]]:
                    np.testing.assert_array_equal(y, result)
                    count = int(np.count_nonzero(y.view("<u2") != result.astype("<f2").view("<u2")))
                    writer.writerow([mode, seed, path, y.size, count, calls if path == "MIL" else "",
                                     rpcs if path == "MIL" else ""])
                    require(not count, "binary16 encoding differs")


def run_test(root, fixtures):
    # Register the application's custom model with the test process.
    ctypes.CDLL(str(root / "stage.dylib"))
    if os.environ.get("NEURAL_MLP"):
        neural_reference(root, Path(os.environ["NEURAL_MLP"]).resolve())
    with (root / "placement.log").open("x") as log, (root / "accuracy.csv").open("x") as f, \
            (root / "transport.csv").open("x") as packed:
        writer, traffic = csv.writer(f), csv.writer(packed)
        writer.writerow("model input path elements unequal max_error max_row_error".split())
        traffic.writerow("model input stage elements products mapped_rpcs".split())
        for name in MODELS:
            folder = fixtures / name
            dest = root / "exact" / name
            dest.mkdir(parents=True)
            output = dest / "Standard.mlmodel"
            convert(folder / "Standard.mlpackage", output)
            compile_model(output)
            shutil.copyfile(folder / "digits.json", dest / "digits.json")
            if name.startswith("sfb"):
                reject_cases(folder, output)
            for path, converted in [(folder, False), (dest, True)]:
                profile(root, path, converted, log)
            spec = pb.Model.FromString(output.read_bytes())
            feature = spec.description.input[0]
            ty = feature.type.multiArrayType
            case = json.loads((folder / "digits.json").read_text())[0]
            x = np.asarray(case["pixels"], "f2" if ty.dataType == F16 else "f4").reshape(ty.shape)
            compiled = dest / "Standard.mlmodelc"
            src = folder / "Standard.mlmodelc"
            if name == "bigmid":
                reject_tensors(compiled, spec)
            original = ct.models.CompiledMLModel(str(src))
            copies = [(u.name, ct.models.CompiledMLModel(str(compiled), compute_units=u)) for u in UNITS]
            expected, soft = oracle(src)

            for label, v in samples(x):
                y = expected(v)
                if label == "fixture":
                    np.testing.assert_array_equal(y.ravel(), case["scores"])
                for mode, model in [("stock", original), *copies]:
                    pred = model.predict({feature.name: v})[spec.description.output[0].name]
                    require(pred.shape == y.shape and np.isfinite(pred).all(), "bad output")
                    error = np.abs(pred.astype("f8")-y)
                    drift = float(np.max(np.abs(pred.astype("f8").sum(-1)-1))) if soft else 0
                    writer.writerow([name, label, mode, y.size, int(np.count_nonzero(error)), error.max(), drift])
                    if mode != "stock":
                        np.testing.assert_array_equal(pred, y)
                        require(drift <= 0.0005, "probability normalization")
                # Preserve full coverage of the original MIL. Replay two complete
                # split graphs, including each intermediate projection.
                def record(idx, count, products, rpcs):
                    traffic.writerow([name, label, idx, count, products, rpcs])

                actual, calls, rpcs = simulate(root / "sim", src, v, y.shape)
                np.testing.assert_array_equal(actual, y)
                record("MIL", actual.size, calls, rpcs)
                if label in ("fixture", "random0"):
                    np.testing.assert_array_equal(replay(root / "sim", compiled, spec, v, record), y)
                packed.flush()
                f.flush()
            print(f"{name} exact outputs and simulated tiles passed", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--fixtures", type=Path)
    args = parser.parse_args()
    if not args.fixtures:
        args.fixtures = args.directory / "sources"
        generate(args.fixtures)
    run_test(args.directory, args.fixtures)
