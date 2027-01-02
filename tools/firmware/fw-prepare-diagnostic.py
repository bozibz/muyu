#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Export verified source objects into a fresh Xiaomi Pad 7 Pro (muyu) firmware build directory."""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]


def board_memory(config, layout=None):
    """Render the hardware DTS and return the matching UEFI physical window."""
    template = (ROOT / "boards/muyu/muyu.dts").read_text()
    marker = "/* XNU_RAM_REG */"
    node = re.search(r'\bmemory@([\da-fA-F]+)\s*\{[^}]*?' + re.escape(marker), template)
    if node is None or template.count(marker) != 1:
        raise ValueError("Expected one XNU_RAM_REG marker in the board memory node")
    if layout is None:
        raise ValueError('Supply the target memory map from tools/muyu-memory.py')
    base = layout['main'][0][0]
    size = layout['main'][-1][1] - base
    cells = ' '.join(f'{a >> 32:#x} {a & 0xffffffff:#x} {(b-a)>>32:#x} {(b-a)&0xffffffff:#x}' for a, b in layout['banks'])
    return base, size, template.replace('memory@' + node[1], f'memory@{layout["banks"][0][0]:x}').replace(marker, f'reg = <{cells}>;')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("uefi", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--unixnu", type=Path, help="UniXNU repository checkout for package/UniXNUPkg")
    parser.add_argument("--ext4", type=Path, help="edk2-platforms checkout for Features/Ext4Pkg/Ext4Dxe")
    args = parser.parse_args()
    pins = tomllib.loads((ROOT / "pins/firmware.lock.toml").read_text())
    args.output.mkdir(parents=True, exist_ok=False)
    for tree in pins["tree"]:
        path = tree["path"]
        destination = args.output / path
        destination.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryFile(dir=args.output) as archive:
            subprocess.run(["git", "-C", args.uefi / path, "archive", "--format=tar", tree["commit"]],
                           stdout=archive, check=True)
            archive.seek(0)
            with tarfile.open(fileobj=archive, mode="r:") as tar:
                tar.extractall(destination, filter="data")
    # Platforms/Xiaomi/muyuPkg and Silicon/Qualcomm/PalawanPkg already live in the pinned uefi-sheng commit.
    for path in sorted((args.output / "Resources/MuPatches").glob("*.patch")):
        subprocess.run(["patch", "--batch", "--forward", "--binary", "-s", "-p1"],
                       cwd=args.output / "Mu_Basecore", input=path.read_bytes(), check=True)
    if args.unixnu:
        with tempfile.TemporaryFile(dir=args.output) as archive:
            subprocess.run(["git", "-C", args.unixnu, "archive", "--format=tar", pins["unixnu"]["commit"],
                            "package/UniXNUPkg"], stdout=archive, check=True)
            archive.seek(0)
            with tarfile.open(fileobj=archive, mode="r:") as tar:
                tar.extractall(args.output, filter="data")
        bm_patch = (ROOT / "firmware/boot-manager/unixnu-boot-manager.patch").read_bytes()
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-s", "-p1"],
                       cwd=args.output, input=bm_patch, check=True)
    if args.ext4:
        ext4 = pins["ext4"]
        with tempfile.TemporaryFile(dir=args.output) as archive:
            subprocess.run(["git", "-C", args.ext4, "archive", "--format=tar", ext4["commit"],
                            ext4["directory"]], stdout=archive, check=True)
            archive.seek(0)
            with tarfile.open(fileobj=archive, mode="r:") as tar:
                tar.extractall(args.output, filter="data")
        staged_dir = args.output / ext4["directory"]
        actual = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                  for p in sorted(staged_dir.iterdir()) if p.is_file()}
        if actual != ext4["sha256"]:
            sys.exit(f'Staged {ext4["directory"]} files do not match pins/firmware.lock.toml')
    subprocess.run([sys.executable, ROOT / "tools/firmware/fw-stage-profile.py", args.output, ROOT / "firmware/diagnostic"],
                   check=True)


if __name__ == "__main__":
    main()
