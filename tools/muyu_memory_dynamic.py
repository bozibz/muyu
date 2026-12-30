#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Standalone prototype for SM8635 (muyu) dynamic FDT memory-map parsing and validation.

Pure Python 3 with zero external dependencies. Mirrors the freestanding C parser
contract intended for boot/darwin/ without modifying the repository's existing
static build pipeline.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BOARD_DTS = ROOT / "boards/muyu/muyu.dts"

# Constants aligned 1-to-1 with C source of truth:
#   boot/darwin/muyu/MuyuMemoryFdt.h:21-23 (MM_PAGE_SIZE, MM_LOW_LIMIT, MM_MAIN_ALIGN)
PAGE = 4096
LOW_LIMIT = 1 << 32
MAIN_ALIGN = 2 << 20

# Conservative SM8635 12 GiB top-of-DRAM guard matching C source of truth:
#   boot/darwin/muyu/MuyuMemoryFdt.h:28-30 (MM_MUYU_12G_DRAM_SIZE, MM_MUYU_12G_TOP_RESERVE_START, MM_MUYU_12G_TOP_RESERVE_END)
#   boot/darwin/muyu/MuyuMemoryFdt.h:49-52 (default 0 -> "auto", MM_FLAG_SKU_TOP_RESERVE_NONE -> "none", MM_FLAG_SKU_TOP_RESERVE_12G -> "12g")
#   boot/darwin/muyu/MuyuMemoryFdt.c:655-668, 708-727 (12 GiB geometry check & dedup insertion)
# Live 12 GiB FDT omits a named /reserved-memory node for this 1 MiB tail; 8 GiB units must never receive it.
MUYU_12G_DRAM_SIZE = 12 * (1 << 30)
MUYU_12G_TOP_RESERVE_START = 0xAFFF00000
MUYU_12G_TOP_RESERVE_END = 0xB00000000
SKU_TOP_RESERVE_MODES = ("auto", "none", "12g")

# Window & table capacity limits matching:
#   boot/darwin/muyu/MuyuMemoryFdt.h:32-42 (MM_MAX_*)
#   boot/darwin/DarwinBoot/WindowSize.h:5-7 (DARWINBOOT_WINDOW_MIN/MAX/ALIGN)
MAX_FDT_SIZE = 16 * 1024 * 1024
MAX_BANKS = 16
MAX_MAIN = 64
MAX_EXCLUDED = 64
MAX_OUTSIDE = 128
MAX_FD_ROWS = 128
MAX_DEPTH_TRACK = 16
MAX_WALK_DEPTH = 256
MAX_TEMP = 256
WINDOW_SIZE_MIN = 0x10000000
WINDOW_SIZE_MAX = 0x1000000000

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9
FDT_HEADER_SIZE = 40
U64_LIMIT = 1 << 64

# Stock SM8635 (muyu) pre-ABL DTB (71caf6c1, persist-esp-12g/boot-esp-persistent.img)
# is 468,054 B (~457 KiB); ABL-injected live FDT (c8f3046f, winB-12g/boot-esp-persistent.img
# and winF-phase1-12g/boot-inputs/muyu-abl.dtb) is 980,821 B (~958 KiB).
# 768 KiB (786,432 B) leaves ~318 KiB (~68%) headroom for normal DTBO/splash additions
# while rejecting live FDTs with ~194 KiB margin.
STOCK_DTB_MAX_SIZE = 768 * 1024

# Exact ABL-injected /chosen properties and bootargs markers observed by diffing
# stock DTB (71caf6c1) against live FDT (c8f3046f).
ABL_CHOSEN_PROPS = (
    "linux,initrd-start",
    "linux,initrd-end",
    "kaslr-seed",
)
ABL_BOOTARGS_MARKERS = (
    "bootconfig",
    "bootinfo.pureason=",
    "bootinfo.pdreason=",
    "debug_ext.initrd_size=",
    "hwid.hwid_value=",
    "hwid.project=",
    "swinfo.fingerprint=",
    "mtdoops.fingerprint=",
    "mtdoops.boot_index=",
    "video=vfb:",
)

_REGION_RE = re.compile(r"region[0-9]+")
_CELLS_RE = re.compile(r"\breg\s*=\s*<([^>]+)>")
_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)


class MemoryLayoutError(ValueError):
    """Raised when an FDT, board reservation table, or memory layout fails validation."""


class PreInjectedFdtError(MemoryLayoutError):
    """Raised when an FDT lacks ABL-injected memory topology (pre-ABL stock DTB)."""


class LayoutMismatchError(MemoryLayoutError):
    """Raised when a boot bundle /chosen memory map disagrees with the expected layout."""


class LiveFdtError(MemoryLayoutError):
    """Raised when an ABL-injected live FDT is supplied where a stock DTB is required."""


def merge(intervals: list[list[int]] | tuple[tuple[int, int], ...]) -> list[list[int]]:
    """Sort and coalesce overlapping or adjacent half-open intervals [start, end)."""
    out: list[list[int]] = []
    for start, end in sorted(intervals):
        if start >= end:
            continue
        if out and start <= out[-1][1]:
            out[-1][1] = max(end, out[-1][1])
        else:
            out.append([start, end])
    return out


def subtract(ranges, holes) -> list[list[int]]:
    """Return merge(ranges) minus merge(holes)."""
    merged_holes = merge(holes)
    result: list[list[int]] = []
    for a, b in merge(ranges):
        for c, d in merged_holes:
            if d <= a:
                continue
            if c >= b:
                break
            if a < c:
                result.append([a, c])
            a = max(a, d)
            if a >= b:
                break
        if a < b:
            result.append([a, b])
    return result


def intersection(rows, start: int, end: int) -> list[list[int]]:
    """Intersect sorted intervals with [start, end)."""
    return [[max(a, start), min(b, end)] for a, b in rows if a < end and start < b]


def _check_u64_interval(start: int, end: int, label: str) -> None:
    if type(start) is not int or type(end) is not int or not (0 <= start < end < U64_LIMIT):
        raise MemoryLayoutError(f"Invalid interval endpoints for {label}: [{start!r}, {end!r})")


def _status_is_okay(data: bytes) -> bool:
    trimmed = data.rstrip(b"\0")
    return trimmed in (b"ok", b"okay")


def _parse_reg_pairs(data: bytes, label: str) -> tuple[list[list[int]], int]:
    """Decode big-endian <addr64 size64> tuples, rejecting misalignment and u64 overflow."""
    if len(data) % 16 != 0:
        raise MemoryLayoutError(f"Misaligned reg length ({len(data)} bytes) in {label}")
    out: list[list[int]] = []
    zero_count = 0
    for a, n in struct.iter_unpack(">QQ", data):
        if a > U64_LIMIT - 1 - n:
            raise MemoryLayoutError(f"uint64 overflow in {label}: base={a:#x} size={n:#x}")
        if n == 0:
            zero_count += 1
            continue
        out.append([a, a + n])
    return out, zero_count


def _read_cstr(blob: bytes, start: int, limit: int, label: str) -> tuple[str, int]:
    if start < 0 or start >= limit:
        raise MemoryLayoutError(f"String offset out of bounds in {label}")
    end = blob.find(b"\0", start, limit)
    if end < 0:
        raise MemoryLayoutError(f"Unterminated string in {label}")
    try:
        text = blob[start:end].decode("ascii")
    except UnicodeDecodeError as exc:
        raise MemoryLayoutError(f"Non-ASCII string in {label}") from exc
    return text, end + 1


def _read_cell_u32(data: bytes, label: str) -> int:
    if len(data) != 4:
        raise MemoryLayoutError(f"Expected 4-byte cell property for {label}, got {len(data)}")
    return struct.unpack(">I", data)[0]


