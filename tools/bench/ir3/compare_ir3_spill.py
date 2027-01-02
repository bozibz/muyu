# SPDX-License-Identifier: MIT
"""Compare dense and sparse next-use analysis in a macOS TurnipMetal build."""
import argparse
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PATCH = HERE / "fixtures/0036-ir3-spill-sparse-next-use-distance.patch"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--blocks", type=int, default=1024, metavar="N",
                        help="extra blocks (1..6000). The dense case at 5700 needs about 2.2 GiB")
    args = parser.parse_args()
    if not 1 <= args.blocks <= 6000:
        parser.error("--blocks must be in [1, 6000]")
    build = args.build_dir.resolve()
    series = build / "mesa.series"
    if series.exists() and PATCH.read_bytes() not in series.read_bytes():
        parser.error("This historical comparison requires a Mesa build with the original 0036 spill patch.")
    backend = build / "metal-backend"
    db = json.loads((backend / "build-host-compiler/compile_commands.json").read_text())
    entry = next(row for row in db if row["file"].endswith("/ir3_spill.c"))
    flags = shlex.split(entry["command"])
    flags = flags[:flags.index("-MD")]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "ir3_spill.c"
        shutil.copyfile(Path(entry["directory"]) / entry["file"], source)
        outputs = {}
        for mode in ("sparse", "dense"):
            if mode == "dense":
                subprocess.run(["patch", "--batch", "-R", "--fuzz=0", str(source), "-i", str(PATCH)],
                               cwd=root, check=True)
            obj = root / "test.o"
            exe = root / mode
            subprocess.run([flags[0], "-I", tmp, *flags[1:], "-D" + mode.upper(),
                            "-c", str(HERE / "ir3_spill_compare.c"), "-o", str(obj)],
                           cwd=entry["directory"], check=True)
            subprocess.run(["clang++", "-Wl,-dead_strip", str(obj),
                            str(backend / "host-compiler/libturnip.a"), "-o", str(exe)], check=True)
            for n in (0, 4, args.blocks):
                result = subprocess.run([str(exe), str(n)], capture_output=True, check=True)
                print(mode, result.stderr.decode().strip())
                if mode == "sparse":
                    outputs[n] = result.stdout
                elif not result.stdout or outputs[n] != result.stdout:
                    raise SystemExit(f"next-use mismatch for {n} extra blocks")
    print("PASS: live-in, live-out and instruction distances match")


if __name__ == "__main__":
    main()
