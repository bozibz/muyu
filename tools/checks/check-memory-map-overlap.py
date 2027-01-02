#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static safety gate checking reserved-memory consistency and overlaps.

Modeled on UniXNU-sheng/scripts/check-sheng.py:55-76 (BSD-2-Clause-Patent):
- Always verifies in-repo consistency between boards/muyu/muyu.dts
  /reserved-memory, boot/darwin/muyu/MuyuBoardReserved.h, Stage 0 mailbox
  (boards/muyu/board.toml), and kMuyuExtraRam (MuyuMemoryHandoff.c).
- When MemoryMapLib.c and/or uefiplat.cfg are provided (via CLI flags or
  MUYU_MEMORY_MAP_C / MUYU_UEFIPLAT_CFG), checks descriptor alignment,
  capacity (<= 128), pairwise descriptor overlaps, DTS reservation coverage,
  and stock uefiplat.cfg NoMap/Reserv vs MemoryMapLib.c conflicts.
"""
from __future__ import annotations

import argparse
import csv
import os
from pathlib import Path
import re
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
PAGE_SIZE = 4096
MAX_DESCRIPTORS = 128

_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
_DESC_ROW_RE = re.compile(
    r'\{"([^"]+)"\s*,\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+),([^}]+)\}'
)
_BOARD_RSV_RE = re.compile(
    r"\{\s*(0x[0-9a-fA-F]+)ULL\s*,\s*(0x[0-9a-fA-F]+)ULL\s*\}"
)
_EXTRA_RAM_RE = re.compile(
    r"\{\s*(0x[0-9a-fA-F]+)ULL\s*,\s*(0x[0-9a-fA-F]+)ULL\s*,\s*[0-9]+U\s*,\s*[0-9]+U\s*\}"
)


def parse_dts_reserved(dts_text: str) -> list[tuple[str, int, int]]:
    """Parse /reserved-memory child nodes (name, base, size) using balanced braces."""
    raw = _COMMENT_RE.sub("", dts_text)
    match = re.search(r"\breserved-memory\s*\{", raw)
    if not match:
        raise ValueError("Missing reserved-memory block in board DTS")
    depth = 1
    pos = match.end()
    while pos < len(raw) and depth > 0:
        if raw[pos] == "{":
            depth += 1
        elif raw[pos] == "}":
            depth -= 1
        pos += 1
    if depth != 0:
        raise ValueError("Unbalanced braces in reserved-memory block")
    block = raw[match.end() : pos - 1]
    rows: list[tuple[str, int, int]] = []
    node_re = re.compile(r"([A-Za-z0-9_,.-]+@[0-9a-fA-F]+)\s*\{([^}]*)\}")
    for m in node_re.finditer(block):
        name, body = m.group(1), m.group(2)
        for cells in re.findall(r"\breg\s*=\s*<([^>]+)>", body):
            nums = [int(tok, 0) for tok in cells.split()]
            if not nums or len(nums) % 4 != 0:
                raise ValueError(f"{name}: reg cell count must be a positive multiple of 4")
            for i in range(0, len(nums), 4):
                base = (nums[i] << 32) | nums[i + 1]
                size = (nums[i + 2] << 32) | nums[i + 3]
                rows.append((name, base, size))
    if not rows:
        raise ValueError("Board DTS reserved-memory contains no reg intervals")
    return rows


def parse_board_reserved_header(text: str) -> list[tuple[int, int]]:
    """Parse kMuyuBoardReserved[] {start, end} ranges."""
    clean = _COMMENT_RE.sub("", text)
    ranges = [(int(a, 16), int(b, 16)) for a, b in _BOARD_RSV_RE.findall(clean)]
    if not ranges:
        raise ValueError("No ranges found in MuyuBoardReserved.h")
    return ranges


def parse_extra_ram_ranges(text: str) -> list[tuple[int, int]]:
    """Parse kMuyuExtraRam[] {base, size, bank, use} entries as [start, end)."""
    marker = "kMuyuExtraRam[]"
    idx = text.find(marker)
    if idx < 0:
        raise ValueError("Missing kMuyuExtraRam[] table in MuyuMemoryHandoff.c")
    block = text[idx : text.find("};", idx)]
    clean = _COMMENT_RE.sub("", block)
    out: list[tuple[int, int]] = []
    for base_s, size_s in _EXTRA_RAM_RE.findall(clean):
        base = int(base_s, 16)
        size = int(size_s, 16)
        out.append((base, base + size))
    if not out:
        raise ValueError("No entries parsed from kMuyuExtraRam[]")
    return out


def parse_memory_map_c(source: str) -> list[tuple[str, int, int, str]]:
    """Parse MemoryMapLib.c descriptor rows (name, base, size, attrs)."""
    return [
        (m[1], int(m[2], 16), int(m[3], 16), m[4])
        for m in _DESC_ROW_RE.finditer(source)
    ]


def parse_uefiplat_cfg(text: str) -> list[tuple[int, int, str, str, str]]:
    """Parse [MemoryMap]..[RegisterMap] CSV rows from stock uefiplat.cfg."""
    if "[MemoryMap]" not in text:
        raise ValueError("Missing [MemoryMap] section in uefiplat.cfg")
    section = text.split("[MemoryMap]", 1)[1]
    if "[RegisterMap]" in section:
        section = section.split("[RegisterMap]", 1)[0]
    rows: list[tuple[int, int, str, str, str]] = []
    for raw_line in section.splitlines():
        line = raw_line.strip()
        if not line.startswith("0x"):
            continue
        record = next(csv.reader([line], skipinitialspace=True))
        if len(record) < 7:
            raise ValueError(f"Malformed uefiplat.cfg row (expected >= 7 fields): {line!r}")
        base = int(record[0], 16)
        size = int(record[1], 16)
        name = record[2].strip()
        mapping = record[3].strip()
        alloc = record[6].strip()
        rows.append((base, size, name, mapping, alloc))
    if not rows:
        raise ValueError("No memory rows found in uefiplat.cfg [MemoryMap]")
    return rows


def check_in_repo_reserved(
    dts_rows: list[tuple[str, int, int]],
    header_ranges: list[tuple[int, int]],
    extra_ram: list[tuple[int, int]] | None = None,
    mailbox_base: int | None = None,
) -> list[str]:
    """Verify consistency, alignment, and non-overlap of in-repo reserved tables."""
    errors: list[str] = []
    dts_intervals: list[tuple[int, int]] = []
    for name, base, size in dts_rows:
        if size == 0 or base % PAGE_SIZE or size % PAGE_SIZE:
            errors.append(f"Invalid page alignment or empty size in DTS: {name}")
        dts_intervals.append((base, base + size))

    for i, (a0, a1) in enumerate(dts_intervals):
        if a0 >= a1:
            errors.append(f"Invalid DTS range: {a0:#x}..{a1:#x}")
            continue
        for b0, b1 in dts_intervals[i + 1 :]:
            if max(a0, b0) < min(a1, b1):
                errors.append(f"Overlapping DTS reservations: {a0:#x}..{a1:#x} and {b0:#x}..{b1:#x}")

    for i, (a0, a1) in enumerate(header_ranges):
        if a0 >= a1 or a0 % PAGE_SIZE or a1 % PAGE_SIZE:
            errors.append(f"Invalid MuyuBoardReserved range: {a0:#x}..{a1:#x}")
            continue
        for b0, b1 in header_ranges[i + 1 :]:
            if max(a0, b0) < min(a1, b1):
                errors.append(f"Overlapping MuyuBoardReserved ranges: {a0:#x}..{a1:#x} and {b0:#x}..{b1:#x}")

    if sorted(dts_intervals) != sorted(header_ranges):
        errors.append("boards/muyu/muyu.dts /reserved-memory does not match MuyuBoardReserved.h")

    if extra_ram is not None:
        for ea, eb in extra_ram:
            if ea >= eb:
                errors.append(f"Invalid kMuyuExtraRam entry: {ea:#x}..{eb:#x}")
                continue
            for ra, rb in dts_intervals:
                if max(ea, ra) < min(eb, rb):
                    errors.append(f"kMuyuExtraRam {ea:#x}..{eb:#x} overlaps reserved {ra:#x}..{rb:#x}")
            if mailbox_base is not None and max(ea, mailbox_base) < min(eb, mailbox_base + PAGE_SIZE):
                errors.append(f"kMuyuExtraRam {ea:#x}..{eb:#x} overlaps Stage 0 mailbox page {mailbox_base:#x}")

    return errors


def check_memory_map_vs_uefiplat(
    descriptors: list[tuple[str, int, int, str]],
    dts_rows: list[tuple[str, int, int]],
    stock_rows: list[tuple[int, int, str, str, str]] | None = None,
) -> list[str]:
    """Modeled on check-sheng.py:55-76: validate MemoryMapLib.c against DTS & uefiplat.cfg."""
    errors: list[str] = []
    if not descriptors or len(descriptors) > MAX_DESCRIPTORS:
        errors.append("Empty map or descriptor capacity exceeded")
        return errors

    for name, base, size in dts_rows:
        if not any(a == base and s == size and re.search(r"\bReserv\b", attrs)
                   for _, a, s, attrs in descriptors):
            errors.append(f"Missing reservation: {name}")

    for index, (name, base, size, _) in enumerate(descriptors):
        if base % PAGE_SIZE or size % PAGE_SIZE or not size:
            errors.append(f"Invalid UEFI page alignment: {name}")
        for other, other_base, other_size, _ in descriptors[index + 1 :]:
            if max(base, other_base) < min(base + size, other_base + other_size):
                errors.append(f"Overlapping intervals: {name}, {other}")

    if stock_rows is not None:
        for base, size, stock_name, mapping, alloc in stock_rows:
            if size == 0:
                errors.append(f"Empty stock region: {stock_name}")
                continue
            remaining = [(base, base + size)]
            for name, address, extent, attributes in descriptors:
                remaining = [
                    piece
                    for lo, hi in remaining
                    for piece in ((lo, min(hi, address)), (max(lo, address + extent), hi))
                    if piece[0] < piece[1]
                ]
                if max(base, address) < min(base + size, address + extent):
                    if mapping == "NoMap" and "HobOnlyNoCacheSetting" not in attributes:
                        errors.append(f"Stock NoMap range is mapped: {name}")
                    if alloc == "Reserv" and not re.search(r"\bReserv\b", attributes):
                        errors.append(f"Stock reserved range is allocatable: {name}")
            if remaining:
                errors.append(f"Uncovered stock region: {stock_name}")

    return errors


def self_test() -> int:
    dts_sample = """
    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        gunyah-hyp@80000000 { reg = <0 0x80000000 0 0x00100000>; no-map; };
        ramoops@a7000000    { reg = <0 0xa7000000 0 0x00100000>; no-map; };
    };
    """
    hdr_sample = """
    static const struct mm_range kMuyuBoardReserved[2] = {
        {0x80000000ULL, 0x80100000ULL},
        {0xa7000000ULL, 0xa7100000ULL}
    };
    """
    dts_rows = parse_dts_reserved(dts_sample)
    hdr_rows = parse_board_reserved_header(hdr_sample)
    assert not check_in_repo_reserved(dts_rows, hdr_rows, [(0x81800000, 0x81a00000)], 0x9919c000)

    # Extra RAM colliding with Stage 0 mailbox page 0 must fail.
    mb_errs = check_in_repo_reserved(dts_rows, hdr_rows, [(0x9919c000, 0x991a0000)], 0x9919c000)
    assert any("mailbox" in e for e in mb_errs), mb_errs

    # Mismatch between DTS and MuyuBoardReserved.h must fail.
    assert check_in_repo_reserved(dts_rows, [(0x80000000, 0x80200000)])

    good_map = """
    {"Hyp",     0x80000000, 0x00100000, AddMem, Reserv, HobOnlyNoCacheSetting},
    {"Ramoops", 0xa7000000, 0x00100000, AddMem, Reserv, HobOnlyNoCacheSetting},
    {"RAM",     0xa8000000, 0x01000000, AddMem, SysMem, WriteBack},
    """
    good_plat = """
    [MemoryMap]
    0x80000000, 0x00100000, Hyp,     NoMap,  MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED
    0xA7000000, 0x00100000, Ramoops, NoMap,  MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED
    [RegisterMap]
    0x00400000, 0x00010000, Regs,    AddDev, MMIO,    MMIO_CAP,    NsDevice, DEVICE
    """
    assert not check_memory_map_vs_uefiplat(
        parse_memory_map_c(good_map), dts_rows, parse_uefiplat_cfg(good_plat)
    )

    # NoMap mapped without HobOnlyNoCacheSetting must fail.
    bad_nomap = good_map.replace("HobOnlyNoCacheSetting", "WriteBack", 1)
    errs = check_memory_map_vs_uefiplat(
        parse_memory_map_c(bad_nomap), dts_rows, parse_uefiplat_cfg(good_plat)
    )
    assert any("Stock NoMap range is mapped" in e for e in errs), errs

    # Reserv marked allocatable must fail.
    bad_resv = good_map.replace("Reserv", "SysMem", 1)
    errs = check_memory_map_vs_uefiplat(
        parse_memory_map_c(bad_resv), dts_rows, parse_uefiplat_cfg(good_plat)
    )
    assert any("Stock reserved range is allocatable" in e for e in errs), errs

    # Uncovered stock region must fail.
    extra_plat = good_plat.replace(
        "[RegisterMap]",
        "0x9919C000, 0x00700000, CVP, NoMap, MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED\n[RegisterMap]",
    )
    errs = check_memory_map_vs_uefiplat(
        parse_memory_map_c(good_map), dts_rows, parse_uefiplat_cfg(extra_plat)
    )
    assert any("Uncovered stock region: CVP" in e for e in errs), errs

    # Overlapping descriptors must fail.
    overlap_map = good_map + '{"Bad", 0xa8000000, 0x00010000, AddMem, SysMem, WriteBack},\n'
    errs = check_memory_map_vs_uefiplat(parse_memory_map_c(overlap_map), dts_rows)
    assert any("Overlapping intervals" in e for e in errs), errs

    # >128 descriptors must fail.
    many = "\n".join(
        f'{{"R{i}", {0x10000000 + i * 0x10000:#x}, 0x1000, AddMem, SysMem, WriteBack}},'
        for i in range(129)
    )
    errs = check_memory_map_vs_uefiplat(parse_memory_map_c(many), dts_rows)
    assert any("capacity exceeded" in e for e in errs), errs

    # CLI run against real repo files in a synthetic temp check.
    with tempfile.TemporaryDirectory() as td:
        mm = Path(td) / "MemoryMapLib.c"
        up = Path(td) / "uefiplat.cfg"
        mm.write_text(good_map, encoding="utf-8")
        up.write_text(good_plat, encoding="utf-8")
        assert parse_memory_map_c(mm.read_text(encoding="utf-8"))
        assert parse_uefiplat_cfg(up.read_text(encoding="utf-8"))

    print("check-memory-map-overlap self-test passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit tests.")
    parser.add_argument("--dts", type=Path, default=ROOT / "boards/muyu/muyu.dts")
    parser.add_argument(
        "--board-reserved-header",
        type=Path,
        default=ROOT / "boot/darwin/muyu/MuyuBoardReserved.h",
    )
    parser.add_argument(
        "--handoff-c",
        type=Path,
        default=ROOT / "boot/darwin/muyu/MuyuMemoryHandoff.c",
    )
    parser.add_argument(
        "--board-toml",
        type=Path,
        default=ROOT / "boards/muyu/board.toml",
    )
    parser.add_argument(
        "--memory-map",
        type=Path,
        default=Path(os.environ["MUYU_MEMORY_MAP_C"]) if os.environ.get("MUYU_MEMORY_MAP_C") else None,
        help="Optional path to MemoryMapLib.c (or $MUYU_MEMORY_MAP_C).",
    )
    parser.add_argument(
        "--uefiplat",
        type=Path,
        default=Path(os.environ["MUYU_UEFIPLAT_CFG"]) if os.environ.get("MUYU_UEFIPLAT_CFG") else None,
        help="Optional path to stock uefiplat.cfg (or $MUYU_UEFIPLAT_CFG).",
    )
    parser.add_argument(
        "--require-external",
        action="store_true",
        help="Fail if --memory-map or --uefiplat is absent.",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    errors: list[str] = []
    dts_rows = parse_dts_reserved(args.dts.read_text(encoding="utf-8"))
    hdr_rows = parse_board_reserved_header(args.board_reserved_header.read_text(encoding="utf-8"))
    extra_ram = parse_extra_ram_ranges(args.handoff_c.read_text(encoding="utf-8")) if args.handoff_c.is_file() else None
    mailbox_base: int | None = None
    if args.board_toml.is_file():
        board_cfg = tomllib.loads(args.board_toml.read_text(encoding="utf-8"))
        mb = board_cfg.get("boot", {}).get("stage0", {}).get("mailbox_base")
        if isinstance(mb, int):
            mailbox_base = mb
    errors.extend(check_in_repo_reserved(dts_rows, hdr_rows, extra_ram, mailbox_base))

    has_mm = args.memory_map is not None and args.memory_map.is_file()
    has_up = args.uefiplat is not None and args.uefiplat.is_file()
    if args.require_external and (not has_mm or not has_up):
        if not has_mm:
            errors.append("Missing required MemoryMapLib.c (--memory-map / $MUYU_MEMORY_MAP_C)")
        if not has_up:
            errors.append("Missing required uefiplat.cfg (--uefiplat / $MUYU_UEFIPLAT_CFG)")

    stock_count = 0
    desc_count = 0
    if has_mm:
        descriptors = parse_memory_map_c(args.memory_map.read_text(encoding="utf-8"))
        desc_count = len(descriptors)
        stock_rows = parse_uefiplat_cfg(args.uefiplat.read_text(encoding="utf-8")) if has_up else None
        if stock_rows is not None:
            stock_count = len(stock_rows)
        errors.extend(check_memory_map_vs_uefiplat(descriptors, dts_rows, stock_rows))
    elif has_up:
        # Validate syntax of supplied uefiplat.cfg even without MemoryMapLib.c.
        stock_rows = parse_uefiplat_cfg(args.uefiplat.read_text(encoding="utf-8"))
        stock_count = len(stock_rows)

    for err in errors:
        print(f"ERROR: {err}", file=sys.stderr)
    ext_note = (
        f"descriptors={desc_count}, stock_regions={stock_count}"
        if (has_mm or has_up)
        else "external uefiplat.cfg/MemoryMapLib.c not supplied (in-repo checks only)"
    )
    print(f"check-memory-map-overlap: {len(dts_rows)} DTS reservations, {len(hdr_rows)} header ranges, {len(errors)} error(s); {ext_note}")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