def parse_fdt(blob: bytes, *, max_fdt_size: int = MAX_FDT_SIZE) -> dict:
    """Strictly parse a flattened device tree (FDT v16/v17) without touching global state."""
    if not isinstance(blob, (bytes, bytearray, memoryview)):
        raise MemoryLayoutError("FDT input must be bytes-like")
    data = bytes(blob)
    if len(data) < FDT_HEADER_SIZE:
        raise MemoryLayoutError("Invalid flattened device tree: header truncated")

    (
        magic,
        totalsize,
        off_struct,
        off_strings,
        off_rsvmap,
        version,
        last_comp_version,
        _boot_cpuid,
        size_strings,
        size_struct,
    ) = struct.unpack_from(">10I", data, 0)

    if magic != FDT_MAGIC:
        raise MemoryLayoutError(f"Invalid FDT magic: {magic:#x}")
    if totalsize < FDT_HEADER_SIZE or totalsize > len(data) or totalsize > max_fdt_size:
        raise MemoryLayoutError(f"Invalid FDT totalsize: {totalsize} (buf={len(data)}, cap={max_fdt_size})")
    if version < 16 or last_comp_version > 17:
        raise MemoryLayoutError(f"Unsupported FDT version: {version} (last_comp={last_comp_version})")
    if (off_struct & 3) != 0 or (off_rsvmap & 7) != 0:
        raise MemoryLayoutError("Misaligned FDT header block offsets")
    if off_struct > totalsize or size_struct > totalsize - off_struct:
        raise MemoryLayoutError("FDT structure block out of bounds")
    if off_strings > totalsize or size_strings > totalsize - off_strings:
        raise MemoryLayoutError("FDT strings block out of bounds")
    if off_rsvmap > totalsize:
        raise MemoryLayoutError("FDT memreserve block out of bounds")

    # 1. /memreserve/ block
    memreserve: list[list[int]] = []
    rsv = off_rsvmap
    while True:
        if rsv > totalsize or totalsize - rsv < 16:
            raise MemoryLayoutError("Unterminated or truncated FDT memreserve block")
        a, n = struct.unpack_from(">QQ", data, rsv)
        rsv += 16
        if a == 0 and n == 0:
            break
        if n == 0 or a > U64_LIMIT - 1 - n:
            raise MemoryLayoutError(f"Invalid FDT memreserve entry: base={a:#x} size={n:#x}")
        if len(memreserve) >= MAX_TEMP:
            raise MemoryLayoutError("FDT memreserve entry count exceeds capacity")
        memreserve.append([a, a + n])

    # 2. Single-pass structure block walk (property-order independent)
    struct_end = off_struct + size_struct
    strings_end = off_strings + size_strings
    pos = off_struct

    banks: list[list[int]] = []
    hlos: list[list[int]] = []
    reserved_static: list[dict] = []
    reserved_dynamic: list[dict] = []
    reserved_unknown: list[str] = []
    reserved_disabled = 0
    zero_len = {"ddr_regions": 0, "memory": 0, "reserved_static": 0}

    seen_root = False
    seen_ddr = False
    seen_resv = False
    saw_end = False

    stack: list[dict | None] = []

    while pos < struct_end:
        if struct_end - pos < 4:
            raise MemoryLayoutError("Truncated FDT structure token")
        (tag,) = struct.unpack_from(">I", data, pos)
        pos += 4

        if tag == FDT_BEGIN_NODE:
            if len(stack) >= MAX_WALK_DEPTH:
                raise MemoryLayoutError("FDT node nesting exceeds MAX_WALK_DEPTH")
            name, str_end = _read_cstr(data, pos, struct_end, "node name")
            padded = ((str_end - pos) + 3) & ~3
            if pos + padded > struct_end:
                raise MemoryLayoutError("Truncated FDT node name padding")
            pos += padded

            depth = len(stack)
            if depth >= MAX_DEPTH_TRACK:
                stack.append(None)
                continue

            parent = stack[-1] if stack else None
            parent_role = parent["role"] if parent else None
            if depth == 0:
                if name != "":
                    raise MemoryLayoutError("FDT root node name must be empty")
                role = "root"
            elif depth == 1 and parent_role == "root":
                if name == "ddr-regions":
                    role = "ddr"
                    seen_ddr = True
                elif name == "reserved-memory":
                    role = "resv_dir"
                else:
                    role = "top_child"
            elif depth == 2 and parent_role == "resv_dir":
                role = "resv_child"
            else:
                role = "other"

            stack.append({"role": role, "name": name, "props": {}})

        elif tag == FDT_END_NODE:
            if not stack:
                raise MemoryLayoutError("Unbalanced FDT_END_NODE")
            frame = stack.pop()
            if frame is None:
                continue
            role = frame["role"]
            props = frame["props"]
            name = frame["name"]

            if role == "root":
                if _read_cell_u32(props.get("#address-cells", b""), "/#address-cells") != 2:
                    raise MemoryLayoutError("Expected /#address-cells == 2")
                if _read_cell_u32(props.get("#size-cells", b""), "/#size-cells") != 2:
                    raise MemoryLayoutError("Expected /#size-cells == 2")
                seen_root = True
            elif role == "resv_dir":
                if _read_cell_u32(props.get("#address-cells", b""), "/reserved-memory/#address-cells") != 2:
                    raise MemoryLayoutError("Expected /reserved-memory/#address-cells == 2")
                if _read_cell_u32(props.get("#size-cells", b""), "/reserved-memory/#size-cells") != 2:
                    raise MemoryLayoutError("Expected /reserved-memory/#size-cells == 2")
                seen_resv = True
            elif role == "ddr":
                for key, val in props.items():
                    if _REGION_RE.fullmatch(key):
                        if len(val) < 16:
                            raise MemoryLayoutError(f"/ddr-regions/{key} shorter than 16 bytes")
                        parsed, zeros = _parse_reg_pairs(val[:16], f"/ddr-regions/{key}")
                        zero_len["ddr_regions"] += zeros
                        if len(banks) + len(parsed) > MAX_BANKS:
                            raise MemoryLayoutError("DDR bank count exceeds capacity")
                        banks.extend(parsed)
            elif role == "top_child":
                status_ok = _status_is_okay(props.get("status", b"okay\0"))
                is_memory = props.get("device_type") == b"memory\0"
                if status_ok and is_memory:
                    if "reg" not in props:
                        raise MemoryLayoutError(f"Enabled memory node /{name} missing reg property")
                    parsed, zeros = _parse_reg_pairs(props["reg"], f"/{name}")
                    zero_len["memory"] += zeros
                    if len(hlos) + len(parsed) > MAX_TEMP:
                        raise MemoryLayoutError("HLOS memory entry count exceeds capacity")
                    hlos.extend(parsed)
            elif role == "resv_child":
                status_ok = _status_is_okay(props.get("status", b"okay\0"))
                if not status_ok:
                    reserved_disabled += 1
                    continue
                no_map = "no-map" in props
                reusable = "reusable" in props
                if no_map and reusable:
                    raise MemoryLayoutError(
                        f"/reserved-memory/{name} sets both no-map and reusable"
                    )
                if "reg" in props:
                    parsed, zeros = _parse_reg_pairs(props["reg"], f"/reserved-memory/{name}")
                    zero_len["reserved_static"] += zeros
                    kind = "no-map" if no_map else ("reusable" if reusable else "static-other")
                    reserved_static.append(
                        {"name": name, "intervals": parsed, "kind": kind, "no_map": no_map, "reusable": reusable}
                    )
                elif "size" in props:
                    reserved_dynamic.append({"name": name, "no_map": no_map, "reusable": reusable})
                else:
                    reserved_unknown.append(name)

        elif tag == FDT_PROP:
            if not stack or struct_end - pos < 8:
                raise MemoryLayoutError("Malformed FDT_PROP header")
            plen, nameoff = struct.unpack_from(">II", data, pos)
            pos += 8
            if nameoff >= size_strings:
                raise MemoryLayoutError("FDT property name offset out of bounds")
            key, _ = _read_cstr(data, off_strings + nameoff, strings_end, "property name")
            if plen > struct_end - pos:
                raise MemoryLayoutError(f"FDT property {key!r} value out of bounds")
            padded = (plen + 3) & ~3
            if padded < plen or pos + padded > struct_end:
                raise MemoryLayoutError(f"FDT property {key!r} padding out of bounds")
            val = data[pos : pos + plen]
            pos += padded

            frame = stack[-1]
            if frame is not None and frame["role"] != "other":
                frame["props"][key] = val

        elif tag == FDT_END:
            if stack:
                raise MemoryLayoutError("Unclosed FDT nodes at FDT_END")
            saw_end = True
            break
        elif tag != FDT_NOP:
            raise MemoryLayoutError(f"Invalid FDT structure token: {tag:#x}")

    if not saw_end:
        raise MemoryLayoutError("Missing FDT_END token")
    if not seen_root:
        raise MemoryLayoutError("Missing FDT root node")
    if not seen_ddr:
        raise PreInjectedFdtError("Missing /ddr-regions node (pre-ABL static DTB?)")
    if not seen_resv:
        raise PreInjectedFdtError("Missing /reserved-memory node")

    # Detect pairwise overlaps across enabled static /reserved-memory entries.
    flat_static: list[tuple[int, int, str, str]] = []
    for entry in reserved_static:
        for a, b in entry["intervals"]:
            flat_static.append((a, b, entry["name"], entry["kind"]))
    flat_static.sort()
    reserved_overlaps: list[dict] = []
    for i in range(len(flat_static)):
        a, b, na, ka = flat_static[i]
        for j in range(i + 1, len(flat_static)):
            c, d, nb, kb = flat_static[j]
            if c >= b:
                break
            reserved_overlaps.append(
                {
                    "first": {"name": na, "kind": ka, "start": a, "end": b},
                    "second": {"name": nb, "kind": kb, "start": c, "end": d},
                    "overlap": [c, min(b, d)],
                }
            )

    retained = list(memreserve)
    for a, b, _, _ in flat_static:
        retained.append([a, b])
    if len(retained) > MAX_TEMP:
        raise MemoryLayoutError("Combined retained reservation count exceeds capacity")

    return {
        "header": {
            "totalsize": totalsize,
            "version": version,
            "last_comp_version": last_comp_version,
        },
        "memreserve": memreserve,
        "banks": banks,
        "hlos": hlos,
        "retained": retained,
        "reserved_static": reserved_static,
        "reserved_dynamic": reserved_dynamic,
        "reserved_disabled": reserved_disabled,
        "reserved_unknown": reserved_unknown,
        "reserved_overlaps": reserved_overlaps,
        "zero_len_entries": zero_len,
    }


