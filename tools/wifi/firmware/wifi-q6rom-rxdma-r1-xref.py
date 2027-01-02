#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-offline verification for §64: Candidate R1 zero-reboot Q6 ROM gap capture,
HAL_SRNG vtable tail (+0xa8..+0xdc), tp_addr allocator (0x01e43ff0), line#845 helper
(0x01c4be38), and Boot 81b 0x1d011 WMI_DIAG header cross-reference.

Supports `--selftest`, `--check`, `--dump-dir`, and `--out` (refuses paths
inside the git repository with exit code 2). Zero adb, zero flashing.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parents[3]
DEFAULT_DUMP = ROOT.parent / "muyu-private-dump"
R1_SUBDIR = "android-q6rom-rxdma-r1-20261214"
AMSS_REL = "os4040/firmware/kiwi/amss20.bin"
LLVM_OBJDUMP = pathlib.Path("/opt/homebrew/opt/llvm/bin/llvm-objdump")

EXPECTED_R1_SHA256 = {
    "probe_hi.bin": "4ddb9308348bdf66440523a3d2a430d424e14eb3a43ec7ba73cf838ad0998dec",
    "probe_hi_end.bin": "4ddb9308348bdf66440523a3d2a430d424e14eb3a43ec7ba73cf838ad0998dec",
    "w_1c1fb00.bin": "13b5e1a3aa2274525ee4a786808dabee3ce6349015e8c8bafb100e20c7dafd5f",
    "w_1c21200.bin": "6cfdd4a3c371d9997ebdd8807dcba4478cbaa8604b54444ba12c8ee0f763b9f0",
    "w_1c23000.bin": "71d7da114f6b59d0b2ca93141b069014437a0db85f3d75fe2d70aa6ded703501",
    "w_1c24000.bin": "89e3183dd287133a6dc3eeb248bcefab9aa8146dc384f5a90a399d0f48773c78",
    "w_1c4b000.bin": "1a4d275a23cf83c84acd8c6ac3ed931d04df4b73fcb5b7d56a6b40b42df5f660",
    "w_1c92c00.bin": "90ea297c368e11dcddb4514ba1bd3a7470fa6abf4113cd85f00665ecd681954a",
    "w_1e43c00.bin": "e20da8d59a3064e51b67a8ccaa91deb7777c339848f20e5b28260fd928c5a38b",
    "w_1e56000.bin": "c187d67e68f1033fa623ca9bff99be73d90f0ee8012778c54dbaea92b240a0c2",
    "w_1e57000.bin": "00a726e21810e8d3d628c6a3c8b7a39b93782703e2a58a34f94e51687e66f00d",
    "w_1f20800.bin": "cd2eda3542c25c1d67f70bcb3a68c8a7cb2b4dca11f1926ca1f1b7fc08c2e411",
}

EXPECTED_VTABLE_TAIL = {
    0xA8: 0x01F209B0,
    0xAC: 0x01F209DC,
    0xB0: 0x01C92E14,
    0xB4: 0x01F20A3C,
    0xB8: 0x01C92E60,
    0xBC: 0x01F20BBC,
    0xC0: 0x01F20C50,
    0xC4: 0x01F20C74,
    0xC8: 0x01F20C98,
    0xCC: 0x01F20CB0,
    0xD0: 0x01F20CE8,
    0xD4: 0x01F20F74,
    0xD8: 0x01F20FA0,
    0xDC: 0x01F20FCC,
}


def is_inside_repo(path: pathlib.Path, repo_root: pathlib.Path = ROOT) -> bool:
    """Return True if path resolves inside repo_root."""
    try:
        path.resolve().relative_to(repo_root.resolve())
        return True
    except ValueError:
        return False


def make_elf32(code: bytes, vaddr: int) -> bytes:
    """Wrap raw Hexagon machine code in a minimal ELF32 executable image."""
    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
        2,
        164,
        1,
        vaddr,
        52,
        0,
        0x67,
        52,
        32,
        1,
        0,
        0,
        0,
    )
    phdr = struct.pack("<8I", 1, 84, vaddr, vaddr, len(code), len(code), 5, 4)
    return ehdr + phdr + code


def disasm_window(code: bytes, vaddr: int) -> str:
    """Disassemble a raw Hexagon binary window via llvm-objdump."""
    with tempfile.NamedTemporaryFile(suffix=".elf") as tf:
        tf.write(make_elf32(code, vaddr))
        tf.flush()
        return subprocess.check_output(
            [str(LLVM_OBJDUMP), "-d", "--mcpu=hexagonv68", tf.name], text=True
        )


