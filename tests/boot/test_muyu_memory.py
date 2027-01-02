#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Purely synthetic regression tests for tools/muyu-memory.py."""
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
SCRIPT = REPO / "tools/muyu-memory.py"
BOARD_DTS = REPO / "boards/muyu/muyu.dts"
MEM = runpy.run_path(str(SCRIPT))


def u32(val: int) -> bytes:
    return struct.pack(">I", val)


def reg_pairs(*pairs: tuple[int, int]) -> bytes:
    return b"".join(struct.pack(">QQ", a, n) for a, n in pairs)


def build_fdt(
    root_node: tuple[str, list[tuple[str, bytes]], list],
    *,
    mem_reserves: tuple[tuple[int, int], ...] = (),
) -> bytes:
    """Synthesize a big-endian FDT blob in memory."""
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
    struct_buf.extend(struct.pack(">I", 9))

    rsv_buf = bytearray()
    for a, n in mem_reserves:
        rsv_buf.extend(struct.pack(">QQ", a, n))
    rsv_buf.extend(struct.pack(">QQ", 0, 0))

    off_rsv = 40
    off_struct = off_rsv + len(rsv_buf)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        0xD00DFEED,
        totalsize,
        off_struct,
        off_strings,
        off_rsv,
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return bytes(hdr + rsv_buf + struct_buf + strings)


def make_fdt(
    *,
    ddr_props: list[tuple[str, bytes]] | None = None,
    include_ddr: bool = True,
    mem_nodes: list | None = None,
    resv_children: list | None = None,
    include_resv: bool = True,
    root_cells: tuple[bytes, bytes] = (u32(2), u32(2)),
    resv_cells: tuple[bytes, bytes] = (u32(2), u32(2)),
    mem_reserves: tuple[tuple[int, int], ...] = (),
) -> bytes:
    children = []
    if include_ddr:
        props = ddr_props if ddr_props is not None else [
            ("region0", reg_pairs((0x80000000, 0x80000000)) + b"\xaa" * 16),
            ("region1", reg_pairs((0x880000000, 0x100000000)) + b"\xbb" * 16),
        ]
        children.append(("ddr-regions", props, []))
    if mem_nodes is None:
        mem_nodes = [
            (
                "memory",
                [
                    ("device_type", b"memory\0"),
                    ("reg", reg_pairs((0x80000000, 0x80000000), (0x880000000, 0x100000000))),
                ],
                [],
            )
        ]
    children.extend(mem_nodes)
    if include_resv:
        children.append(
            (
                "reserved-memory",
                [("#address-cells", resv_cells[0]), ("#size-cells", resv_cells[1])],
                resv_children or [],
            )
        )
    return build_fdt(
        ("", [("#address-cells", root_cells[0]), ("#size-cells", root_cells[1])], children),
        mem_reserves=mem_reserves,
    )