def _extract_brace_block(text: str, marker: str) -> str:
    """Return contents inside the balanced { ... } block immediately following marker."""
    idx = text.find(marker)
    if idx < 0:
        raise MemoryLayoutError(f"Missing {marker} block in board DTS")
    start = idx + len(marker)
    depth = 1
    pos = start
    while pos < len(text) and depth > 0:
        ch = text[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        pos += 1
    if depth != 0:
        raise MemoryLayoutError(f"Unbalanced braces in {marker} block")
    return text[start : pos - 1]


def load_board_reserved(dts_path: Path = DEFAULT_BOARD_DTS) -> tuple[list[int], list[list[int]]]:
    """Parse all /reserved-memory child regs from boards/muyu/muyu.dts using brace matching.

    Fixes the truncation bug in tools/muyu-memory.py where split('};', 1)[0] stops at
    the first single-line child node.
    """
    raw = _COMMENT_RE.sub("", Path(dts_path).read_text(encoding="utf-8"))
    block = _extract_brace_block(raw, "reserved-memory {")
    ac_match = re.search(r"#address-cells\s*=\s*<([^>]+)>", block)
    sc_match = re.search(r"#size-cells\s*=\s*<([^>]+)>", block)
    if not ac_match or int(ac_match.group(1).strip(), 0) != 2:
        raise MemoryLayoutError("Board DTS reserved-memory requires #address-cells = <2>")
    if not sc_match or int(sc_match.group(1).strip(), 0) != 2:
        raise MemoryLayoutError("Board DTS reserved-memory requires #size-cells = <2>")

    regions: list[list[int]] = []
    for cells_text in _CELLS_RE.findall(block):
        nums = [int(tok, 0) for tok in cells_text.split()]
        if len(nums) % 4 != 0:
            raise MemoryLayoutError(f"Board DTS reg cell count must be multiple of 4: {cells_text!r}")
        for i in range(0, len(nums), 4):
            a = (nums[i] << 32) | nums[i + 1]
            n = (nums[i + 2] << 32) | nums[i + 3]
            if n == 0 or a > U64_LIMIT - 1 - n:
                raise MemoryLayoutError(f"Invalid board DTS reservation: base={a:#x} size={n:#x}")
            regions.append([a, a + n])
    if not regions:
        raise MemoryLayoutError("Board DTS reserved-memory contains no reg intervals")

    ramoops_match = re.search(r"\bramoops@[0-9a-fA-F]+\s*\{([^}]*)\}", block)
    if not ramoops_match:
        raise MemoryLayoutError("Board DTS reserved-memory missing ramoops@... node")
    ramoops_reg = _CELLS_RE.search(ramoops_match.group(1))
    if not ramoops_reg:
        raise MemoryLayoutError("Board DTS ramoops node missing reg property")
    rnums = [int(tok, 0) for tok in ramoops_reg.group(1).split()]
    if len(rnums) != 4:
        raise MemoryLayoutError("Board DTS ramoops reg must contain exactly 4 cells")
    ra = (rnums[0] << 32) | rnums[1]
    rn = (rnums[2] << 32) | rnums[3]
    if rn == 0 or ra > U64_LIMIT - 1 - rn:
        raise MemoryLayoutError("Invalid board DTS ramoops interval")
    return [ra, ra + rn], regions


def render_board_reserved_header(dts_path: Path = DEFAULT_BOARD_DTS) -> str:
    """Generate MuyuBoardReserved.h directly from boards/muyu/muyu.dts."""
    ramoops, regions = load_board_reserved(dts_path)
    ra, rb = ramoops
    rows = ",\n".join(f"    {{{a:#x}ULL, {b:#x}ULL}}" for a, b in regions)
    return (
        "// SPDX-License-Identifier: BSD-2-Clause-Patent\n"
        "#ifndef MUYU_BOARD_RESERVED_H\n"
        "#define MUYU_BOARD_RESERVED_H\n"
        '#include "MuyuMemoryFdt.h"\n\n'
        f"#define MUYU_RAMOOPS_BASE {ra:#x}ULL\n"
        f"#define MUYU_RAMOOPS_SIZE {rb - ra:#x}ULL\n"
        f"#define MUYU_BOARD_RESERVED_COUNT {len(regions)}U\n\n"
        "static const struct mm_range kMuyuBoardReserved[MUYU_BOARD_RESERVED_COUNT] = {\n"
        f"{rows}\n"
        "};\n"
        "#endif\n"
    )


def inspect_pack_dtb(blob: bytes, *, max_size: int = STOCK_DTB_MAX_SIZE) -> dict:
    """Inspect a candidate --dtb blob for ABL-injected live FDT signatures.

    Checks (grounded in diffing stock 71caf6c1 vs live c8f3046f):
      1. FDT totalsize exceeding ``max_size`` (default STOCK_DTB_MAX_SIZE = 768 KiB).
      2. Any /memory or /memory@... (or device_type="memory") node with non-zero reg cells.
      3. /chosen containing ABL-injected properties (linux,initrd-start/end, kaslr-seed).
      4. /chosen/bootargs containing ABL-injected runtime tokens (bootconfig, hwid.*, etc.).
    """
    if not isinstance(blob, (bytes, bytearray, memoryview)):
        raise MemoryLayoutError("DTB input must be bytes-like")
    data = bytes(blob)
    if len(data) < FDT_HEADER_SIZE:
        raise MemoryLayoutError("Invalid flattened device tree: header truncated")

    (
        magic,
        totalsize,
        off_struct,
        off_strings,
        off_rsvmap,
        version,
        last_comp_version,
        _boot_cpuid,
        size_strings,
        size_struct,
    ) = struct.unpack_from(">10I", data, 0)

    if magic != FDT_MAGIC:
        raise MemoryLayoutError(f"Invalid FDT magic: {magic:#x}")
    if totalsize < FDT_HEADER_SIZE or totalsize > len(data) or totalsize > MAX_FDT_SIZE:
        raise MemoryLayoutError(f"Invalid FDT totalsize: {totalsize} (buf={len(data)}, cap={MAX_FDT_SIZE})")
    if version < 16 or last_comp_version > 17:
        raise MemoryLayoutError(f"Unsupported FDT version: {version} (last_comp={last_comp_version})")
    if (off_struct & 3) != 0 or (off_rsvmap & 7) != 0:
        raise MemoryLayoutError("Misaligned FDT header block offsets")
    if off_struct > totalsize or size_struct > totalsize - off_struct:
        raise MemoryLayoutError("FDT structure block out of bounds")
    if off_strings > totalsize or size_strings > totalsize - off_strings:
        raise MemoryLayoutError("FDT strings block out of bounds")
    if off_rsvmap > totalsize:
        raise MemoryLayoutError("FDT memreserve block out of bounds")

    reasons: list[str] = []
    if totalsize > max_size:
        reasons.append(f"totalsize {totalsize} exceeds stock DTB cap {max_size}")

    struct_end = off_struct + size_struct
    strings_end = off_strings + size_strings
    pos = off_struct
    stack: list[dict | None] = []
    nonzero_memory: list[dict] = []
    abl_chosen_props: list[str] = []
    abl_bootargs_hits: list[str] = []
    saw_end = False

    while pos < struct_end:
        if struct_end - pos < 4:
            raise MemoryLayoutError("Truncated FDT structure token")
        (tag,) = struct.unpack_from(">I", data, pos)
        pos += 4

        if tag == FDT_BEGIN_NODE:
            if len(stack) >= MAX_WALK_DEPTH:
                raise MemoryLayoutError("FDT node nesting exceeds MAX_WALK_DEPTH")
            name, str_end = _read_cstr(data, pos, struct_end, "node name")
            padded = ((str_end - pos) + 3) & ~3
            if pos + padded > struct_end:
                raise MemoryLayoutError("Truncated FDT node name padding")
            pos += padded

            depth = len(stack)
            if depth == 0:
                if name != "":
                    raise MemoryLayoutError("FDT root node name must be empty")
                stack.append({"role": "root", "name": name, "props": {}})
            elif depth == 1 and stack[-1] is not None and stack[-1]["role"] == "root":
                if name == "chosen":
                    role = "chosen"
                elif name == "memory" or name.startswith("memory@"):
                    role = "memory"
                else:
                    role = "top_child"
                stack.append({"role": role, "name": name, "props": {}})
            else:
                stack.append(None)

        elif tag == FDT_END_NODE:
            if not stack:
                raise MemoryLayoutError("Unbalanced FDT_END_NODE")
            frame = stack.pop()
            if frame is None:
                continue
            role = frame["role"]
            name = frame["name"]
            props = frame["props"]

            if role == "memory" or (role == "top_child" and props.get("device_type") == b"memory\0"):
                reg = props.get("reg")
                if reg is not None:
                    if len(reg) % 16 != 0:
                        raise MemoryLayoutError(f"Misaligned reg length ({len(reg)} bytes) in /{name}")
                    for a, n in struct.iter_unpack(">QQ", reg):
                        if a != 0 or n != 0:
                            nonzero_memory.append({"node": f"/{name}", "addr": a, "size": n})
            elif role == "chosen":
                for prop in ABL_CHOSEN_PROPS:
                    if prop in props:
                        abl_chosen_props.append(prop)
                raw_args = props.get("bootargs")
                if raw_args is not None:
                    text = raw_args.rstrip(b"\0").decode("latin1")
                    for marker in ABL_BOOTARGS_MARKERS:
                        if marker in text:
                            abl_bootargs_hits.append(marker)

        elif tag == FDT_PROP:
            if not stack or struct_end - pos < 8:
                raise MemoryLayoutError("Malformed FDT_PROP header")
            plen, nameoff = struct.unpack_from(">II", data, pos)
            pos += 8
            if nameoff >= size_strings:
                raise MemoryLayoutError("FDT property name offset out of bounds")
            key, _ = _read_cstr(data, off_strings + nameoff, strings_end, "property name")
            if plen > struct_end - pos:
                raise MemoryLayoutError(f"FDT property {key!r} value out of bounds")
            padded = (plen + 3) & ~3
            if padded < plen or pos + padded > struct_end:
                raise MemoryLayoutError(f"FDT property {key!r} padding out of bounds")
            val = data[pos : pos + plen]
            pos += padded

            frame = stack[-1]
            if frame is not None and frame["role"] in ("chosen", "memory", "top_child"):
                frame["props"][key] = val

        elif tag == FDT_END:
            if stack:
                raise MemoryLayoutError("Unclosed FDT nodes at FDT_END")
            saw_end = True
            break
        elif tag != FDT_NOP:
            raise MemoryLayoutError(f"Invalid FDT structure token: {tag:#x}")

    if not saw_end:
        raise MemoryLayoutError("Missing FDT_END token")

    if nonzero_memory:
        first = nonzero_memory[0]
        reasons.append(
            f"{first['node']} reg contains {len(nonzero_memory)} non-zero ABL-injected "
            f"entry/entries (first addr={first['addr']:#x}, size={first['size']:#x})"
        )
    for prop in abl_chosen_props:
        reasons.append(f"/chosen contains ABL-injected property {prop!r}")
    if abl_bootargs_hits:
        reasons.append(
            "/chosen/bootargs contains ABL-injected markers: " + ", ".join(abl_bootargs_hits)
        )

    return {
        "is_stock": not reasons,
        "totalsize": totalsize,
        "max_size": max_size,
        "nonzero_memory_count": len(nonzero_memory),
        "abl_chosen_props": abl_chosen_props,
        "abl_bootargs_markers": abl_bootargs_hits,
        "reasons": reasons,
    }


def validate_pack_dtb(blob: bytes, *, max_size: int = STOCK_DTB_MAX_SIZE) -> dict:
    """Validate that a --dtb input is a pre-ABL stock DTB, raising LiveFdtError otherwise."""
    report = inspect_pack_dtb(blob, max_size=max_size)
    if not report["is_stock"]:
        raise LiveFdtError(
            "Refusing ABL-injected live FDT as --dtb: " + "; ".join(report["reasons"])
        )
    return report


def sku_top_reservations(banks, *, mode: str) -> list[list[int]]:
    """Return explicit SKU-specific conservative top-of-RAM reservations.

    - 'auto': apply [0xafff00000, 0xb00000000) only when physical DDR matches
      SM8635 12 GiB geometry (total 12 GiB, top bank ending at 0xb00000000).
      8 GiB and other geometries return [].
    - '12g': require SM8635 12 GiB geometry and apply [0xafff00000, 0xb00000000);
      fail closed on mismatch (e.g. 8 GiB).
    - 'none': return [] (raw FDT / JSON view without the conservative top guard).
    """
    if mode not in SKU_TOP_RESERVE_MODES:
        raise MemoryLayoutError(f"Unknown sku_top_reserve mode: {mode!r}")
    if mode == "none":
        return []
    banks_sorted = sorted([list(r) for r in banks])
    if not banks_sorted:
        raise PreInjectedFdtError("Missing DDR banks")
    for pair in banks_sorted:
        if len(pair) != 2:
            raise MemoryLayoutError("Interval in banks must have length 2")
        _check_u64_interval(pair[0], pair[1], "banks")
    total_bytes = sum(b - a for a, b in banks_sorted)
    is_muyu_12g = (
        total_bytes == MUYU_12G_DRAM_SIZE
        and banks_sorted[-1][0] <= MUYU_12G_TOP_RESERVE_START
        and banks_sorted[-1][1] == MUYU_12G_TOP_RESERVE_END
    )
    if mode == "12g" and not is_muyu_12g:
        raise MemoryLayoutError(
            f"sku_top_reserve='12g' requires SM8635 12 GiB DDR ending at {MUYU_12G_TOP_RESERVE_END:#x}, "
            f"got total={total_bytes:#x} top={banks_sorted[-1][1]:#x}"
        )
    if is_muyu_12g:
        return [[MUYU_12G_TOP_RESERVE_START, MUYU_12G_TOP_RESERVE_END]]
    return []


def physical_layout(
    banks,
    hlos,
    reserved,
    *,
    board_reserved=(),
    sku_top_reserve: str,
    reject_unaligned_reserved: bool = False,
    max_banks: int = MAX_BANKS,
    max_main: int = MAX_MAIN,
    max_excluded: int = MAX_EXCLUDED,
    max_outside: int = MAX_OUTSIDE,
) -> dict:
    """Compute validated XNU/UEFI physical RAM layout from DDR banks, HLOS grants, and reservations."""
    for label, rows in (
        ("banks", banks),
        ("hlos", hlos),
        ("reserved", reserved),
        ("board_reserved", board_reserved),
    ):
        for pair in rows:
            if len(pair) != 2:
                raise MemoryLayoutError(f"Interval in {label} must have length 2")
            _check_u64_interval(pair[0], pair[1], label)

    if reject_unaligned_reserved:
        for a, b in list(reserved) + list(board_reserved):
            if (a & (PAGE - 1)) or (b & (PAGE - 1)):
                raise MemoryLayoutError(f"Page-unaligned reservation [{a:#x}, {b:#x})")

    banks_sorted = sorted([list(r) for r in banks])
    if not banks_sorted:
        raise PreInjectedFdtError("Missing DDR banks")
    if len(banks_sorted) > max_banks:
        raise MemoryLayoutError(f"DDR bank count {len(banks_sorted)} exceeds cap {max_banks}")
    for (_, b), (c, _) in zip(banks_sorted, banks_sorted[1:]):
        if b > c:
            raise MemoryLayoutError("DDR banks overlap")

    hlos_merged = merge(hlos)
    if not hlos_merged:
        raise PreInjectedFdtError("Missing ABL HLOS memory grants")
    if subtract(hlos_merged, banks_sorted):
        raise MemoryLayoutError("ABL HLOS grant extends outside physical DDR banks")

    sku_reserved = sku_top_reservations(banks_sorted, mode=sku_top_reserve)
    retained = [list(r) for r in reserved] + [list(r) for r in board_reserved] + [list(r) for r in sku_reserved]
    if any(b > U64_LIMIT - (PAGE - 1) for _, b in retained):
        raise MemoryLayoutError("Reservation page rounding overflows uint64")
    held = merge([[a & ~(PAGE - 1), (b + PAGE - 1) & ~(PAGE - 1)] for a, b in retained])

    raw_free = subtract(hlos_merged, held)
    free_candidates = []
    for a, b in raw_free:
        if a > U64_LIMIT - (PAGE - 1):
            raise MemoryLayoutError("Free interval page rounding overflows uint64")
        pa = (a + PAGE - 1) & ~(PAGE - 1)
        pb = b & ~(PAGE - 1)
        if pa < pb:
            free_candidates.append([pa, pb])
    free = merge(free_candidates)

    low: list[list[int]] = []
    high: list[list[int]] = []
    for row in free:
        if row[1] <= LOW_LIMIT:
            low.append(row)
        elif row[0] >= LOW_LIMIT:
            high.append(row)
        else:
            raise MemoryLayoutError(f"Free RAM interval straddles 4 GiB boundary: [{row[0]:#x}, {row[1]:#x})")

    if not high:
        raise MemoryLayoutError("No usable high DDR (>= 4 GiB) available")
    if len(low) > max_outside:
        raise MemoryLayoutError(f"Outside run count {len(low)} exceeds cap {max_outside}")
    if len(high) > max_main:
        raise MemoryLayoutError(f"Main run count {len(high)} exceeds cap {max_main}")
    if high[0][0] % MAIN_ALIGN != 0:
        raise MemoryLayoutError(f"First high grant {high[0][0]:#x} is not 2 MiB aligned")

    span = [high[0][0], high[-1][1]]
    excluded = subtract([span], high)
    if len(excluded) > max_excluded:
        raise MemoryLayoutError(f"Excluded hole count {len(excluded)} exceeds cap {max_excluded}")

    protected = [list(r) for r in board_reserved] + [list(r) for r in sku_reserved]
    if protected:
        leaked = subtract(low + high, protected)
        if leaked != merge(low + high):
            raise MemoryLayoutError("Board-fixed or SKU top reservation leaked into usable RAM")

    return {
        "banks": banks_sorted,
        "granted": hlos_merged,
        "reserved": subtract(hlos_merged, free),
        "main": high,
        "excluded": excluded,
        "outside": low,
        "dram_base": banks_sorted[0][0],
        "dram_size": sum(b - a for a, b in banks_sorted),
        "main_base": span[0],
        "main_span": span[1] - span[0],
        "main_usable": sum(b - a for a, b in high),
        "sku_top_reserved": sku_reserved,
        "sku_top_reserve_mode": sku_top_reserve,
    }


def extract_from_fdt(
    blob: bytes,
    *,
    board_dts: Path | None = DEFAULT_BOARD_DTS,
    board_reserved=None,
    sku_top_reserve: str,
    reject_reserved_overlap: bool = False,
    reject_unknown_reserved: bool = False,
    reject_unaligned_reserved: bool = False,
) -> tuple[dict, dict, dict]:
    """Parse an FDT blob and compute (json_compat_map, layout, diagnostics)."""
    parsed = parse_fdt(blob)
    if reject_reserved_overlap and parsed["reserved_overlaps"]:
        raise MemoryLayoutError(
            f"Overlapping static /reserved-memory regions detected: {len(parsed['reserved_overlaps'])}"
        )
    if reject_unknown_reserved and parsed["reserved_unknown"]:
        raise MemoryLayoutError(
            f"Unrecognized /reserved-memory nodes without reg or size: {parsed['reserved_unknown']}"
        )

    if board_reserved is None:
        if board_dts is not None:
            _, board_reserved = load_board_reserved(board_dts)
        else:
            board_reserved = ()

    layout = physical_layout(
        parsed["banks"],
        parsed["hlos"],
        parsed["retained"],
        board_reserved=board_reserved,
        sku_top_reserve=sku_top_reserve,
        reject_unaligned_reserved=reject_unaligned_reserved,
    )
    compat = {k: layout[k] for k in ("banks", "granted", "reserved")}
    return compat, layout, parsed


def load_json_layout(
    path: Path,
    *,
    board_dts: Path | None = DEFAULT_BOARD_DTS,
    board_reserved=None,
    sku_top_reserve: str,
    reject_unaligned_reserved: bool = False,
) -> tuple[dict, dict]:
    """Load and validate an existing muyu-memory.json document.

    Callers must specify ``sku_top_reserve`` explicitly: use ``'none'`` to read
    reference files verbatim without injecting policy reservations, or ``'auto'`` /
    ``'12g'`` to apply the conservative SM8635 12 GiB top-of-DRAM guard.
    """
    record = json.loads(Path(path).read_text(encoding="utf-8"))
    for key in ("banks", "granted", "reserved"):
        if key not in record:
            raise MemoryLayoutError(f"Memory map JSON missing required key: {key!r}")
    if board_reserved is None:
        if board_dts is not None:
            _, board_reserved = load_board_reserved(board_dts)
        else:
            board_reserved = ()
    layout = physical_layout(
        record["banks"],
        record["granted"],
        record["reserved"],
        board_reserved=board_reserved,
        sku_top_reserve=sku_top_reserve,
        reject_unaligned_reserved=reject_unaligned_reserved,
    )
    compat = {k: layout[k] for k in ("banks", "granted", "reserved")}
    return compat, layout


def plan_fd_map(
    layout: dict,
    base_regions: list[dict],
    ramoops_range: list[int] | tuple[int, int],
    *,
    max_rows: int = MAX_FD_ROWS,
) -> tuple[list[dict], list[list[int]]]:
    """Plan dynamic UEFI MemoryMapLib rows and outside-eligible runs.

    Unlike erhai's unconditional Ramoops append, muyu verifies whether an existing
    reserved + uncached base row (such as FD_Reserved) already covers ramoops, and
    rejects conflicting partial or cached coverage.
    """
    ra, rb = int(ramoops_range[0]), int(ramoops_range[1])
    _check_u64_interval(ra, rb, "ramoops")

    low = layout["outside"]
    covered: list[list[int]] = []
    fixed: list[list[int]] = []
    entries: list[dict] = []
    dxe_heap_mapped = False

    for reg in base_regions:
        name = reg["name"]
        a = int(reg["start"])
        b = int(reg["end"])
        kind = reg["kind"]  # "DXE_Heap" | "SplitBoot" | "Fixed" | "Usable"
        uncached = bool(reg.get("uncached", False))
        _check_u64_interval(a, b, f"base_region:{name}")
        if kind not in ("DXE_Heap", "SplitBoot", "Fixed", "Usable"):
            raise MemoryLayoutError(f"Unknown base region kind {kind!r} for {name}")

        spans = intersection(low, a, b)
        if not spans:
            entries.append({"name": name, "start": a, "end": b, "kind": kind, "uncached": uncached})
            continue

        covered.extend(spans)
        if kind == "DXE_Heap":
            dxe_heap_mapped = True
            for i, (x, y) in enumerate(spans):
                entries.append(
                    {"name": name if i == 0 else f"{name}{i}", "start": x, "end": y, "kind": "Usable", "uncached": False}
                )
        elif kind == "SplitBoot":
            for i, (x, y) in enumerate(subtract([[a, b]], spans)):
                entries.append(
                    {"name": f"{name}Held{i}", "start": x, "end": y, "kind": "Fixed", "uncached": uncached}
                )
            for i, (x, y) in enumerate(spans):
                entries.append(
                    {"name": f"{name}Boot{i}", "start": x, "end": y, "kind": "Usable", "uncached": False}
                )
        else:
            entries.append({"name": name, "start": a, "end": b, "kind": kind, "uncached": uncached})
            if kind == "Fixed":
                fixed.extend(spans)

    if not dxe_heap_mapped:
        raise MemoryLayoutError("DXE_Heap has no overlap with ABL-granted low RAM")

    for i, (a, b) in enumerate(subtract(low, covered)):
        entries.append({"name": f"ABL_Boot{i}", "start": a, "end": b, "kind": "Usable", "uncached": False})
    for i, (a, b) in enumerate(layout["main"]):
        entries.append(
            {"name": "XNU_RAM" if i == 0 else f"XNU_RAM{i}", "start": a, "end": b, "kind": "Usable", "uncached": False}
        )

    # Check ramoops coverage or conflict before appending (prevents duplicate FD_Reserved overlap).
    ramoops_covered = False
    for row in entries:
        ea, eb = row["start"], row["end"]
        if ra < eb and rb > ea:
            if not (ra >= ea and rb <= eb and row["kind"] == "Fixed" and row["uncached"]):
                raise MemoryLayoutError(
                    f"Ramoops [{ra:#x}, {rb:#x}) conflicts with {row['name']} "
                    f"[{ea:#x}, {eb:#x}) (kind={row['kind']}, uncached={row['uncached']})"
                )
            ramoops_covered = True
            break
    if not ramoops_covered:
        entries.append({"name": "Ramoops", "start": ra, "end": rb, "kind": "Fixed", "uncached": True})

    if len(entries) > max_rows:
        raise MemoryLayoutError(f"Planned FD row count {len(entries)} exceeds cap {max_rows}")

    # Enforce SEC ValidateMemoryMap non-overlap invariant on all DDR rows (>= 0x80000000).
    ddr_rows = sorted((r["start"], r["end"], r["name"]) for r in entries if r["start"] >= 0x80000000)
    for (a, b, na), (c, _d, nc) in zip(ddr_rows, ddr_rows[1:]):
        if b > c:
            raise MemoryLayoutError(f"DDR row overlap: {na} [..{b:#x}) overlaps {nc} [{c:#x}..)")

    return entries, subtract(low, fixed)


def chosen_memory_properties(layout: dict) -> dict[str, bytes]:
    """Build exact binary values for ADT /chosen dynamic memory properties."""
    if len(layout["outside"]) > MAX_OUTSIDE:
        raise MemoryLayoutError("Too many outside runs for pinned XNU contract")
    pack_u64 = lambda n: struct.pack("<Q", n)
    pack_runs = lambda rows: b"".join(struct.pack("<QQ", a, b - a) for a, b in rows)
    return {
        "dram-base": pack_u64(layout["dram_base"]),
        "dram-size": pack_u64(layout["dram_size"]),
        "darwinboot-dram-banks": pack_runs(layout["banks"]),
        "darwinboot-memory-size": pack_u64(layout["main_span"]),
        "darwinboot-memory-excluded": pack_runs(layout["excluded"]),
        "darwinboot-memory-outside": pack_runs(layout["outside"]).ljust(MAX_OUTSIDE * 16, b"\0"),
    }


def update_adt_chosen(blob: bytes, layout: dict) -> bytes:
    """Update only /chosen memory properties in a Darwin ADT blob."""
    patches = chosen_memory_properties(layout)

    def visit(off: int, depth: int) -> tuple[bytes, int]:
        if off + 8 > len(blob):
            raise MemoryLayoutError("Truncated ADT node header")
        count, children = struct.unpack_from("<II", blob, off)
        off += 8
        props: list[tuple[bytes, bytes]] = []
        for _ in range(count):
            if off + 36 > len(blob):
                raise MemoryLayoutError("Truncated ADT property header")
            raw_name, length = struct.unpack_from("<32sI", blob, off)
            off += 36
            padded = (length + 3) & ~3
            if off + padded > len(blob):
                raise MemoryLayoutError("Truncated ADT property payload")
            props.append((raw_name.rstrip(b"\0"), blob[off : off + length]))
            off += padded
        if depth == 1 and dict(props).get(b"name", b"").rstrip(b"\0") == b"chosen":
            props = [(k, v) for k, v in props if k.decode("ascii") not in patches]
            props += [(k.encode("ascii"), v) for k, v in patches.items()]
        out = [struct.pack("<II", len(props), children)]
        for k, v in props:
            if len(k) >= 32:
                raise MemoryLayoutError(f"ADT property name too long: {k!r}")
            out.extend([struct.pack("<32sI", k, len(v)), v, bytes(-len(v) % 4)])
        for _ in range(children):
            child_bytes, off = visit(off, depth + 1)
            out.append(child_bytes)
        return b"".join(out), off

    result, end = visit(0, 0)
    if end != len(blob):
        raise MemoryLayoutError(f"Invalid ADT length: consumed {end} of {len(blob)} bytes")
    return result


def extract_boot_bundle_tree(blob: bytes) -> bytes:
    """Extract the Darwin ADT bytes from a BOOT.BIN bundle or an ANDROID! boot.img."""
    data = memoryview(blob)
    if len(data) >= 8 and bytes(data[:8]) == b"ANDROID!":
        # Locate embedded <4I1024s> + MH_FILESET payload (mirrors image/trust_gate.py:payload).
        raw = bytes(data)
        start = 0
        found_off = None
        while True:
            pos = raw.find(b"\xcf\xfa\xed\xfe", start)
            if pos < 0:
                break
            if pos >= 1040 and pos + 16 <= len(raw) and struct.unpack_from("<I", raw, pos + 12)[0] == 12:
                sizes = struct.unpack_from("<4I", raw, pos - 1040)
                if all(sizes) and pos - 1040 + 1040 + sum(sizes) <= len(raw):
                    found_off = pos - 1040
                    break
            start = pos + 4
        if found_off is None:
            raise MemoryLayoutError("Boot image contains no valid embedded Darwin boot bundle")
        data = data[found_off:]

    if len(data) < 1040:
        raise MemoryLayoutError(f"Boot bundle truncated: {len(data)} < 1040 bytes")
    kc_len, tree_len, seed_len, trust_len = struct.unpack_from("<4I", data, 0)
    total = 1040 + kc_len + tree_len + seed_len + trust_len
    if kc_len == 0 or tree_len == 0:
        raise MemoryLayoutError(f"Boot bundle missing kernel or ADT: kc={kc_len} tree={tree_len}")
    if bytes(data[:8]) != b"ANDROID!" and total != len(data):
        if not blob.startswith(b"ANDROID!") and total != len(data):
            raise MemoryLayoutError(f"Boot bundle length mismatch: header={total} file={len(data)}")
    if total > len(data):
        raise MemoryLayoutError(f"Boot bundle truncated: header={total} available={len(data)}")
    tree_start = 1040 + kc_len
    return bytes(data[tree_start : tree_start + tree_len])


def read_adt_chosen(blob: bytes) -> dict[str, bytes]:
    """Parse and validate a Darwin ADT blob and return /device-tree/chosen properties."""
    chosen_props: dict[str, bytes] | None = None

    def visit(off: int, depth: int, parent_is_root: bool) -> int:
        nonlocal chosen_props
        if depth > 64 or off + 8 > len(blob):
            raise MemoryLayoutError("Invalid or truncated ADT node")
        count, children = struct.unpack_from("<II", blob, off)
        off += 8
        if count > (len(blob) - off) // 36:
            raise MemoryLayoutError("ADT property count exceeds remaining bytes")
        props: dict[str, bytes] = {}
        for _ in range(count):
            if off + 36 > len(blob):
                raise MemoryLayoutError("Truncated ADT property header")
            raw_name, length = struct.unpack_from("<32sI", blob, off)
            off += 36
            nul = raw_name.find(b"\0")
            if nul <= 0:
                raise MemoryLayoutError("ADT property name missing NUL terminator or empty")
            try:
                key = raw_name[:nul].decode("ascii")
            except UnicodeDecodeError as exc:
                raise MemoryLayoutError("Non-ASCII ADT property name") from exc
            padded = (length + 3) & ~3
            if length > len(blob) - off or padded > len(blob) - off:
                raise MemoryLayoutError(f"Truncated ADT property {key!r}")
            if key in props:
                raise MemoryLayoutError(f"Duplicate ADT property {key!r}")
            props[key] = blob[off : off + length]
            off += padded
        node_name = props.get("name", b"").rstrip(b"\0")
        is_root = depth == 0
        if depth == 1 and parent_is_root and node_name == b"chosen":
            if chosen_props is not None:
                raise MemoryLayoutError("Duplicate /chosen node in ADT")
            chosen_props = props
        if children > (len(blob) - off) // 8:
            raise MemoryLayoutError("ADT child count exceeds remaining bytes")
        for _ in range(children):
            off = visit(off, depth + 1, is_root)
        return off

    end = visit(0, 0, False)
    if end != len(blob):
        raise MemoryLayoutError(f"Invalid ADT length: consumed {end} of {len(blob)} bytes")
    if chosen_props is None:
        raise MemoryLayoutError("ADT missing /chosen node")
    return chosen_props


def _fmt_u64_runs(raw: bytes) -> str:
    if len(raw) % 16 != 0:
        return f"<misaligned {len(raw)}B>"
    runs = [(hex(a), hex(a + s)) for a, s in struct.iter_unpack("<QQ", raw) if s]
    return repr(runs)


def verify_boot_bundle_memory(bundle_bytes: bytes, expected_layout: dict) -> dict:
    """Offline check mirroring DarwinLoader.c (421-429 / pre-dynamic 265-273) & MuyuMemoryHandoff.c.

    Verifies that a packed BOOT.BIN (or ANDROID! boot.img) /chosen memory map
    (darwinboot-memory-size, darwinboot-dram-banks, darwinboot-memory-excluded,
    darwinboot-memory-outside, and optional dram-base/dram-size) matches the
    loader's FDT-derived window layout bit-for-bit.
    """
    tree = extract_boot_bundle_tree(bundle_bytes)
    chosen = read_adt_chosen(tree)
    expected = chosen_memory_properties(expected_layout)
    mismatches: list[str] = []

    msize_raw = chosen.get("darwinboot-memory-size")
    if msize_raw is None or len(msize_raw) != 8:
        mismatches.append(f"darwinboot-memory-size missing or invalid length ({len(msize_raw) if msize_raw is not None else 'missing'})")
    else:
        msize = struct.unpack("<Q", msize_raw)[0]
        if msize < WINDOW_SIZE_MIN or msize > WINDOW_SIZE_MAX or (msize & (PAGE - 1)):
            mismatches.append(f"darwinboot-memory-size {msize:#x} violates WindowSize contract")
        if msize != expected_layout["main_span"]:
            mismatches.append(
                f"darwinboot-memory-size mismatch: bundle={msize:#x} expected={expected_layout['main_span']:#x}"
            )

    for opt_key, expected_val in (
        ("dram-base", expected_layout["dram_base"]),
        ("dram-size", expected_layout["dram_size"]),
    ):
        raw = chosen.get(opt_key)
        if raw is not None:
            if len(raw) != 8:
                mismatches.append(f"{opt_key} invalid length ({len(raw)} bytes)")
            else:
                got = struct.unpack("<Q", raw)[0]
                if got != expected_val:
                    mismatches.append(f"{opt_key} mismatch: bundle={got:#x} expected={expected_val:#x}")

    for key in ("darwinboot-dram-banks", "darwinboot-memory-excluded", "darwinboot-memory-outside"):
        got_raw = chosen.get(key)
        exp_raw = expected[key]
        if got_raw is None:
            mismatches.append(f"{key} missing from /chosen")
        elif got_raw != exp_raw:
            if key == "darwinboot-memory-outside" and len(got_raw) != len(exp_raw):
                mismatches.append(f"{key} length mismatch: bundle={len(got_raw)} expected={len(exp_raw)}")
            else:
                mismatches.append(
                    f"{key} mismatch: bundle={_fmt_u64_runs(got_raw)} expected={_fmt_u64_runs(exp_raw)}"
                )

    if mismatches:
        raise LayoutMismatchError("Boot bundle /chosen memory map mismatch: " + "; ".join(mismatches))

    return {
        "verified": True,
        "dram_base": hex(expected_layout["dram_base"]),
        "dram_size": hex(expected_layout["dram_size"]),
        "main_base": hex(expected_layout["main_base"]),
        "main_span": hex(expected_layout["main_span"]),
        "bank_count": len(expected_layout["banks"]),
        "excluded_count": len(expected_layout["excluded"]),
        "outside_count": len(expected_layout["outside"]),
        "sku_top_reserved": [[hex(a), hex(b)] for a, b in expected_layout.get("sku_top_reserved", ())],
    }


def summarize_layout(layout: dict, parsed: dict | None = None) -> dict:
    """Return a privacy-safe structural summary (no raw device IDs or vendor strings)."""
    summary = {
        "bank_count": len(layout["banks"]),
        "dram_total_bytes": layout["dram_size"],
        "dram_total_gib": round(layout["dram_size"] / (1 << 30), 3),
        "granted_count": len(layout["granted"]),
        "granted_bytes": sum(b - a for a, b in layout["granted"]),
        "reserved_count": len(layout["reserved"]),
        "reserved_bytes": sum(b - a for a, b in layout["reserved"]),
        "main_count": len(layout["main"]),
        "main_base": hex(layout["main_base"]),
        "main_top": hex(layout["main_base"] + layout["main_span"]),
        "main_span_bytes": layout["main_span"],
        "main_usable_bytes": layout["main_usable"],
        "excluded_count": len(layout["excluded"]),
        "excluded_bytes": sum(b - a for a, b in layout["excluded"]),
        "outside_count": len(layout["outside"]),
        "outside_bytes": sum(b - a for a, b in layout["outside"]),
        "sku_top_reserve_mode": layout.get("sku_top_reserve_mode", "none"),
        "sku_top_reserved": [[hex(a), hex(b)] for a, b in layout.get("sku_top_reserved", ())],
    }
    if parsed is not None:
        kind_counts = {"no-map": 0, "reusable": 0, "static-other": 0}
        for entry in parsed["reserved_static"]:
            kind_counts[entry["kind"]] += 1
        summary["fdt_totalsize"] = parsed["header"]["totalsize"]
        summary["fdt_version"] = parsed["header"]["version"]
        summary["memreserve_count"] = len(parsed["memreserve"])
        summary["reserved_static_counts"] = kind_counts
        summary["reserved_dynamic_count"] = len(parsed["reserved_dynamic"])
        summary["reserved_disabled_count"] = parsed["reserved_disabled"]
        summary["reserved_unknown_count"] = len(parsed["reserved_unknown"])
        summary["reserved_overlap_count"] = len(parsed["reserved_overlaps"])
        summary["zero_len_entries"] = parsed["zero_len_entries"]
    return summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument("--fdt", type=Path, help="Path to live flattened device tree (.dtb)")
    src.add_argument("--json", dest="json_path", type=Path, help="Path to existing muyu-memory.json")
    src.add_argument("--render-board-header", action="store_true", help="Print MuyuBoardReserved.h from board DTS")

    parser.add_argument("--board-dts", type=Path, default=DEFAULT_BOARD_DTS)
    parser.add_argument("--no-board-reserved", action="store_true", help="Do not merge boards/muyu/muyu.dts reservations")
    parser.add_argument(
        "--sku-top-reserve",
        choices=SKU_TOP_RESERVE_MODES,
        default="auto",
        help="Conservative 12 GiB top 1 MiB (0xafff00000..0xb00000000) policy: auto (12 GiB only, default), none (raw FDT/JSON), or 12g (require 12 GiB)",
    )
    parser.add_argument("--check", action="store_true", help="Read-only validation mode (never writes files)")
    parser.add_argument("--check-stock-dtb", action="store_true", help="Reject ABL-injected live FDTs when checking --fdt as a pack --dtb input")
    parser.add_argument("--compare-json", type=Path, help="Read-only comparison against an existing JSON map")
    parser.add_argument("--verify-bundle", type=Path, help="Verify BOOT.BIN or boot.img /chosen memory map against FDT/JSON layout")
    parser.add_argument("--output", type=Path, help="Write JSON-compatible map (ignored/disallowed with --check)")
    parser.add_argument("--format", choices=("json", "summary"), default="summary")
    parser.add_argument("--reject-reserved-overlap", action="store_true")
    parser.add_argument("--reject-unknown-reserved", action="store_true")
    parser.add_argument("--reject-unaligned-reserved", action="store_true")
    args = parser.parse_args(argv)

    if args.check and args.output is not None:
        parser.error("--check is read-only and cannot be combined with --output")
    if args.verify_bundle is not None and args.output is not None:
        parser.error("--verify-bundle is read-only and cannot be combined with --output")
    if args.verify_bundle is not None and args.render_board_header:
        parser.error("--verify-bundle requires --fdt or --json")
    if args.check_stock_dtb and args.fdt is None:
        parser.error("--check-stock-dtb requires --fdt")

    board_dts = None if args.no_board_reserved else args.board_dts

    try:
        if args.render_board_header:
            if args.output is not None:
                parser.error("--render-board-header writes to stdout only")
            sys.stdout.write(render_board_reserved_header(args.board_dts))
            return 0

        if args.check_stock_dtb:
            report = validate_pack_dtb(args.fdt.read_bytes())
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0

        parsed = None
        if args.fdt is not None:
            # CLI owns the default --sku-top-reserve='auto' (12 GiB top guard on 12 GiB DDR only).
            compat, layout, parsed = extract_from_fdt(
                args.fdt.read_bytes(),
                board_dts=board_dts,
                sku_top_reserve=args.sku_top_reserve,
                reject_reserved_overlap=args.reject_reserved_overlap,
                reject_unknown_reserved=args.reject_unknown_reserved,
                reject_unaligned_reserved=args.reject_unaligned_reserved,
            )
        else:
            # CLI owns the default --sku-top-reserve='auto' (override with 'none' for raw JSON view).
            compat, layout = load_json_layout(
                args.json_path,
                board_dts=board_dts,
                sku_top_reserve=args.sku_top_reserve,
                reject_unaligned_reserved=args.reject_unaligned_reserved,
            )

        if args.verify_bundle is not None:
            report = verify_boot_bundle_memory(args.verify_bundle.read_bytes(), layout)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0

        if args.compare_json is not None:
            # Always load the reference JSON verbatim (sku_top_reserve="none") so
            # --compare-json never hides a missing 0xafff00000..0xb00000000 entry on disk.
            ref_compat, ref_layout = load_json_layout(
                args.compare_json,
                board_dts=board_dts,
                sku_top_reserve="none",
            )
            diffs = [
                key
                for key in ("banks", "granted", "reserved", "main", "excluded", "outside")
                if layout[key] != ref_layout[key]
            ]
            only_in_layout = subtract(layout["reserved"], ref_layout["reserved"])
            only_in_ref = subtract(ref_layout["reserved"], layout["reserved"])
            sku_resv = merge(layout.get("sku_top_reserved", ()))
            explained_by_sku_top = bool(
                diffs
                and sku_resv
                and set(diffs).issubset({"reserved", "main"})
                and only_in_layout == sku_resv
                and not only_in_ref
                and subtract(ref_layout["main"], layout["main"]) == sku_resv
                and not subtract(layout["main"], ref_layout["main"])
            )
            report = {
                "match": not diffs and compat == ref_compat,
                "diff_fields": diffs,
                "sku_top_reserve_mode": layout.get("sku_top_reserve_mode", "none"),
                "sku_top_reserved": [[hex(a), hex(b)] for a, b in sku_resv],
                "diff_only_in_layout_reserved": [[hex(a), hex(b)] for a, b in only_in_layout],
                "diff_only_in_ref_reserved": [[hex(a), hex(b)] for a, b in only_in_ref],
                "explained_by_sku_top_reserve": explained_by_sku_top,
                "summary": summarize_layout(layout, parsed),
            }
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0 if report["match"] else 1

        if args.output is not None:
            src_path = (args.fdt or args.json_path).resolve()
            out_path = args.output.resolve()
            if out_path == src_path:
                parser.error("Refusing to overwrite input file in place")
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(json.dumps(compat, indent=2) + "\n", encoding="utf-8")

        if args.format == "json":
            print(json.dumps(compat, indent=2))
        else:
            print(json.dumps(summarize_layout(layout, parsed), indent=2, sort_keys=True))
        return 0
    except (MemoryLayoutError, OSError, json.JSONDecodeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
