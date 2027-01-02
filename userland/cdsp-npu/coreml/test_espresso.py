# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise a local Espresso test binary and model, without a DSP for rejection tests."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from make_chain import main as make_chain
from make_conv import main as make_conv
from make_cnn import main as make_cnn
from make_head import main as make_head
from make_residual import main as make_residual


def run(directory):
    source = directory / "Standard.mlmodelc"
    binary = directory / "muyu-espresso-test"
    with tempfile.TemporaryDirectory() as tmp:
        def validate(name, generator, inputs, outputs, *args):
            dest = Path(tmp) / name
            generator(dest, *args)
            subprocess.run(["xcrun", "coremlcompiler", "compile", dest / "Standard.mlmodel", dest],
                           check=True, stdout=subprocess.DEVNULL)
            proc = subprocess.run([binary, "--validate"], cwd=dest, capture_output=True, timeout=10)
            if proc.returncode or proc.stdout.strip() != f"Espresso input={inputs} output={outputs}".encode():
                raise RuntimeError((name, proc.returncode, proc.stdout, proc.stderr))
            print(name, "accepted")

        for depth in (1, 3, 4, 16):
            validate(str(depth), make_chain, 64, (96, 48, 64)[(depth - 1) % 3], depth, depth == 4)
        for kernel, project in ((1, False), (3, False), (3, True)):
            validate(f"conv{kernel}-{project}", make_conv, 8, 12 if project else 16, kernel, project)
        validate("point-down", make_conv, 8, 16, 1, False, False, 9, 1, 16, False, 2)
        validate("group2", make_conv, 8, 12, 3, True, False, 9, 2)
        validate("depth", make_conv, 8, 12, 3, True, False, 9, 8, 8)
        validate("depth2", make_conv, 8, 12, 3, True, False, 9, 8)
        validate("group1x1", make_conv, 8, 16, 1, False, False, 9, 4)
        for mode in ("none", "max", "avg", "same", "down"):
            validate(mode, make_cnn, 4, 12, mode)
        validate("soft", make_head, 4, 10, 8, 8, True)
        validate("head", make_head, 4, 10)
        validate("headodd", make_head, 4, 10, 5, 7)
        validate("head-max", make_head, 4, 10, 5, 7, False, True)
        validate("residual", make_residual, 4, 8)
        validate("eproject", make_residual, 4, 16, False, True, True)
        validate("espatial", make_residual, 4, 16, False, False, False, True)
        model = Path(tmp) / source.name
        model.mkdir()
        for case in ("truncated", "duplicate", "nonfinite", "activation", "edge", "null", "shape",
                     "count", "alias", "bias", "relu", "mode", "activation-shape", "oversized",
                     "soft-axis", "soft-edge", "soft-shape", "soft-alias", "soft-extra",
                     "head-width", "head-pool-kind", "head-area", "head-k", "head-bias", "head-mode",
                     "down-padding", "down-mode", "down-stride", "down-shape",
                     "group-zero", "group-ragged", "group-compact", "conv-stride", "conv-group", "conv-shape", "conv-padding", "conv-edge",
                     "conv-kernel", "conv-reuse", "conv-null", "pool-size", "pool-mode",
                     "pool-shape", "pool-padding", "pool-stride", "pool-edge", "skip-forward",
                     "skip-missing", "skip-broadcast", "skip-scale", "skip-kind", "skip-duplicate",
                     "branch-orphan", "branch-forward", "branch-mode", "branch-activation",
                     "branch-shape", "branch-double"):
            if case.startswith("branch-"):
                source = Path(tmp) / "eproject" / model.name
            elif case.startswith("soft-"):
                source = Path(tmp) / "soft" / model.name
            elif case.startswith("head-"):
                source = Path(tmp) / "headodd" / model.name
            elif case.startswith("down-"):
                source = Path(tmp) / "down" / model.name
            elif case.startswith("skip-"):
                source = Path(tmp) / "residual" / model.name
            elif case.startswith("pool-"):
                source = Path(tmp) / "max" / model.name
            elif case.startswith("group-"):
                source = Path(tmp) / "depth" / model.name
            elif case.startswith("conv-"):
                source = Path(tmp) / "conv3-True" / model.name
            elif case in ("mode", "activation-shape"):
                source = Path(tmp) / "3" / model.name
            else:
                source = directory / model.name
            net = json.loads((source / "model.espresso.net").read_text())
            shape = json.loads((source / "model.espresso.shape").read_text())
            weights = bytearray((source / "model.espresso.weights").read_bytes())
            if case == "branch-orphan":
                net["layers"][2]["bottom"] = "skip"
            elif case == "branch-forward":
                net["layers"][1]["bottom"] = "projection"
            elif case == "branch-mode":
                net["layers"][-1]["mode"] = 1
            elif case == "branch-activation":
                net["layers"][-1]["bottom"] = "linear1"
            elif case == "branch-shape":
                shape["layer_shapes"]["result"]["k"] = 8
            elif case == "branch-double":
                net["layers"][-2]["fused_relu"] = 1
            elif case == "soft-axis":
                net["layers"][-1]["C"] = 3
            elif case == "soft-edge":
                net["layers"][-1]["bottom"] = "result"
            elif case == "soft-shape":
                shape["layer_shapes"]["result"]["k"] = 5
            elif case == "soft-alias":
                net["layers"][-1]["top"] = "logits"
            elif case == "soft-extra":
                net["layers"][-1]["temperature"] = 2
            elif case == "head-width":
                net["layers"][1]["size_x"] = 5
            elif case == "head-pool-kind":
                net["layers"][1]["avg_or_max"] = 2
            elif case == "head-area":
                shape["layer_shapes"]["pooled"]["w"] = 2
            elif case == "head-k":
                net["layers"][2]["nB"] = 15
            elif case == "head-bias":
                del net["layers"][2]["blob_biases"]
            elif case == "head-mode":
                net["layers"][2]["has_tanh"] = 1
            elif case == "down-padding":
                net["layers"][0]["pad_r"] = 1
            elif case == "down-mode":
                net["layers"][0]["pad_mode"] = 3
            elif case == "down-stride":
                net["layers"][0]["stride_y"] = 1
            elif case == "down-shape":
                shape["layer_shapes"]["active"]["h"] += 1
            elif case == "skip-forward":
                net["layers"][-1]["bottom"] = "linear1,result"
            elif case == "skip-missing":
                net["layers"][-1]["bottom"] = "linear1,missing"
            elif case == "skip-broadcast":
                net["layers"][-1]["bottom"] = "linear1,image"
            elif case == "skip-scale":
                net["layers"][-1]["alpha"] = 2
            elif case == "skip-kind":
                net["layers"][-1]["operation"] = 1
            elif case == "skip-duplicate":
                net["layers"][-1]["bottom"] = "linear1,linear1"
            elif case == "pool-size":
                net["layers"][1]["size_x"] = 3
            elif case == "pool-mode":
                net["layers"][1]["avg_or_max"] = 2
            elif case == "pool-shape":
                shape["layer_shapes"]["reduced"]["w"] += 1
            elif case == "pool-padding":
                net["layers"][1]["pad_t"] = 1
            elif case == "pool-stride":
                net["layers"][1]["stride_y"] = 1
            elif case == "pool-edge":
                net["layers"][1]["bottom"] = "image"
            elif case == "conv-stride":
                net["layers"][0]["stride_x"] = 2
            elif case.startswith("group-"):
                net["layers"][0]["n_groups"] = {"group-zero": 0, "group-ragged": 3, "group-compact": 4}[case]
            elif case == "conv-group":
                net["layers"][0]["n_groups"] = 2
            elif case == "conv-shape":
                shape["layer_shapes"]["response"]["h"] += 1
            elif case == "conv-padding":
                net["layers"][0]["pad_l"] = 1
            elif case == "conv-edge":
                net["layers"][1]["bottom"] = "image"
            elif case == "conv-kernel":
                net["layers"][0]["Ny"] = 1
            elif case == "conv-reuse":
                net["layers"][1]["blob_weights_f16"] = net["layers"][0]["blob_weights_f16"]
            elif case == "conv-null":
                net["layers"][1] = None
            elif case == "truncated":
                weights.pop()
            elif case == "duplicate":
                weights[24:32] = weights[8:16]
            elif case == "nonfinite":
                weights[-2:] = b"\x00\x7c"
            elif case == "activation":
                net["layers"][0]["has_tanh"] = 1
            elif case == "mode":
                net["layers"][-1]["mode"] = 1
            elif case == "activation-shape":
                shape["layer_shapes"]["result"]["k"] = 65
            elif case == "count":
                weights[:8] = bytes([255]) * 8
            elif case == "alias":
                net["layers"][1]["blob_weights_f16"] = net["layers"][0]["blob_weights_f16"]
            elif case == "bias":
                net["layers"][0]["has_biases"] = 0
            elif case == "relu":
                net["layers"][0]["has_relu"] = 2
            elif case == "oversized":
                net["layers"] *= 17
            elif case == "edge":
                net["layers"][1]["bottom"] = "pixels"
            elif case == "null":
                net["layers"][1]["bottom"] = None
            else:
                shape["layer_shapes"]["pixels"]["w"] = 2
            (model / "model.espresso.net").write_text(json.dumps(net))
            (model / "model.espresso.shape").write_text(json.dumps(shape))
            (model / "model.espresso.weights").write_bytes(weights)
            proc = subprocess.run([binary, "--validate"], cwd=tmp, capture_output=True, timeout=10)
            if proc.returncode != 1 or b"org.muyu.Espresso" not in proc.stderr:
                raise RuntimeError((case, proc.returncode, proc.stderr))
            print(case, "rejected")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