class MuyuMemoryTest(unittest.TestCase):
    def test_synthetic_board_dts_comments_and_nested_braces(self) -> None:
        dts = """
        // Fake decoy reserved-memory { reg = <0 0x90000000 0 0x00100000>; };
        /*
         * Block comment with stray braces } {
         * reserved-memory { reg = <0 0x91000000 0 0x00100000>; };
         */
        / {
            reserved-memory {
                #address-cells = <2>;
                #size-cells = <2>;
                ranges;

                // Single-line child nodes must NOT truncate parsing.
                gunyah-hyp@80000000 { reg = <0 0x80000000 0 0x00200000>; no-map; };
                /* inline comment with } brace */
                framebuffer@e0000000 {
                    reg = <0 0xe0000000 0 0x00400000>;
                    no-map;
                    nested-meta {
                        label = "inner";
                    };
                };
                llcc-lpi@ff000000 { reg = <0 0xff000000 0 0x00100000>; no-map; };
                ramoops@a7000000 {
                    compatible = "ramoops";
                    reg = <0 0xa7000000 0 0x00100000 0 0xa7200000 0 0x00010000>;
                    no-map;
                };
            };
        };
        """
        self.assertEqual(
            MEM["board_reserved"](dts),
            [
                [0x80000000, 0x80200000],
                [0xE0000000, 0xE0400000],
                [0xFF000000, 0xFF100000],
                [0xA7000000, 0xA7100000],
                [0xA7200000, 0xA7210000],
            ],
        )

    def test_synthetic_board_dts_errors(self) -> None:
        bad_cases = {
            "missing_block": "/ { memory { }; };",
            "unbalanced_brace": "/ { reserved-memory { #address-cells = <2>; #size-cells = <2>; child { reg = <0 0x80000000 0 0x1000>; };",
            "wrong_address_cells": "/ { reserved-memory { #address-cells = <1>; #size-cells = <2>; c { reg = <0 0x80000000 0 0x1000>; }; }; };",
            "wrong_size_cells": "/ { reserved-memory { #address-cells = <2>; #size-cells = <1>; c { reg = <0 0x80000000 0 0x1000>; }; }; };",
            "bad_reg_cells": "/ { reserved-memory { #address-cells = <2>; #size-cells = <2>; c { reg = <0 0x80000000 0x1000>; }; }; };",
            "u32_overflow_cell": "/ { reserved-memory { #address-cells = <2>; #size-cells = <2>; c { reg = <0 0x100000000 0 0x1000>; }; }; };",
            "no_reg_entries": "/ { reserved-memory { #address-cells = <2>; #size-cells = <2>; }; };",
        }
        for name, dts in bad_cases.items():
            with self.subTest(case=name):
                with self.assertRaises(ValueError):
                    MEM["board_reserved"](dts)

    def test_repo_board_dts_retains_all_five_regions_even_when_fdt_omits_them(self) -> None:
        regions = MEM["board_reserved"]()
        self.assertEqual(len(regions), 5)
        # Ensure all five named board nodes are represented (not truncated after gunyah-hyp).
        dts_text = BOARD_DTS.read_text()
        for node_name in ("gunyah-hyp@", "framebuffer@", "llcc-lpi@", "ramoops@", "uefi-fd@"):
            self.assertIn(node_name, dts_text)
        self.assertEqual(len({a for a, _ in regions}), 5)
        self.assertIn([0xA7000000, 0xA7100000], regions)
        self.assertIn([0xA7100000, 0xA7400000], regions)

        with tempfile.TemporaryDirectory() as tmp:
            fdt_path = Path(tmp) / "stripped.dtb"
            fdt_path.write_bytes(make_fdt(resv_children=[]))
            extracted = MEM["extract"](fdt_path, sku_top_reserve="auto")
            layout = MEM["physical_layout"](
                extracted["banks"], extracted["granted"], extracted["reserved"], sku_top_reserve="auto"
            )
            usable = layout["outside"] + layout["main"]
            for start, end in regions:
                with self.subTest(region=(hex(start), hex(end))):
                    self.assertEqual(MEM["intersection"](usable, start, end), [])
                    self.assertEqual(MEM["subtract"]([[start, end]], layout["reserved"]), [])

    def test_pre_abl_static_and_malformed_fdts_rejected(self) -> None:
        cases = {
            "missing_ddr_and_zero_memory": make_fdt(
                include_ddr=False,
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0, 0)))], [])],
            ),
            "empty_ddr_and_zero_memory": make_fdt(
                ddr_props=[("comment", b"none\0")],
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0, 0)))], [])],
            ),
            "zero_only_ddr_region": make_fdt(
                ddr_props=[("region0", reg_pairs((0, 0)))],
            ),
            "zero_only_memory": make_fdt(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0, 0)))], [])],
            ),
            "missing_memory_node": make_fdt(mem_nodes=[]),
            "memory_missing_reg": make_fdt(
                mem_nodes=[("memory", [("device_type", b"memory\0")], [])],
            ),
            "missing_reserved_memory": make_fdt(include_resv=False),
            "wrong_root_cells": make_fdt(root_cells=(u32(1), u32(2))),
            "bad_cell_width": make_fdt(resv_cells=(struct.pack(">Q", 2), u32(2))),
            "short_ddr_region": make_fdt(ddr_props=[("region0", b"\x00" * 8)]),
            "misaligned_memory_reg": make_fdt(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", b"\x00" * 12)], [])],
            ),
            "misaligned_reserved_reg": make_fdt(
                resv_children=[("bad@900000000", [("reg", b"\x00" * 12)], [])],
            ),
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, blob in cases.items():
                fdt_path = Path(tmp) / f"{name}.dtb"
                fdt_path.write_bytes(blob)
                with self.subTest(case=name):
                    with self.assertRaises(ValueError):
                        MEM["extract"](fdt_path, sku_top_reserve="auto")

            # CLI must exit non-zero and avoid writing an output file.
            static_dtb = Path(tmp) / "missing_ddr_and_zero_memory.dtb"
            out_json = Path(tmp) / "should_not_exist.json"
            proc = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--fdt", str(static_dtb), "--output", str(out_json)],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertFalse(out_json.exists())

    def test_valid_synthetic_fdt_cli_roundtrip(self) -> None:
        blob = make_fdt(
            resv_children=[("hole@8c0000000", [("reg", reg_pairs((0x8C0000000, 0x00200000))), ("no-map", b"")], [])],
            mem_reserves=((0x81700000, 0x10000),),
        )
        with tempfile.TemporaryDirectory() as tmp:
            fdt_path = Path(tmp) / "live.dtb"
            out_json = Path(tmp) / "out.json"
            fdt_path.write_bytes(blob)
            proc = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--fdt", str(fdt_path), "--output", str(out_json)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            data = json.loads(out_json.read_text())
            self.assertEqual(set(data.keys()), {"banks", "granted", "reserved"})
            self.assertEqual(data["banks"], [[0x80000000, 0x100000000], [0x880000000, 0x980000000]])
            self.assertEqual(MEM["subtract"]([[0x8C0000000, 0x8C0200000]], data["reserved"]), [])
            self.assertEqual(MEM["subtract"]([[0x81700000, 0x81710000]], data["reserved"]), [])
            for start, end in MEM["board_reserved"]():
                self.assertEqual(MEM["subtract"]([[start, end]], data["reserved"]), [])


if __name__ == "__main__":
    unittest.main()
