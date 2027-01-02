#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build temporary Android v2 image with a register-only watchdog entry."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "boot/diagnostic"


def run(*args, **kw):
    return subprocess.run(args, check=True, **kw)


def shim(work, fd_size, config, args, *, main=None, appended_bytes=0):
    # Keep SMC32 operands within MOVZ's unsigned 16-bit immediate range.
    operations = {"bark": (8, args.bark, 65535), "bite": (8, 65535, args.bite),
                  "both": (8, args.bark, args.bite), "control": (5, 3, 0), "ping": (7, 0, 0),
                  "disable": (5, 2, 0)}
    if args.sequence == "none":
        (work / "sequence.inc").write_text("")
    else:
        sequence = args.sequence.split(",")
        if not (all(op in operations for op in sequence) and "control" in sequence and
                ("both" in sequence or {"bark", "bite"}.issubset(sequence))):
            raise ValueError("Incomplete watchdog sequence")
        (work / "sequence.inc").write_text("".join("watchdog %s, %s, %s\n" % operations[op] for op in sequence))
    flags = ["--target=aarch64-none-elf", "-O2", "-march=armv8-a+crypto", "-mstrict-align",
             "-ffreestanding", "-fno-stack-protector", "-fpie", "-fvisibility=hidden",
             "-I", ROOT / "firmware/diagnostic", "-I", work,
             f"-DFD_BASE={config['base']}", f"-DFD_BYTES={fd_size}",
             f"-DCONSOLE_BASE={args.ramoops_base + config['console_offset']}", f"-DCONSOLE_SIZE={config['console_size']}"]
    objects = []
    for name in ["entry.S", "diagnostic.c"]:
        obj = work / (name + ".o")
        run("clang", *flags, "-mgeneral-regs-only",
            "-c", main if main and name == "diagnostic.c" else SOURCE / name, "-o", obj)
        objects.append(obj)
    image_bytes = f"payload+{fd_size + appended_bytes}"
    elf = work / "shim.elf"
    run("ld.lld", "--no-undefined", "-T", SOURCE / "layout.ld", "--defsym", "IMAGE_BYTES=" + image_bytes,
        *objects, "-o", elf)
    listing = subprocess.check_output(["llvm-nm", "-n", elf], text=True)
    symbols = {line.split()[2]: int(line.split()[0], 16) for line in listing.splitlines() if len(line.split()) == 3}
    raw = work / "shim.bin"
    run("llvm-objcopy", "-O", "binary", elf, raw)
    prefix = bytearray(raw.read_bytes())
    if len(prefix) > symbols["payload"] or prefix[56:60] != b"ARM\x64":
        raise ValueError("Invalid arm64 shim layout")
    prefix.extend(bytes(symbols["payload"] - len(prefix)))
    return prefix


# Default Android v2 DTB load offset relative to DDR base 0x80000000.
# 0x1f00000 lands at 0x81F00000 inside the unmapped 128 KiB adsp_mhi_region gap
# (0x81F00000..0x81F20000) in MemoryMapLib.c, causing an EL1 translation fault when
# DarwinLoader parses mHandoff->fdt. 0x2000000 lands at 0x82000000 inside mapped
# ABL_Boot1 (0x81F20000..0x824A0000, 4.625 MiB contiguous BsData, 2 MiB-aligned,
# zero overlap with reserved-memory on both 8 GB and 12 GB muyu SKUs).
V2_DTB_ADDR = 0x2000000


def write_v2(path, prefix, payload, dtb, dtb_addr=V2_DTB_ADDR):
    length = len(prefix) + len(payload)
    header = bytearray(4096)
    version = (15 << 25) | ((2026 - 2000) << 4) | 7
    struct.pack_into("<8s10I", header, 0, b"ANDROID!", length, 0x8000, 0, 0,
                     0, 0, 0x100, 4096, 2, version)
    digest = hashlib.sha1(prefix)
    digest.update(payload)
    digest.update(struct.pack("<4I", length, 0, 0, 0))  # kernel, ramdisk, second, recovery DTBO
    digest.update(dtb)
    digest.update(struct.pack("<I", len(dtb)))
    header[576:596] = digest.digest()
    struct.pack_into("<IIQ", header, 1644, 1660, len(dtb), dtb_addr)
    with path.open("xb") as f:
        for block in [header, prefix, payload, bytes(-length % 4096), dtb, bytes(-len(dtb) % 4096)]:
            f.write(block)


def main():
    pins = tomllib.loads((ROOT / "pins/firmware.lock.toml").read_text())
    board = pins["muyu"]
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("fd", "dtb", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    integer = lambda s: int(s, 0)
    parser.add_argument("--ramoops-base", type=integer, default=board["ramoops_base"])
    parser.add_argument("--sequence", default="bark,bite,control,ping")
    parser.add_argument("--bark", type=int, default=20000)
    parser.add_argument("--bite", type=int, default=23000)
    args = parser.parse_args()
    dtb, fd = args.dtb.read_bytes(), args.fd.read_bytes()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
        prefix = shim(Path(tmp), len(fd), board, args)
        path = Path(tmp) / "diagnostic.img"
        write_v2(path, prefix, fd, dtb)
        path.replace(args.output)


if __name__ == "__main__":
    main()
