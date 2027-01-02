#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Purely synthetic host oracle tests for tools/muyu_memory_dynamic.py (8 GB / 12 GB).

All FDT blobs, JSON maps, and ADT trees are synthesized in memory with generic
test geometry; no real device DTB, memory map, serial number, or vendor dump is
embedded in or read by this test suite.
"""
from __future__ import annotations

import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
DYNAMIC_PATH = REPO / "tools/muyu_memory_dynamic.py"
STATIC_PATH = REPO / "tools/muyu-memory.py"
BOARD_DTS = REPO / "boards/muyu/muyu.dts"

DYN = runpy.run_path(str(DYNAMIC_PATH))
STATIC = runpy.run_path(str(STATIC_PATH))
MemoryLayoutError = DYN["MemoryLayoutError"]

# Synthetic board reservations for isolated generic tests (not tied to a real device dump).
SYN_BOARD_RESERVED = [
    [0x80000000, 0x80800000],
    [0xE4000000, 0xE6000000],
    [0xFF800000, 0xFFB00000],
    [0xA7000000, 0xA7100000],
]
SYN_RAMOOPS = [0xA7000000, 0xA7100000]


def u32(val: int) -> bytes:
    return struct.pack(">I", val)


def reg_pairs(*pairs: tuple[int, int]) -> bytes:
    return b"".join(struct.pack(">QQ", a, n) for a, n in pairs)


def build_fdt(
    root_node: tuple[str, list[tuple[str, bytes]], list],
    *,
    mem_reserves: tuple[tuple[int, int], ...] = (),
    magic: int = 0xD00DFEED,
    version: int = 17,
    last_comp_version: int = 16,
    include_end_token: bool = True,
    terminate_rsvmap: bool = True,
) -> bytes:
    """Synthesize a big-endian FDT blob from (name, [(prop, bytes)], [children])."""
    strings = bytearray()
    cache: dict[str, int] = {}

    def intern(key: str) -> int:
        if key not in cache:
            cache[key] = len(strings)
            strings.extend(key.encode("ascii") + b"\0")
        return cache[key]

    struct_buf = bytearray()

    def emit(node) -> None:
        name, props, children = node
        struct_buf.extend(struct.pack(">I", 1))
        raw = name.encode("ascii") + b"\0"
        struct_buf.extend(raw + bytes(-len(raw) % 4))
        for k, v in props:
            struct_buf.extend(struct.pack(">III", 3, len(v), intern(k)))
            struct_buf.extend(v + bytes(-len(v) % 4))
        for child in children:
            emit(child)
        struct_buf.extend(struct.pack(">I", 2))

    emit(root_node)
    if include_end_token:
        struct_buf.extend(struct.pack(">I", 9))

    rsv_buf = bytearray()
    for a, n in mem_reserves:
        rsv_buf.extend(struct.pack(">QQ", a, n))
    if terminate_rsvmap:
        rsv_buf.extend(struct.pack(">QQ", 0, 0))

    off_rsv = 40
    off_struct = off_rsv + len(rsv_buf)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        magic,
        totalsize,
        off_struct,
        off_strings,
        off_rsv,
        version,
        last_comp_version,
        0,
        len(strings),
        len(struct_buf),
    )
    return bytes(hdr + rsv_buf + struct_buf + strings)


def make_adt_node(props: list[tuple[str, bytes]], children: list[bytes] = ()) -> bytes:
    out = [struct.pack("<II", len(props), len(children))]
    for k, v in props:
        out.append(struct.pack("<32sI", k.encode("ascii"), len(v)))
        out.append(v)
        out.append(bytes(-len(v) % 4))
    out.extend(children)
    return b"".join(out)


def parse_adt(blob: bytes) -> dict[str, dict[str, bytes]]:
    found: dict[str, dict[str, bytes]] = {}

    def walk(off: int, path: list[str]) -> int:
        nprops, nchild = struct.unpack_from("<II", blob, off)
        off += 8
        props: dict[str, bytes] = {}
        for _ in range(nprops):
            raw_name, length = struct.unpack_from("<32sI", blob, off)
            props[raw_name.rstrip(b"\0").decode("ascii")] = blob[off + 36 : off + 36 + length]
            off += 36 + ((length + 3) & ~3)
        name = props.get("name", b"").rstrip(b"\0").decode("ascii")
        cur = path + [name]
        found["/".join(cur)] = props
        for _ in range(nchild):
            off = walk(off, cur)
        return off

    end = walk(0, [])
    if end != len(blob):
        raise AssertionError(f"ADT consumed {end} != {len(blob)}")
    return found


def make_synthetic_8g_fdt() -> bytes:
    """Synthetic 8 GiB layout: 2 DDR banks (2 GiB low + 6 GiB high), 2 high holes."""
    return build_fdt(
        (
            "",
            [("#address-cells", u32(2)), ("#size-cells", u32(2))],
            [
                (
                    "ddr-regions",
                    [
                        ("region0", reg_pairs((0x80000000, 0x80000000)) + b"\x11" * 24),
                        ("region1", reg_pairs((0x880000000, 0x180000000)) + b"\x22" * 24),
                        ("ignored-prop", b"meta\0"),
                    ],
                    [],
                ),
                # Put reg before device_type and status to test property-order independence.
                (
                    "memory",
                    [
                        (
                            "reg",
                            reg_pairs(
                                (0x81600800, 0x00400000),
                                (0x82000000, 0x06000000),
                                (0xA6000000, 0x59000000),
                                (0xFFB00000, 0x00500000),
                                (0x0, 0x0),  # zero-length placeholder tuple
                                (0x880000000, 0x030000000),
                                (0x8B0400000, 0x00B000000),
                                (0x8C0000000, 0x140000000),
                            ),
                        ),
                        ("device_type", b"memory\0"),
                        ("status", b"okay\0"),
                    ],
                    [],
                ),
                (
                    "memory@disabled",
                    [
                        ("device_type", b"memory\0"),
                        ("status", b"disabled\0"),
                        ("reg", reg_pairs((0x1000000000, 0x40000000))),
                    ],
                    [],
                ),
                (
                    "reserved-memory",
                    [("#address-cells", u32(2)), ("#size-cells", u32(2))],
                    [
                        ("unaligned_log@81600000", [("reg", reg_pairs((0x81600000, 0x800))), ("no-map", b"")], []),
                        ("cma_fixed@83000000", [("reg", reg_pairs((0x83000000, 0x1000000))), ("reusable", b"")], []),
                        ("ramoops_region", [("reg", reg_pairs((0xA7000000, 0x400000)))], []),
                        ("splash_region", [("reg", reg_pairs((0xE4000000, 0x2000000)))], []),
                        ("dyn_cma_region", [("size", reg_pairs((0, 0x2000000))[8:]), ("reusable", b"")], []),
                        ("zero_reg_region", [("reg", reg_pairs((0x0, 0x0)))], []),
                        (
                            "disabled_rsv@8b0400000",
                            [("reg", reg_pairs((0x8B0400000, 0x1000000))), ("status", b"disabled\0")],
                            [],
                        ),
                    ],
                ),
            ],
        ),
        mem_reserves=((0x81700000, 0x10000),),
    )


def make_synthetic_12g_fdt(*, include_top_guard: bool = True) -> bytes:
    """Synthetic 12 GiB layout: 3 DDR banks (2 + 4 + 6 GiB), shifted high hole + optional top carveout."""
    resv = [
        ("unaligned_log@81600000", [("reg", reg_pairs((0x81600000, 0x800))), ("no-map", b"")], []),
        ("cma_fixed@83000000", [("reg", reg_pairs((0x83000000, 0x1000000))), ("reusable", b"")], []),
        ("ramoops_region", [("reg", reg_pairs((0xA7000000, 0x400000)))], []),
        ("splash_region", [("reg", reg_pairs((0xE4000000, 0x2000000)))], []),
    ]
    if include_top_guard:
        resv.append(("top_guard@afff00000", [("reg", reg_pairs((0xAFFF00000, 0x100000))), ("no-map", b"")], []))
    return build_fdt(
        (
            "",
            [("#address-cells", u32(2)), ("#size-cells", u32(2))],
            [
                (
                    "ddr-regions",
                    [
                        ("region0", reg_pairs((0x80000000, 0x80000000))),
                        ("region1", reg_pairs((0x880000000, 0x100000000))),
                        ("region2", reg_pairs((0x980000000, 0x180000000))),
                    ],
                    [],
                ),
                (
                    "memory@0",
                    [
                        ("device_type", b"memory\0"),
                        ("status", b"ok\0"),
                        (
                            "reg",
                            reg_pairs(
                                (0x81600800, 0x00400000),
                                (0x82000000, 0x06000000),
                                (0xA6000000, 0x59000000),
                                (0xFFB00000, 0x00500000),
                                (0x880000000, 0x02F800000),
                                (0x8B0000000, 0x007E00000),  # Hole 1 starts at 0x8b7e00000 (inside 8G usable!)
                                (0x8B8000000, 0x002000000),
                                (0x8C0000000, 0x240000000),
                            ),
                        ),
                    ],
                    [],
                ),
                (
                    "reserved-memory",
                    [("#address-cells", u32(2)), ("#size-cells", u32(2))],
                    resv,
                ),
            ],
        ),
        mem_reserves=((0x81700000, 0x10000),),
    )


def make_base_fdt_for_negative(
    *,
    root_cells=(2, 2),
    resv_cells=(2, 2),
    ddr_props=None,
    mem_nodes=None,
    resv_children=(),
    include_ddr=True,
    include_resv=True,
    extra_children=(),
    mem_reserves=(),
) -> bytes:
    children = []
    if include_ddr:
        props = ddr_props if ddr_props is not None else [
            ("region0", reg_pairs((0x80000000, 0x80000000))),
            ("region1", reg_pairs((0x880000000, 0x180000000))),
        ]
        children.append(("ddr-regions", props, []))
    if mem_nodes is None:
        mem_nodes = [
            (
                "memory",
                [
                    ("device_type", b"memory\0"),
                    ("reg", reg_pairs((0x80000000, 0x80000000), (0x880000000, 0x180000000))),
                ],
                [],
            )
        ]
    children.extend(mem_nodes)
    if include_resv:
        children.append(
            (
                "reserved-memory",
                [("#address-cells", u32(resv_cells[0])), ("#size-cells", u32(resv_cells[1]))],
                list(resv_children),
            )
        )
    children.extend(extra_children)
    return build_fdt(
        ("", [("#address-cells", u32(root_cells[0])), ("#size-cells", u32(root_cells[1]))], children),
        mem_reserves=mem_reserves,
    )


class MuyuDynamicMemoryOracleTest(unittest.TestCase):
    def test_synthetic_8g_layout_and_classification(self) -> None:
        compat, layout, parsed = DYN["extract_from_fdt"](
            make_synthetic_8g_fdt(),
            board_dts=None,
            board_reserved=SYN_BOARD_RESERVED,
            sku_top_reserve="auto",
            reject_reserved_overlap=True,
            reject_unknown_reserved=True,
        )
        self.assertEqual(set(compat.keys()), {"banks", "granted", "reserved"})
        self.assertEqual(len(layout["banks"]), 2)
        self.assertEqual(layout["dram_size"], 8 * (1 << 30))
        self.assertEqual(layout["main_base"], 0x880000000)
        self.assertEqual(layout["main_base"] + layout["main_span"], 0xA00000000)
        self.assertEqual(
            layout["excluded"],
            [[0x8B0000000, 0x8B0400000], [0x8BB400000, 0x8C0000000]],
        )
        # Unaligned 2 KiB reservation rounds outward to 4 KiB page boundary.
        self.assertIn([0x81600800, 0x81601000], layout["reserved"])
        # Static reusable, no-map, and static-other are ALL conservatively retained.
        self.assertIn([0x83000000, 0x84000000], layout["reserved"])
        self.assertIn([0xA7000000, 0xA7400000], layout["reserved"])
        self.assertIn([0xE4000000, 0xE6000000], layout["reserved"])
        # /memreserve/ is retained.
        self.assertIn([0x81700000, 0x81710000], layout["reserved"])
        # Disabled reservation node is ignored (0x8b0400000 stays in main).
        self.assertTrue(any(a == 0x8B0400000 and b == 0x8BB400000 for a, b in layout["main"]))
        # Dynamic size-only node is counted, not subtracted.
        self.assertEqual(len(parsed["reserved_dynamic"]), 1)
        self.assertEqual(parsed["reserved_disabled"], 1)
        self.assertEqual(parsed["zero_len_entries"]["memory"], 1)
        self.assertEqual(parsed["zero_len_entries"]["reserved_static"], 1)

    def test_synthetic_12g_layout_and_hole_shift_safety(self) -> None:
        _, l8, _ = DYN["extract_from_fdt"](
            make_synthetic_8g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        _, l12, _ = DYN["extract_from_fdt"](
            make_synthetic_12g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        self.assertEqual(len(l12["banks"]), 3)
        self.assertEqual(l12["dram_size"], 12 * (1 << 30))
        self.assertEqual(l12["main_base"], 0x880000000)
        self.assertEqual(l12["main_base"] + l12["main_span"], 0xAFFF00000)
        # Verify synthetic cross-SKU hazard: 8G main overlaps 12G non-granted hole [0x8b7e00000, 0x8b8000000).
        hole_12g = [[0x8B7E00000, 0x8B8000000]]
        self.assertEqual(DYN["subtract"](hole_12g, l8["main"]), [], "8G map covers 12G hole")
        self.assertEqual(DYN["subtract"](hole_12g, l12["main"]), hole_12g, "12G dynamic map excludes 12G hole")

    def test_board_dts_brace_matching_loads_all_five_regions(self) -> None:
        ramoops, regions = DYN["load_board_reserved"](BOARD_DTS)
        self.assertEqual(len(regions), 5)
        self.assertEqual(ramoops, [0xA7000000, 0xA7100000])
        self.assertIn([0xA7000000, 0xA7100000], regions)
        self.assertIn([0xA7100000, 0xA7400000], regions)
        header = DYN["render_board_reserved_header"](BOARD_DTS)
        self.assertIn("#define MUYU_BOARD_RESERVED_COUNT 5U", header)
        self.assertIn("#define MUYU_RAMOOPS_BASE 0xa7000000ULL", header)
        self.assertIn("#define MUYU_RAMOOPS_SIZE 0x100000ULL", header)

        # Even if a stripped FDT omits all board-fixed nodes, none of them leak into usable RAM.
        stripped = make_base_fdt_for_negative(resv_children=())
        _, layout, _ = DYN["extract_from_fdt"](stripped, board_dts=BOARD_DTS, sku_top_reserve="auto")
        usable = layout["outside"] + layout["main"]
        for r in regions:
            self.assertEqual(DYN["subtract"](usable, [r]), DYN["merge"](usable))

    def test_fd_map_dedup_and_conflict_checks(self) -> None:
        _, layout, _ = DYN["extract_from_fdt"](
            make_synthetic_8g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        base_with_fd_reserved = [
            {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7100000, "kind": "Fixed", "uncached": True},
            {"name": "Kernel", "start": 0xA8000000, "end": 0xC0000000, "kind": "SplitBoot", "uncached": False},
            {"name": "DXE_Heap", "start": 0xC0000000, "end": 0xD3A00000, "kind": "DXE_Heap", "uncached": False},
        ]
        entries, eligible = DYN["plan_fd_map"](layout, base_with_fd_reserved, SYN_RAMOOPS)
        # FD_Reserved already covers SYN_RAMOOPS -> must NOT append duplicate Ramoops row.
        self.assertEqual([e["name"] for e in entries if e["name"] == "Ramoops"], [])
        self.assertTrue(any(e["name"] == "XNU_RAM" for e in entries))
        self.assertTrue(any(e["name"] == "ABL_Boot0" for e in entries))
        self.assertTrue(eligible)
        # FD_Reserved does not overlap low free RAM, so eligible equals outside.
        self.assertEqual(eligible, layout["outside"])

        # Without FD_Reserved, Ramoops is appended exactly once.
        base_no_rsv = base_with_fd_reserved[1:]
        entries2, _ = DYN["plan_fd_map"](layout, base_no_rsv, SYN_RAMOOPS)
        self.assertEqual(len([e for e in entries2 if e["name"] == "Ramoops"]), 1)

        # Cached FD_Reserved conflicts with ramoops -> hard reject.
        base_cached = [
            {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7100000, "kind": "Fixed", "uncached": False},
            *base_no_rsv,
        ]
        with self.assertRaises(MemoryLayoutError):
            DYN["plan_fd_map"](layout, base_cached, SYN_RAMOOPS)

        # Missing DXE_Heap overlap -> hard reject.
        with self.assertRaises(MemoryLayoutError):
            DYN["plan_fd_map"](layout, base_with_fd_reserved[:2], SYN_RAMOOPS)

        # Row cap overflow -> hard reject.
        with self.assertRaises(MemoryLayoutError):
            DYN["plan_fd_map"](layout, base_with_fd_reserved, SYN_RAMOOPS, max_rows=3)

    def test_adt_chosen_patch_matches_existing_static_helper(self) -> None:
        _, layout, _ = DYN["extract_from_fdt"](
            make_synthetic_12g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        adt_in = make_adt_node(
            [("name", b"device-tree\0"), ("model", b"SyntheticMuyu\0")],
            [
                make_adt_node([("name", b"other\0"), ("tag", b"keep\0")]),
                make_adt_node(
                    [
                        ("name", b"chosen\0"),
                        ("dram-base", struct.pack("<Q", 0x80000000)),
                        ("dram-size", struct.pack("<Q", 0x80000000)),
                        ("preserve-prop", b"ok\0"),
                    ],
                    [make_adt_node([("name", b"memory-map\0"), ("TrustCache", b"\x00" * 16)])],
                ),
            ],
        )
        dyn_out = DYN["update_adt_chosen"](adt_in, layout)
        ref_out = STATIC["update_adt"](adt_in, layout)
        self.assertEqual(dyn_out, ref_out)
        parsed = parse_adt(dyn_out)
        chosen = parsed["device-tree/chosen"]
        self.assertEqual(chosen["preserve-prop"], b"ok\0")
        self.assertEqual(len(chosen["darwinboot-memory-outside"]), 128 * 16)
        self.assertEqual(struct.unpack("<Q", chosen["dram-size"])[0], 12 * (1 << 30))
        self.assertEqual(parsed["device-tree/other"]["tag"], b"keep\0")
        self.assertEqual(parsed["device-tree/chosen/memory-map"]["TrustCache"], b"\x00" * 16)

    def test_deep_ignored_subtree_parses_cleanly(self) -> None:
        deep = ("leaf", [("p", u32(1))], [])
        for i in range(20):
            deep = (f"lvl-{i}", [("n", u32(i))], [deep])
        blob = make_base_fdt_for_negative(extra_children=[deep])
        _, layout, _ = DYN["extract_from_fdt"](blob, board_dts=None, sku_top_reserve="auto")
        self.assertEqual(layout["dram_size"], 8 * (1 << 30))

    def test_reusable_vs_nomap_and_unknown_and_overlap_policies(self) -> None:
        # Both no-map and reusable on same node -> invalid DT binding -> always rejected.
        both_blob = make_base_fdt_for_negative(
            resv_children=[("bad@900000000", [("reg", reg_pairs((0x900000000, 0x100000))), ("no-map", b""), ("reusable", b"")], [])]
        )
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](both_blob, board_dts=None, sku_top_reserve="auto")

        # Unknown /reserved-memory child (neither reg nor size): tracked by default, rejected when strict.
        unk_blob = make_base_fdt_for_negative(
            resv_children=[("mystery_node", [("compatible", b"vendor,mystery\0")], [])]
        )
        _, _, meta = DYN["extract_from_fdt"](unk_blob, board_dts=None, sku_top_reserve="auto")
        self.assertEqual(meta["reserved_unknown"], ["mystery_node"])
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](unk_blob, board_dts=None, sku_top_reserve="auto", reject_unknown_reserved=True)

        # Overlapping static /reserved-memory: union-merged by default, rejected when strict.
        ov_blob = make_base_fdt_for_negative(
            resv_children=[
                ("r1@900000000", [("reg", reg_pairs((0x900000000, 0x200000))), ("no-map", b"")], []),
                ("r2@900100000", [("reg", reg_pairs((0x900100000, 0x200000))), ("reusable", b"")], []),
            ]
        )
        _, layout, meta = DYN["extract_from_fdt"](ov_blob, board_dts=None, sku_top_reserve="auto")
        self.assertEqual(len(meta["reserved_overlaps"]), 1)
        self.assertEqual(layout["excluded"], [[0x900000000, 0x900300000]])
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](ov_blob, board_dts=None, sku_top_reserve="auto", reject_reserved_overlap=True)

    def test_negative_and_adversarial_cases_rejected(self) -> None:
        cases: dict[str, bytes] = {
            "bad_magic": build_fdt(("", [], []), magic=0xDEADBEEF),
            "truncated_header": b"\xd0\x0d\xfe\xed" + b"\x00" * 16,
            "missing_end_token": build_fdt(
                ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
                include_end_token=False,
            ),
            "unterminated_rsvmap": make_base_fdt_for_negative(
                mem_reserves=((0x81000000, 0x1000),),
                # terminate_rsvmap=False handled below
            ),
            "missing_ddr_regions": make_base_fdt_for_negative(include_ddr=False),
            "missing_reserved_memory": make_base_fdt_for_negative(include_resv=False),
            "missing_memory_node": make_base_fdt_for_negative(mem_nodes=[]),
            "zero_only_memory_node": make_base_fdt_for_negative(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0, 0)))], [])]
            ),
            "zero_only_ddr_bank": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0, 0)))],
            ),
            "short_ddr_prop": make_base_fdt_for_negative(
                ddr_props=[("region0", b"\x00" * 8)],
            ),
            "wrong_root_addr_cells": make_base_fdt_for_negative(root_cells=(1, 2)),
            "wrong_resv_size_cells": make_base_fdt_for_negative(resv_cells=(2, 1)),
            "overlapping_banks": make_base_fdt_for_negative(
                ddr_props=[
                    ("region0", reg_pairs((0x80000000, 0x90000000))),
                    ("region1", reg_pairs((0x100000000, 0x100000000))),
                ]
            ),
            "hlos_outside_banks": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0x80000000, 0x80000000)))],
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x100000000)))], [])],
            ),
            "misaligned_memory_reg": make_base_fdt_for_negative(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", b"\x00" * 12)], [])]
            ),
            "u64_overflow_bank": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0xFFFFFFFFFFFFF000, 0x2000)))]
            ),
            "straddles_4gib": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0x80000000, 0x180000000)))],
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x180000000)))], [])],
            ),
            "no_high_ddr": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0x80000000, 0x80000000)))],
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x80000000)))], [])],
            ),
            "unaligned_main_base": make_base_fdt_for_negative(
                ddr_props=[
                    ("region0", reg_pairs((0x80000000, 0x80000000))),
                    ("region1", reg_pairs((0x880001000, 0x100000000))),
                ],
                mem_nodes=[
                    (
                        "memory",
                        [
                            ("device_type", b"memory\0"),
                            ("reg", reg_pairs((0x80000000, 0x80000000), (0x880001000, 0x100000000))),
                        ],
                        [],
                    )
                ],
            ),
            "too_many_banks": make_base_fdt_for_negative(
                ddr_props=[(f"region{i}", reg_pairs((0x880000000 + i * 0x10000000, 0x10000000))) for i in range(17)],
                mem_nodes=[
                    ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x10000000)))], [])
                ],
            ),
            "zero_len_memreserve_nonzero_base": make_base_fdt_for_negative(mem_reserves=((0x81000000, 0),)),
        }
        cases["unterminated_rsvmap"] = build_fdt(
            ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
            mem_reserves=((0x81000000, 0x1000),),
            terminate_rsvmap=False,
        )
        # Misaligned off_dt_struct header offset
        good = bytearray(make_synthetic_8g_fdt())
        struct.pack_into(">I", good, 8, struct.unpack_from(">I", good, 8)[0] + 1)
        cases["misaligned_struct_off"] = bytes(good)
        # Oversized totalsize exceeding MAX_FDT_SIZE
        huge = bytearray(make_synthetic_8g_fdt())
        struct.pack_into(">I", huge, 4, DYN["MAX_FDT_SIZE"] + 4)
        cases["oversized_fdt"] = bytes(huge)

        for name, blob in cases.items():
            with self.subTest(case=name):
                with self.assertRaises(MemoryLayoutError):
                    DYN["extract_from_fdt"](blob, board_dts=None, sku_top_reserve="auto")

        # Unaligned reservation rejected only when strict flag is set.
        unaligned_rsv = make_base_fdt_for_negative(
            resv_children=[("half@81600000", [("reg", reg_pairs((0x81600000, 0x800))), ("no-map", b"")], [])]
        )
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](
                unaligned_rsv, board_dts=None, sku_top_reserve="auto", reject_unaligned_reserved=True
            )

        # > 128 outside runs rejected.
        many_low = [(0x80000000 + i * 0x2000, 0x1000) for i in range(129)]
        many_low_blob = make_base_fdt_for_negative(
            mem_nodes=[
                (
                    "memory",
                    [("device_type", b"memory\0"), ("reg", reg_pairs(*many_low, (0x880000000, 0x100000000)))],
                    [],
                )
            ]
        )
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](many_low_blob, board_dts=None, sku_top_reserve="auto")

        # > 64 main runs rejected.
        many_high = [(0x880000000 + i * 0x200000, 0x100000) for i in range(65)]
        many_high_blob = make_base_fdt_for_negative(
            mem_nodes=[
                ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x80000000), *many_high))], [])
            ]
        )
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](many_high_blob, board_dts=None, sku_top_reserve="auto")

    def test_cli_check_and_compare_json_readonly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fdt8 = root / "syn8.dtb"
            fdt12 = root / "syn12.dtb"
            json8 = root / "syn8.json"
            json12 = root / "syn12.json"
            fdt8.write_bytes(make_synthetic_8g_fdt())
            fdt12.write_bytes(make_synthetic_12g_fdt())

            # Extract JSONs via CLI (with --no-board-reserved for synthetic test independence).
            for fdt_p, out_p in ((fdt8, json8), (fdt12, json12)):
                res = subprocess.run(
                    [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt_p), "--no-board-reserved", "--output", str(out_p)],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertEqual(res.returncode, 0)

            # --check matches read-only and emits summary JSON.
            chk = subprocess.run(
                [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt8), "--no-board-reserved", "--check"],
                capture_output=True,
                text=True,
                check=True,
            )
            summary = json.loads(chk.stdout)
            self.assertEqual(summary["dram_total_gib"], 8.0)

            # --check with --output is rejected.
            bad = subprocess.run(
                [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt8), "--check", "--output", str(root / "nope.json")],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad.returncode, 0)

            # --compare-json match (8G vs 8G) exits 0.
            eq = subprocess.run(
                [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt8), "--no-board-reserved", "--compare-json", str(json8)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(eq.returncode, 0)
            self.assertTrue(json.loads(eq.stdout)["match"])

            # --compare-json mismatch (8G vs 12G) exits 1.
            neq = subprocess.run(
                [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt8), "--no-board-reserved", "--compare-json", str(json12)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(neq.returncode, 1)
            report = json.loads(neq.stdout)
            self.assertFalse(report["match"])
            self.assertIn("banks", report["diff_fields"])
            self.assertIn("main", report["diff_fields"])

            # Refuse overwriting input file in place.
            ow = subprocess.run(
                [sys.executable, str(DYNAMIC_PATH), "--fdt", str(fdt8), "--no-board-reserved", "--output", str(fdt8)],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(ow.returncode, 0)

    def test_12g_top_1mib_policy_and_8g_exclusion(self) -> None:
        top_guard = [0xAFFF00000, 0xB00000000]
        raw12_blob = make_synthetic_12g_fdt(include_top_guard=False)
        guarded12_blob = make_synthetic_12g_fdt(include_top_guard=True)
        fdt8_blob = make_synthetic_8g_fdt()

        # 12 GB without an FDT top node still reserves 0xafff00000..0xb00000000 under explicit 'auto'.
        _, l12_auto, _ = DYN["extract_from_fdt"](
            raw12_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        self.assertEqual(l12_auto["sku_top_reserved"], [top_guard])
        self.assertEqual(l12_auto["main_base"] + l12_auto["main_span"], 0xAFFF00000)
        self.assertEqual(l12_auto["main_span"], 0x27FF00000)
        self.assertEqual(DYN["subtract"](l12_auto["main"], [top_guard]), l12_auto["main"])
        self.assertIn(top_guard, l12_auto["reserved"])

        # Explicit '12g' matches 'auto', and FDT already containing top_guard is idempotent.
        _, l12_forced, _ = DYN["extract_from_fdt"](
            raw12_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="12g"
        )
        self.assertEqual(l12_forced["main"], l12_auto["main"])
        self.assertEqual(l12_forced["reserved"], l12_auto["reserved"])
        _, l12_idemp, _ = DYN["extract_from_fdt"](
            guarded12_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        self.assertEqual(l12_idemp["reserved"].count(top_guard), 1)
        self.assertEqual(l12_idemp["main"], l12_auto["main"])

        # Explicit 'none' exposes the raw FDT view ending at 0xb00000000.
        _, l12_none, _ = DYN["extract_from_fdt"](
            raw12_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="none"
        )
        self.assertEqual(l12_none["sku_top_reserved"], [])
        self.assertEqual(l12_none["main_base"] + l12_none["main_span"], 0xB00000000)
        self.assertNotIn(top_guard, l12_none["reserved"])

        # 8 GB MUST NEVER receive 0xafff00000..0xb00000000 under 'auto', and MUST fail closed under '12g'.
        _, l8_auto, _ = DYN["extract_from_fdt"](
            fdt8_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        self.assertEqual(l8_auto["sku_top_reserved"], [])
        self.assertEqual(l8_auto["main_base"] + l8_auto["main_span"], 0xA00000000)
        self.assertNotIn(top_guard, l8_auto["reserved"])
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](fdt8_blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="12g")

        # Non-SM8635 12 GiB geometry (ending at 0xc00000000) does not trigger the SM8635 top reserve.
        other12 = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x80000000, 0x80000000))),
                ("region1", reg_pairs((0x980000000, 0x280000000))),
            ],
            mem_nodes=[
                (
                    "memory",
                    [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x80000000), (0x980000000, 0x280000000)))],
                    [],
                )
            ],
        )
        _, l_other12, _ = DYN["extract_from_fdt"](other12, board_dts=None, sku_top_reserve="auto")
        self.assertEqual(l_other12["sku_top_reserved"], [])
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](other12, board_dts=None, sku_top_reserve="12g")

        # Dual-reference CLI --compare-json contract with purely synthetic fixtures.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            raw12_path = root / "raw12.dtb"
            raw12_json = root / "raw12.json"
            hist12_json = root / "hist12.json"
            fdt8_path = root / "fdt8.dtb"
            json8_path = root / "fdt8.json"
            raw12_path.write_bytes(raw12_blob)
            fdt8_path.write_bytes(fdt8_blob)

            subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(raw12_path), "--no-board-reserved", "--sku-top-reserve", "none", "--output", str(raw12_json)],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(raw12_path), "--no-board-reserved", "--sku-top-reserve", "auto", "--output", str(hist12_json)],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(fdt8_path), "--no-board-reserved", "--output", str(json8_path)],
                check=True,
                capture_output=True,
            )

            # Default 'auto' matches historical 12 GB JSON (with top 1 MiB reserved).
            r_hist = subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(raw12_path), "--no-board-reserved", "--compare-json", str(hist12_json)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_hist.returncode, 0, r_hist.stdout + r_hist.stderr)
            rep_hist = json.loads(r_hist.stdout)
            self.assertTrue(rep_hist["match"])
            self.assertEqual(rep_hist["diff_fields"], [])
            self.assertEqual(rep_hist["sku_top_reserved"], [["0xafff00000", "0xb00000000"]])
            self.assertFalse(rep_hist["explained_by_sku_top_reserve"])

            # Default 'auto' vs raw FDT-extracted JSON fails loudly with exact 1 MiB delta explained.
            r_raw = subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(raw12_path), "--no-board-reserved", "--compare-json", str(raw12_json)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_raw.returncode, 1)
            rep_raw = json.loads(r_raw.stdout)
            self.assertFalse(rep_raw["match"])
            self.assertEqual(rep_raw["diff_fields"], ["reserved", "main"])
            self.assertEqual(rep_raw["diff_only_in_layout_reserved"], [["0xafff00000", "0xb00000000"]])
            self.assertEqual(rep_raw["diff_only_in_ref_reserved"], [])
            self.assertTrue(rep_raw["explained_by_sku_top_reserve"])

            # Explicit '--sku-top-reserve none' matches raw 12 GB JSON.
            r_none = subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(raw12_path), "--no-board-reserved", "--sku-top-reserve", "none", "--compare-json", str(raw12_json)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_none.returncode, 0, r_none.stdout + r_none.stderr)
            rep_none = json.loads(r_none.stdout)
            self.assertTrue(rep_none["match"])
            self.assertEqual(rep_none["sku_top_reserved"], [])

            # 8 GB matches under default 'auto' with no top reserve, and fails closed under '12g'.
            r_8g = subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(fdt8_path), "--no-board-reserved", "--compare-json", str(json8_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_8g.returncode, 0, r_8g.stdout + r_8g.stderr)
            self.assertEqual(json.loads(r_8g.stdout)["sku_top_reserved"], [])
            r_8g_bad = subprocess.run(
                [sys.executable, "-B", str(DYNAMIC_PATH), "--fdt", str(fdt8_path), "--no-board-reserved", "--sku-top-reserve", "12g", "--compare-json", str(json8_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_8g_bad.returncode, 1)


if __name__ == "__main__":
    unittest.main()
