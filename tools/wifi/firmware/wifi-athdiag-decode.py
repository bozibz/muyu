#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode Android stock /proc/cldkiwi_v2/athdiagpfs HRAM & tp_area samples."""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

HRAM_BASE = 0x0147F000
HRAM_CHUNK_LEN = 0x1800
HRAM_CHUNKS = 10
TP_BASE = 0x0147F300
TP_LEN = 0x40

# Static registrations from amss20.bin (0x18c3b00 / 0x1857874..0x18578e8 / 0x1857ac4; strings at 0x1a63dc0..).
REGION_TABLE: list[tuple[int, str, int | None, int | None, str]] = [
    (0x00, "HRAM", 0x0147F000, 0x0000F000, "procfs pos 0x00000000..0x0000effc; covers 0x0147f30c..31c"),
    (0x01, "HCRAM", 0x0148E000, 0x0001F000, "not 0x01000000; offset >= 0x1f000 returns data_len=0"),
    (0x04, "REMOTE", 0x04000000, 0x001EC000, "host DDR remote window"),
    (0x05, "SRAM", 0x01567E00, 0x0009F000, "starts above 0x015189f8/0x01533950/0x01561820"),
    (0x06, "SRAM_AUX", 0x01606E00, 0x00066000, ""),
    (0x08, "CMEM", 0xE0100000, None, "runtime-sized CMEM"),
    (0x09, "HRAM_PAGEABLE", 0x0178C000, 0x00006000, ""),
    (0x0A, "HCRAM_PAGEABLE", 0x01772000, 0x0001A000, ""),
    (0x0C, "HWIO", 0xE0000000, None, "runtime-sized HWIO"),
    (0x14, "AMSS", 0x00000000, 0x00000000, "base 0, size 0"),
    (0x1A, "SCRATCH", 0x01473000, 0x00004000, ""),
    (0x1E, "SRAM_CLADE", 0x00000000, 0x00000000, "base 0, size 0"),
    (0x22, "PPDU", 0x01750000, 0x0000A000, ""),
    (0x23, "PPDU_PAGEABLE", 0x0175A000, 0x00018000, ""),
]

SPECIAL_MEM_TYPES: list[tuple[int, str]] = [
    (0x25, "raw VA passthrough (returns offset directly; needs full u32 QMI offset, unreachable via 24-bit procfs)"),
    (0x41, "region descriptor words from 0x0166d13c (up to 0x25 entries)"),
    (0x44, "returns region count 0x25"),
    (0x45, "special handler (0x1cb82c0)"),
]

BOOT74B_MACOS_TP = {
    0x0147F30C: 0x30,
    0x0147F318: 0x00,
    0x0147F31C: 0x00,
}

TP_SAMPLES = [
    "tp_t0.bin",
    "tp_ping_01.bin",
    "tp_ping_02.bin",
    "tp_ping_03.bin",
    "tp_ping_04.bin",
    "tp_ping_05.bin",
    "tp_post.bin",
]

TP_OFFSETS = (0x0C, 0x10, 0x14, 0x18, 0x1C)


def load_checked(path: Path, expected_len: int, errors: list[str]) -> bytes | None:
    if not path.is_file():
        errors.append(f"missing: {path.name}")
        return None
    data = path.read_bytes()
    if len(data) != expected_len:
        errors.append(f"wrong size: {path.name} got {len(data)}, expected {expected_len}")
        return None
    return data


