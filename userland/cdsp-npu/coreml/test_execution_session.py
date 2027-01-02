# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the session checker with simulated services, never a device."""
import csv
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def stub(path, body):
    path.write_text("#!/bin/bash\nset -eu\n" + body + "\n")
    path.chmod(0o700)


def harness(root):
    # No service command, benchmark or tablet probe can resolve outside tmp.
    bin_dir = root / "bin"
    bin_dir.mkdir()
    for exe in ("awk", "cat", "cmp", "dirname", "mktemp", "grep", "rm", "sed", "wc", "bash"):
        (bin_dir/exe).symlink_to(shutil.which(exe))
    stub(bin_dir/"pgrep", "exit 1")
    stub(bin_dir/"sleep", "exit 0")
    stub(bin_dir/"stat", "echo console")
    stub(bin_dir/"id", "echo 501")
    stub(bin_dir/"shasum", '''case "$3" in
        */model.mil) echo 8e5c894594aa7b6b9cf54dc8575302c08e6591c2c4e0b1eafd9412b812b66741 ;;
        */weight.bin) echo dfbb7e9e71120f6625ad3e4dbc58b30a97c6bd676b83b96707fec27f7ad69063 ;;
        *) exit 1 ;;
    esac''')
    stub(bin_dir/"launchctl", '[[ $1 == print ]] || exit 90\necho "program = $D/ane/muyu-ane-model-worker"\necho "pid = 101"')
    stub(root/"muyu-npu-probe", '''echo "boot_state : ready (4)"
echo "active : buffers=0 invokes=0 mapped_bytes=0"
cat "$D/current"''')
    respond = '''cat "$D/new" > "$D/ane/execution.stats"
cat "$D/new.caps" > "$D/current"
cat "$D/client"
exit "$CLIENT_RC"'''
    for exe in (bin_dir/"caffeinate", root/"check-session-plan.sh", root/"check-vision.sh"):
        stub(exe, respond)
    (root/"ane").mkdir()
    (root/"exact").mkdir()
    (root/"test-model").mkdir()
    shutil.copyfile(HERE/"check-execution.awk", root/"check-execution.awk")
    shutil.copyfile(HERE/"check-cooperation.awk", root/"check-cooperation.awk")
    script = (HERE/"check-execution.sh").read_text().replace("base=/private/var/db/muyu-npu", "base=$D")
    script = script.replace("/Applications/UniXNU Bench.app/Contents/Resources/NeuralMLP.mlmodelc", "$D/test-model")
    (root/"check.sh").write_text(script)
    return {"PATH": str(bin_dir), "D": str(root), "TMPDIR": str(root)}