def read_amss_va(fw: bytes, va: int, size: int) -> bytes:
    """Read `size` bytes at ELF virtual address `va` from amss20.bin."""
    (e_phoff,) = struct.unpack_from("<I", fw, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", fw, 42)
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, _, p_filesz, _, _, _ = struct.unpack_from(
            "<8I", fw, e_phoff + i * e_phentsize
        )
        if p_type == 1 and p_vaddr <= va and va + size <= p_vaddr + p_filesz:
            start = p_off + (va - p_vaddr)
            return fw[start : start + size]
    raise KeyError(f"VA {va:#x}+{size:#x} not mapped in ELF")


def audit(dump_dir: pathlib.Path) -> dict[str, Any]:
    """Run all offline R1 ROM, amss20 vtable, and Boot 81b diag checks."""
    r1_dir = dump_dir / R1_SUBDIR
    if not r1_dir.is_dir():
        raise FileNotFoundError(f"Missing R1 capture dir: {r1_dir}")

    # 1. Verify capture integrity & hashes
    actual_hashes: dict[str, str] = {}
    total_bytes = 0
    for name, exp_sha in EXPECTED_R1_SHA256.items():
        blob = (r1_dir / name).read_bytes()
        got_sha = hashlib.sha256(blob).hexdigest()
        if got_sha != exp_sha:
            raise AssertionError(f"{name}: sha {got_sha} != {exp_sha}")
        actual_hashes[name] = got_sha
        total_bytes += len(blob)

    assert total_bytes == 30336, f"unexpected total bytes {total_bytes}"
    manifest = json.loads((r1_dir / "manifest.json").read_text())
    assert len(manifest) == 12
    assert all(e["rc"] == 0 and not e["hard_alerts"] and not e["soft_alerts"] and e["wifi_ok"] for e in manifest)
    assert actual_hashes["probe_hi.bin"] == actual_hashes["probe_hi_end.bin"]
    props_post = (r1_dir / "props-post.txt").read_text()
    assert "boot_completed=1" in props_post and "slot=_a" in props_post and "wifi_ok=True" in props_post

    # 2. Verify amss20 HAL_SRNG vtable tail + Boot 81b 0x1d011 header words
    amss = (dump_dir / AMSS_REL).read_bytes()
    vt_tail = read_amss_va(amss, 0x0141D0A8, 0x38)
    for idx, (off, exp_va) in enumerate(EXPECTED_VTABLE_TAIL.items()):
        (got_va,) = struct.unpack_from("<I", vt_tail, idx * 4)
        assert got_va == exp_va, f"vt[+0x{off:02x}] = {got_va:#x} != {exp_va:#x}"

    diag_hdr = read_amss_va(amss, 0x01405090, 16)
    w_hdr = struct.unpack("<4I", diag_hdr)
    assert w_hdr == (1, 0x000000E3, 0x10018568, 0x000132A6), f"unexpected diag hdr {w_hdr}"

    # 3. Disassemble R1 windows & check key patterns
    dis_texts: dict[str, str] = {}
    adv_tp_callers = 0
    for p in sorted(r1_dir.glob("w_*.bin")):
        base = int(p.stem[2:], 16)
        txt = disasm_window(p.read_bytes(), base)
        dis_texts[p.name] = txt
        adv_tp_callers += len(re.findall(r"\b(?:call|jump)\s+0x1e5582c\b", txt))
    assert adv_tp_callers == 0, f"unexpected hal_srng_advance_tp callers: {adv_tp_callers}"

    txt_1f2 = dis_texts["w_1f20800.bin"]
    for reg in ("e0b42058", "e0b42060", "e0b4205c", "e0b4206c", "e0b42074", "e0b420a0", "e0b42640"):
        assert reg in txt_1f2, f"missing {reg} in w_1f20800"
    assert "memw(##0x1532780)" in dis_texts["w_1c92c00.bin"]
    assert "e0906000" in dis_texts["w_1c92c00.bin"] and "e0909000" in dis_texts["w_1c92c00.bin"]

    txt_e43 = dis_texts["w_1e43c00.bin"]
    assert "memw(##0x141d878)" in txt_e43 and "r0 += mpyi(r2,r1)" in txt_e43

    txt_c4b = dis_texts["w_1c4b000.bin"]
    assert "call 0x1e5504c" in txt_c4b and "call 0x1e550f4" in txt_c4b and "memuh(r18+##0xcb4)" in txt_c4b

    txt_c23 = dis_texts["w_1c23000.bin"]
    txt_c24 = dis_texts["w_1c24000.bin"]
    assert "immext(#0xe094afc0)" in txt_c23
    assert "jump 0x1e557a8" in txt_c24

    assert "memw(##0xe090f008)" in dis_texts["w_1e56000.bin"]
    assert "immext(#0xe0954140)" in dis_texts["w_1e56000.bin"]

    return {
        "generated_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "r1_reads": len(manifest),
        "r1_bytes": total_bytes,
        "vtable_tail_slots": len(EXPECTED_VTABLE_TAIL),
        "adv_tp_callers": adv_tp_callers,
        "diag_hdr_words": [f"0x{w:08x}" for w in w_hdr],
        "pmm_regs_verified": ["0xe0b42058", "0xe0b4205c", "0xe0b42060", "0xe0b4206c", "0xe0b42074", "0xe0b420a0"],
        "sha256_verified": actual_hashes,
    }


def selftest() -> None:
    """Verify helper invariants without external device access."""
    assert is_inside_repo(ROOT / "docs/_illegal.json")
    assert not is_inside_repo(pathlib.Path("/tmp/q6rom-r1.json"))
    elf = make_elf32(b"\x00\x40\x9f\x52", 0x01F209B0)
    assert elf[:4] == b"\x7fELF" and len(elf) == 88
    assert len(EXPECTED_R1_SHA256) == 12
    assert len(EXPECTED_VTABLE_TAIL) == 14
    print("SELFTEST PASS")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--dump-dir", default=str(DEFAULT_DUMP))
    ap.add_argument("--out", default="")
    args = ap.parse_args()

    if args.out:
        out_path = pathlib.Path(args.out)
        if is_inside_repo(out_path):
            print(f"REFUSE: --out path inside repo: {out_path}", file=sys.stderr)
            return 2

    if args.selftest:
        selftest()

    report: dict[str, Any] | None = None
    if args.check:
        report = audit(pathlib.Path(args.dump_dir))
        print(
            "CHECK PASS: "
            f"r1={report['r1_reads']}/{report['r1_bytes']}B, "
            f"vt_tail={report['vtable_tail_slots']}, "
            f"adv_tp_callers={report['adv_tp_callers']}, "
            f"diag_hdr={report['diag_hdr_words'][2]}/{report['diag_hdr_words'][3]}"
        )

    if args.out and report is not None:
        out_path = pathlib.Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