def load_hram(sample_dir: Path, prefix: str, errors: list[str]) -> bytes | None:
    chunks: list[bytes] = []
    ok = True
    for i in range(HRAM_CHUNKS):
        data = load_checked(sample_dir / f"{prefix}_{i:02d}.bin", HRAM_CHUNK_LEN, errors)
        if data is None:
            ok = False
        else:
            chunks.append(data)
    return b"".join(chunks) if ok else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("sample_dir", type=Path, help="directory containing athdiag .bin samples")
    ap.add_argument("--check", action="store_true", help="exit non-zero if any required file is missing or wrong size")
    args = ap.parse_args()

    errors: list[str] = []

    print("=== Q6 athdiag Region Table (amss20.bin 0x18c3b00 / 0x1857874.., static) ===")
    print(f"{'idx':<5} {'name':<16} {'base':<11} {'size':<11} notes")
    for idx, name, base, size, note in REGION_TABLE:
        b_s = f"0x{base:08x}" if base is not None else "-"
        s_s = f"0x{size:08x}" if size is not None else "runtime"
        print(f"0x{idx:02x}  {name:<16} {b_s:<11} {s_s:<11} {note}")
    for idx, desc in SPECIAL_MEM_TYPES:
        print(f"0x{idx:02x}  {'<special>':<16} {'-':<11} {'-':<11} {desc}")

    print("\n=== Q6 SRAM tp_area (0x0147f30c..0x0147f31c) vs macOS boot74b-retry1 ===")
    print(
        f"{'sample':<16} {'0147f30c(rx0)':<14} {'0147f310':<10} {'0147f314':<10} "
        f"{'0147f318(rx1)':<14} {'0147f31c(rx3)':<14}"
    )
    print(
        f"{'boot74b-retry1':<16} 0x{BOOT74B_MACOS_TP[0x0147F30C]:08x}     "
        f"{'-':<10} {'-':<10} 0x{BOOT74B_MACOS_TP[0x0147F318]:08x}     "
        f"0x{BOOT74B_MACOS_TP[0x0147F31C]:08x}"
    )

    sample_names = list(TP_SAMPLES)
    if (args.sample_dir / "probe_hram_tp.bin").is_file():
        sample_names = ["probe_hram_tp.bin"] + sample_names

    rx0_vals: list[int] = []
    rx1_vals: list[int] = []
    rx3_vals: list[int] = []

    for name in sample_names:
        is_req = name in TP_SAMPLES
        data = load_checked(args.sample_dir / name, TP_LEN, errors if is_req else [])
        if data is None:
            continue
        words = {off: struct.unpack_from("<I", data, off)[0] for off in TP_OFFSETS}
        print(
            f"{name:<16} 0x{words[0x0C]:08x}     0x{words[0x10]:08x} 0x{words[0x14]:08x} "
            f"0x{words[0x18]:08x}     0x{words[0x1C]:08x}"
        )
        if is_req:
            rx0_vals.append(words[0x0C])
            rx1_vals.append(words[0x18])
            rx3_vals.append(words[0x1C])

    if rx1_vals and rx3_vals:
        rx0_nz = any(v != 0 for v in rx0_vals)
        rx0_chg = len(set(rx0_vals)) > 1
        rx1_nz = any(v != 0 for v in rx1_vals)
        rx1_chg = len(set(rx1_vals)) > 1
        rx3_nz = any(v != 0 for v in rx3_vals)
        rx3_chg = len(set(rx3_vals)) > 1
        print(
            f"\nStock TP verdict ({len(rx1_vals)} samples): "
            f"rx0 non-zero={rx0_nz} changed={rx0_chg} (unique={len(set(rx0_vals))}); "
            f"rx1 non-zero={rx1_nz} changed={rx1_chg} (unique={len(set(rx1_vals))}); "
            f"rx3 non-zero={rx3_nz} changed={rx3_chg} (unique={len(set(rx3_vals))})"
        )

    hram_t0 = load_hram(args.sample_dir, "hram_t0", errors)
    hram_post = load_hram(args.sample_dir, "hram_post", errors)
    if hram_t0 is not None and hram_post is not None:
        diffs: list[tuple[int, int, int, int]] = []
        for off in range(0, len(hram_t0), 4):
            w0 = struct.unpack_from("<I", hram_t0, off)[0]
            w1 = struct.unpack_from("<I", hram_post, off)[0]
            if w0 != w1:
                diffs.append((off, HRAM_BASE + off, w0, w1))
        print(f"\n=== HRAM t0 vs post Word Diff (0x{HRAM_BASE:08x}..0x{HRAM_BASE + len(hram_t0):08x}) ===")
        print(f"Total changed 32-bit words: {len(diffs)} / {len(hram_t0) // 4}")
        print(f"{'offset':<10} {'address':<12} {'before':<12} {'after':<12}")
        for off, addr, w0, w1 in diffs[:64]:
            print(f"0x{off:06x}   0x{addr:08x}   0x{w0:08x}   0x{w1:08x}")
        if len(diffs) > 64:
            print(f"... ({len(diffs) - 64} more changed words omitted; capped at 64 rows)")

    if errors:
        print("\n=== Validation Errors ===", file=sys.stderr)
        for e in errors:
            print(" ", e, file=sys.stderr)
        if args.check:
            return 1
    elif args.check:
        print("\ncheck: OK (all required tp and HRAM files present with expected sizes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