def run(root, env, name, mode, stages, scores, failure=""):
    count = len(stages)
    products = sum(t[1] for t in stages)
    rpcs = sum(t[2] for t in stages)
    custom = 1 if name == "bigmid" else 3
    (root/"exact"/name).mkdir(exist_ok=True)
    (root/"client").write_text(
        f"profile splits={custom} joins={custom} stage_ms=0.9 peak_rss_bytes=1234 padded=0\n"
        f"scores={scores}/{scores} max_delta={int(failure=='numeric')} ANE_preferred={count}/{count}\n")
    dense = mode in ("mlp-route", "mlp-native", "mlp-native-step", "mlp-native-compact",
                     "mlp-stock", "mlp-direct", "dense3")
    if dense:
        (root/("neural" if mode.startswith("mlp") else "")/name).mkdir(parents=True, exist_ok=True)
        pref = "5/10" if mode=="mlp-stock" or name.startswith("n64") else "3/3"
        line = f"scores=8192/8192 max_delta=0 ANE_preferred={pref}"
        if mode == "mlp-stock":
            fused = failure in ("relu-unassigned","relu-cpu","short-plan")
            unassigned = 2 if fused and failure!="relu-cpu" else 0
            line = (f"linear_ane=3/3 relu_ane={0 if fused else 2}/2 relu_unassigned={unassigned}\n" +
                    (line.replace("5/10","3/10") if fused else line))
            if failure=="short-plan": line = line.replace("linear_ane=3/3","linear_ane=2/3")
        if mode == "mlp-direct":
            line = ("halfwords=8192 unequal_layer=0 unequal_step=6930 references_differ=6930\n"
                    "scores=8192/8192 max_delta=0 direct=1")
            if failure=="step-only": line = line.replace("layer=0 unequal_step=6930","layer=6930 unequal_step=0")
            if failure=="mixed": line = line.replace("step=6930","step=6929")
        if mode in ("mlp-native","mlp-native-step","mlp-native-compact"):
            line = "scores=8192/8192 max_delta=0 native=1"
        if mode == "mlp-route":
            path = failure if failure in ("split", "reference") else "dense"
            line = ("sample=0 mode=all original=0/5 dense=3/3 split=0/0 attempted=2 failed=0 mismatched=0 "
                    f"unequal=0,0,0 selected={path} exact=1 verify_ms=0.1 memory=0/5 memory_wrong=0")
            if failure.startswith("memory"):
                line = line.replace("dense=3/3","dense=0/0").replace("selected=dense","selected=memory")
                line = line.replace("attempted=2","attempted=8").replace("memory=0/5","memory=3/5")
                if failure=="memory-bad": line = line.replace("memory_wrong=0","memory_wrong=1")
                if failure=="memory-plan": line = line.replace("memory=3/5","memory=2/5")
                if failure=="memory-mix": line = line.replace("exact=1","exact=0")+"\ntrace exact=1 ok"
                if failure=="memory-repeat": line += "\n"+line
            if failure=="source":
                line = line.replace("dense=3/3","dense=0/0").replace("selected=dense","selected=source")
                line = line.replace("attempted=2","attempted=1").replace("memory=0/5","memory=0/0")
                line = line.replace("original=0/5","original=3/5")
        (root/"client").write_text(line+"\n")
    (root/"ane/execution.stats").write_text("v1 101 0000000000000123 1 0 0 0 0 0 0 0 0 0 0 0\n")
    header = f"v1 101 0000000000000123 2 {count} {count} {products} {rpcs} {count} 0 0 0 0 {count} 0\n"
    for i, (kind, dots, banks) in enumerate(stages):
        if failure=="ordinary":
            kind = "graph"
        status = "e00002c0" if failure == "late" else "00000000"
        header += f"r {i+1} {2*i+2} {kind} 0 {i%3} 2 {dots} {dots} {dots} {banks} {status} {2*i+1}\n"
    (root/"new").write_text(header)

    def caps(n, rpc):
        ok = rpc+12*n
        maps = (3 if dense and failure!="wrong-map-count" else 5)*n
        return (f"stats : boot=1/1 faults=0 invokes={ok+n} (ok={ok} err={n}) "
                f"mmap={maps} munmap={maps-int(n>0 and failure=='map')}\n")

    (root/"current").write_text(caps(0, 0))
    (root/"new.caps").write_text(caps(count, rpcs+int(failure == "extra")))
    trial = subprocess.run(["bash", root/"check.sh", mode, name], env={**env, "CLIENT_RC": "8" if failure == "client" else "0"},
                           text=True, capture_output=True)
    expected = {"": 0, "late": 18, "map": 10, "extra": 11, "numeric": 5, "client": 8,
                "split": 9, "reference": 9, "ordinary": 18, "wrong-map-count": 12,
                "memory": 0, "source": 0, "memory-bad": 9, "memory-plan": 9, "memory-mix": 5,
                "memory-repeat": 18, "relu-unassigned": 0, "relu-cpu": 5, "short-plan": 5,
                "step-only": 5, "mixed": 5}[failure]
    if trial.returncode != expected:
        raise AssertionError((mode, name, failure, trial.returncode, trial.stdout, trial.stderr))


def main(table):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        env = harness(root)
        inputs = {}
        with table.open() as source:
            for row in csv.DictReader(source):
                if row["input"] != "fixture":
                    continue
                x = inputs.setdefault(row["model"], {"original": [], "exact": []})
                key = "original" if row["stage"] == "MIL" else "exact"
                if key == "original":
                    x["scores"] = int(row["elements"])
                x[key].append(("graph", int(row["products"]), int(row["mapped_rpcs"])))
        if len(inputs) != 6:
            raise ValueError("expected the six offline controls")
        for name, cases in inputs.items():
            run(root, env, name, "original", cases["original"], cases["scores"])
            run(root, env, name, "exact", cases["exact"], cases["scores"])
        for failure in ("late", "map", "extra", "numeric", "client"):
            run(root, env, name, "exact", cases["exact"], cases["scores"], failure)
        for name in ("ep16","ep32","n64x256x128x3"):
            run(root, env, name, "dense3", [("dense3",192,1)], 8192)
        for key, count in [("t937",192),("t938",192),("t939",192),("c937",520),("c938",528),("c939",512)]:
            for mode in ("mlp-native","mlp-stock","mlp-direct","mlp-route"):
                run(root, env, key, mode, [("dense3",count,1)], 8192)
            run(root, env, key, "mlp-native-step", [("ordered",3200 if key.startswith("t") else 5120,1)], 8192)
            run(root, env, key, "mlp-native-compact", [("compact",48,1)], 8192)
        run(root, env, "t937", "mlp-native-compact", [("compact",48,1)], 8192, "ordinary")
        run(root, env, "t937", "mlp-native-step", [("ordered",3200,1)], 8192, "ordinary")
        for control in ("relu-unassigned","relu-cpu","short-plan"):
            run(root, env, "t937", "mlp-stock", [("dense3",192,1)], 8192, control)
        for control in ("step-only","mixed"):
            run(root, env, "t937", "mlp-direct", [("dense3",192,1)], 8192, control)
        for failure in ("split","reference","ordinary","wrong-map-count","late","extra","client",
                        "source","memory","memory-bad","memory-plan","memory-mix","memory-repeat"):
            run(root, env, "t937", "mlp-route", [("dense3",192,1)], 8192, failure)
        for language in ("zh-Hans", "en-US", "ja-JP"):
            stages = [("image", 12, 1), ("orientation", 22, 2), ("latin" if language == "en-US" else "cj", 32, 2)]
            run(root, env, language, "vision", stages, 0)
    print("Isolated sessions passed for six originals, six pipelines, three Vision paths, 42 fused runs and 22 negative controls")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
