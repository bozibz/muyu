#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bit-for-bit cross-check between boot/darwin/muyu/MuyuMemoryFdt.{h,c} and
tools/muyu_memory_dynamic.py using purely synthetic fixtures from
tests/boot/muyu_memory_oracle.py.

Compiles the C prototype and test driver into a temporary directory with ASan/UBSan
and verifies freestanding compilation without leaving build artifacts in the repo.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
C_SRC = REPO / "boot/darwin/muyu/MuyuMemoryFdt.c"
TEST_C_SRC = REPO / "tests/boot/test_muyu_memory_fdt.c"
BOARD_DTS = REPO / "boards/muyu/muyu.dts"

DYN = runpy.run_path(str(REPO / "tools/muyu_memory_dynamic.py"))
STATIC = runpy.run_path(str(REPO / "tools/muyu-memory.py"))
ORACLE = runpy.run_path(str(REPO / "tests/boot/muyu_memory_oracle.py"))

MemoryLayoutError = DYN["MemoryLayoutError"]
build_fdt = ORACLE["build_fdt"]
u32 = ORACLE["u32"]
reg_pairs = ORACLE["reg_pairs"]
make_synthetic_8g_fdt = ORACLE["make_synthetic_8g_fdt"]
make_synthetic_12g_fdt = ORACLE["make_synthetic_12g_fdt"]
make_base_fdt_for_negative = ORACLE["make_base_fdt_for_negative"]
SYN_BOARD_RESERVED = ORACLE["SYN_BOARD_RESERVED"]
SYN_RAMOOPS = ORACLE["SYN_RAMOOPS"]


def fmt_board_reserved(rows: list[list[int]] | tuple) -> str:
    return ",".join(f"{hex(a)}:{hex(b)}" for a, b in rows)


def fmt_base_regions(regions: list[dict]) -> str:
    return ",".join(
        f"{r['name']}:{hex(r['start'])}:{hex(r['end'])}:{r['kind']}:{1 if r.get('uncached') else 0}"
        for r in regions
    )


def build_fdt_raw(
    root_node,
    *,
    struct_bytes_override: bytes | None = None,
    strings_bytes_override: bytes | None = None,
    mem_reserves=(),
    version: int = 17,
    last_comp_version: int = 16,
    off_struct_align_pad: int = 0,
    off_rsv_align_pad: int = 0,
    totalsize_override: int | None = None,
    extra_tail: bytes = b"",
) -> bytes:
    """Flexible FDT builder for malformed/boundary test cases."""
    base = bytearray(
        build_fdt(root_node, mem_reserves=mem_reserves, version=version, last_comp_version=last_comp_version)
    )
    if struct_bytes_override is None and strings_bytes_override is None and not off_struct_align_pad and not off_rsv_align_pad:
        if extra_tail:
            base.extend(extra_tail)
            struct.pack_into(">I", base, 4, len(base))
        if totalsize_override is not None:
            struct.pack_into(">I", base, 4, totalsize_override)
        return bytes(base)

    magic, _totalsize, off_struct, off_strings, off_rsv, ver, lcv, boot_cpu, size_strings, size_struct = (
        struct.unpack_from(">10I", base, 0)
    )
    rsv_bytes = bytes(base[off_rsv:off_struct])
    st_bytes = struct_bytes_override if struct_bytes_override is not None else bytes(base[off_struct : off_struct + size_struct])
    str_bytes = (
        strings_bytes_override
        if strings_bytes_override is not None
        else bytes(base[off_strings : off_strings + size_strings])
    )
    new_off_rsv = 40 + off_rsv_align_pad
    new_off_struct = new_off_rsv + len(rsv_bytes) + off_struct_align_pad
    new_off_strings = new_off_struct + len(st_bytes)
    out = bytearray(new_off_rsv)
    out.extend(rsv_bytes)
    out.extend(bytes(off_struct_align_pad))
    out.extend(st_bytes)
    out.extend(str_bytes)
    out.extend(extra_tail)
    total = totalsize_override if totalsize_override is not None else len(out)
    struct.pack_into(
        ">10I",
        out,
        0,
        magic,
        total,
        new_off_struct,
        new_off_strings,
        new_off_rsv,
        ver,
        lcv,
        boot_cpu,
        len(str_bytes),
        len(st_bytes),
    )
    return bytes(out)


class MuyuMemoryFdtCrossCheckTest(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory[str]
    _bin: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="muyu-fdt-test-")
        out_dir = Path(cls._tmpdir.name)
        cls._bin = out_dir / "test_muyu_memory_fdt"
        cc = os.environ.get("CC", "cc")

        # 1. Verify strict freestanding compilation (zero libc, zero warnings).
        obj = out_dir / "MuyuMemoryFdt.o"
        free_cmd = [
            cc,
            "-std=c11",
            "-ffreestanding",
            "-nostdlib",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wpedantic",
            "-Wconversion",
            "-Wshadow",
            "-c",
            str(C_SRC),
            "-o",
            str(obj),
        ]
        subprocess.run(free_cmd, check=True, capture_output=True, text=True)

        # 2. Compile host test harness with ASan + UBSan.
        san_cmd = [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer",
            str(C_SRC),
            str(TEST_C_SRC),
            "-o",
            str(cls._bin),
        ]
        subprocess.run(san_cmd, check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _run_c_parse(
        self,
        blob: bytes,
        *,
        board_reserved=(),
        sku_top_reserve: str | None = None,
        reject_overlap: bool = False,
        reject_unknown: bool = False,
        reject_unaligned: bool = False,
        unaligned_fdt: bool = False,
    ) -> tuple[int, dict]:
        fdt_file = Path(self._tmpdir.name) / "case.dtb"
        fdt_file.write_bytes(blob)
        cmd = [str(self._bin), "--parse", str(fdt_file)]
        if board_reserved:
            cmd.extend(["--board-reserved", fmt_board_reserved(board_reserved)])
        if sku_top_reserve is not None:
            cmd.extend(["--sku-top-reserve", sku_top_reserve])
        if reject_overlap:
            cmd.append("--reject-overlap")
        if reject_unknown:
            cmd.append("--reject-unknown")
        if reject_unaligned:
            cmd.append("--reject-unaligned")
        if unaligned_fdt:
            cmd.append("--unaligned-fdt")
        res = subprocess.run(cmd, capture_output=True, text=True, check=False)
        self.assertEqual(res.stderr, "", f"unexpected stderr: {res.stderr}")
        self.assertIn(res.returncode, (0, 1), f"unexpected rc={res.returncode} stdout={res.stdout}")
        return res.returncode, json.loads(res.stdout)

    def _run_c_fd_plan(
        self,
        blob: bytes,
        base_regions: list[dict],
        ramoops_range: list[int] | tuple[int, int],
        *,
        board_reserved=(),
        max_rows: int | None = None,
    ) -> tuple[int, dict]:
        fdt_file = Path(self._tmpdir.name) / "fdcase.dtb"
        fdt_file.write_bytes(blob)
        cmd = [
            str(self._bin),
            "--fd-plan",
            str(fdt_file),
            "--base-regions",
            fmt_base_regions(base_regions),
            "--ramoops",
            f"{hex(ramoops_range[0])}:{hex(ramoops_range[1])}",
        ]
        if board_reserved:
            cmd.extend(["--board-reserved", fmt_board_reserved(board_reserved)])
        if max_rows is not None:
            cmd.extend(["--max-rows", str(max_rows)])
        res = subprocess.run(cmd, capture_output=True, text=True, check=False)
        self.assertEqual(res.stderr, "", f"unexpected stderr: {res.stderr}")
        self.assertIn(res.returncode, (0, 1), f"unexpected rc={res.returncode} stdout={res.stdout}")
        return res.returncode, json.loads(res.stdout)

    def _assert_parse_parity(
        self,
        blob: bytes,
        *,
        board_reserved=(),
        sku_top_reserve: str | None = None,
        reject_overlap: bool = False,
        reject_unknown: bool = False,
        reject_unaligned: bool = False,
        unaligned_fdt: bool = False,
    ) -> tuple[dict, dict]:
        py_mode = sku_top_reserve if sku_top_reserve is not None else "auto"
        _, py_layout, py_parsed = DYN["extract_from_fdt"](
            blob,
            board_dts=None,
            board_reserved=board_reserved,
            sku_top_reserve=py_mode,
            reject_reserved_overlap=reject_overlap,
            reject_unknown_reserved=reject_unknown,
            reject_unaligned_reserved=reject_unaligned,
        )
        py_summary = DYN["summarize_layout"](py_layout, py_parsed)
        rc, c_out = self._run_c_parse(
            blob,
            board_reserved=board_reserved,
            sku_top_reserve=sku_top_reserve,
            reject_overlap=reject_overlap,
            reject_unknown=reject_unknown,
            reject_unaligned=reject_unaligned,
            unaligned_fdt=unaligned_fdt,
        )
        self.assertEqual(rc, 0, f"C rejected valid FDT: {c_out}")
        self.assertTrue(c_out["ok"])
        for field in (
            "banks",
            "granted",
            "reserved",
            "main",
            "excluded",
            "outside",
            "dram_base",
            "dram_size",
            "main_base",
            "main_span",
            "main_usable",
        ):
            self.assertEqual(c_out[field], py_layout[field], f"mismatch in field {field}")
        for field in (
            "fdt_totalsize",
            "fdt_version",
            "memreserve_count",
            "reserved_static_counts",
            "reserved_dynamic_count",
            "reserved_disabled_count",
            "reserved_unknown_count",
            "reserved_overlap_count",
            "zero_len_entries",
        ):
            self.assertEqual(c_out["info"][field], py_summary[field], f"mismatch in info.{field}")
        self.assertEqual(c_out["info"]["fdt_last_comp_version"], py_parsed["header"]["last_comp_version"])
        self.assertEqual(c_out["info"]["sku_top_reserved_count"], len(py_layout["sku_top_reserved"]))
        return py_layout, c_out

    def _assert_rejected_by_both(
        self,
        blob: bytes,
        *,
        board_reserved=(),
        sku_top_reserve: str | None = None,
        reject_overlap: bool = False,
        reject_unknown: bool = False,
        reject_unaligned: bool = False,
    ) -> dict:
        py_mode = sku_top_reserve if sku_top_reserve is not None else "auto"
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](
                blob,
                board_dts=None,
                board_reserved=board_reserved,
                sku_top_reserve=py_mode,
                reject_reserved_overlap=reject_overlap,
                reject_unknown_reserved=reject_unknown,
                reject_unaligned_reserved=reject_unaligned,
            )
        rc, c_out = self._run_c_parse(
            blob,
            board_reserved=board_reserved,
            sku_top_reserve=sku_top_reserve,
            reject_overlap=reject_overlap,
            reject_unknown=reject_unknown,
            reject_unaligned=reject_unaligned,
        )
        self.assertEqual(rc, 1, f"C unexpectedly accepted invalid FDT: {c_out}")
        self.assertFalse(c_out["ok"])
        return c_out

    def test_c_self_test(self) -> None:
        res = subprocess.run([str(self._bin), "--self-test"], capture_output=True, text=True, check=True)
        self.assertTrue(json.loads(res.stdout)["ok"])

    def test_synthetic_8g_and_unaligned_buffer_parity(self) -> None:
        blob = make_synthetic_8g_fdt()
        self._assert_parse_parity(
            blob,
            board_reserved=SYN_BOARD_RESERVED,
            reject_overlap=True,
            reject_unknown=True,
            unaligned_fdt=True,
        )

    def test_synthetic_12g_and_cross_sku_hole_shift_parity(self) -> None:
        py8, c8 = self._assert_parse_parity(make_synthetic_8g_fdt(), board_reserved=SYN_BOARD_RESERVED)
        py12, c12 = self._assert_parse_parity(make_synthetic_12g_fdt(), board_reserved=SYN_BOARD_RESERVED)
        self.assertEqual(len(c8["banks"]), 2)
        self.assertEqual(len(c12["banks"]), 3)
        self.assertEqual(c8["dram_size"], 8 * (1 << 30))
        self.assertEqual(c12["dram_size"], 12 * (1 << 30))
        hole_12g = [[0x8B7E00000, 0x8B8000000]]
        self.assertEqual(DYN["subtract"](hole_12g, c8["main"]), [])
        self.assertEqual(DYN["subtract"](hole_12g, c12["main"]), hole_12g)
        self.assertEqual(py8["main"], c8["main"])
        self.assertEqual(py12["main"], c12["main"])

    def test_12g_top_1mib_policy_parity(self) -> None:
        top_guard = [0xAFFF00000, 0xB00000000]
        raw12_blob = make_synthetic_12g_fdt(include_top_guard=False)
        guarded12_blob = make_synthetic_12g_fdt(include_top_guard=True)
        fdt8_blob = make_synthetic_8g_fdt()

        # Default (flags=0 -> auto) on 12 GB without top_guard reserves 0xafff00000..0xb00000000.
        _, c12_auto = self._assert_parse_parity(raw12_blob, board_reserved=SYN_BOARD_RESERVED)
        self.assertEqual(c12_auto["info"]["sku_top_reserved_count"], 1)
        self.assertEqual(c12_auto["main_base"] + c12_auto["main_span"], 0xAFFF00000)
        self.assertEqual(c12_auto["main_span"], 0x27FF00000)
        self.assertIn(top_guard, c12_auto["reserved"])
        self.assertEqual(DYN["subtract"](c12_auto["main"], [top_guard]), c12_auto["main"])

        # Explicit '12g' matches 'auto'; FDT already containing top_guard is idempotent.
        _, c12_forced = self._assert_parse_parity(
            raw12_blob, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="12g"
        )
        self.assertEqual(c12_forced["main"], c12_auto["main"])
        self.assertEqual(c12_forced["reserved"], c12_auto["reserved"])
        _, c12_idemp = self._assert_parse_parity(
            guarded12_blob, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        self.assertEqual(c12_idemp["reserved"].count(top_guard), 1)
        self.assertEqual(c12_idemp["main"], c12_auto["main"])
        self.assertEqual(c12_idemp["info"]["sku_top_reserved_count"], 1)

        # Split and partial top guards in FDT still yield exact single [0xafff00000, 0xb00000000).
        for label, resv_extra in (
            (
                "split_top_guard",
                [
                    ("tg0@afff00000", [("reg", reg_pairs((0xAFFF00000, 0x80000))), ("no-map", b"")], []),
                    ("tg1@afff80000", [("reg", reg_pairs((0xAFFF80000, 0x80000))), ("no-map", b"")], []),
                ],
            ),
            (
                "partial_top_guard",
                [("tg@afff00000", [("reg", reg_pairs((0xAFFF00000, 0x80000))), ("no-map", b"")], [])],
            ),
        ):
            with self.subTest(case=label):
                blob = make_base_fdt_for_negative(
                    ddr_props=[
                        ("region0", reg_pairs((0x80000000, 0x80000000))),
                        ("region1", reg_pairs((0x880000000, 0x100000000))),
                        ("region2", reg_pairs((0x980000000, 0x180000000))),
                    ],
                    mem_nodes=[
                        (
                            "memory",
                            [
                                ("device_type", b"memory\0"),
                                ("reg", reg_pairs((0x80000000, 0x80000000), (0x880000000, 0x280000000))),
                            ],
                            [],
                        )
                    ],
                    resv_children=resv_extra,
                )
                _, c_res = self._assert_parse_parity(blob, sku_top_reserve="auto")
                self.assertEqual(c_res["reserved"], [top_guard])
                self.assertEqual(c_res["main_base"] + c_res["main_span"], 0xAFFF00000)

        # Explicit 'none' exposes the raw FDT view ending at 0xb00000000.
        _, c12_none = self._assert_parse_parity(
            raw12_blob, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="none"
        )
        self.assertEqual(c12_none["info"]["sku_top_reserved_count"], 0)
        self.assertEqual(c12_none["main_base"] + c12_none["main_span"], 0xB00000000)
        self.assertNotIn(top_guard, c12_none["reserved"])

        # 8 GB never adds top_guard under 'auto', and fails closed under '12g'.
        _, c8_auto = self._assert_parse_parity(fdt8_blob, board_reserved=SYN_BOARD_RESERVED)
        self.assertEqual(c8_auto["info"]["sku_top_reserved_count"], 0)
        self.assertEqual(c8_auto["main_base"] + c8_auto["main_span"], 0xA00000000)
        self.assertNotIn(top_guard, c8_auto["reserved"])
        c8_bad = self._assert_rejected_by_both(
            fdt8_blob, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="12g"
        )
        self.assertEqual(c8_bad["status"], "sku top reserve 12g geometry mismatch")

        # Non-SM8635 12 GiB geometry (ending at 0xc00000000) never adds top_guard under 'auto', fails closed under '12g'.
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
        _, c_other12 = self._assert_parse_parity(other12)
        self.assertEqual(c_other12["info"]["sku_top_reserved_count"], 0)
        c_other_bad = self._assert_rejected_by_both(other12, sku_top_reserve="12g")
        self.assertEqual(c_other_bad["status"], "sku top reserve 12g geometry mismatch")

        # 12 GiB geometry whose top bank starts above 0xafff00000 also does not match SM8635 12G rule.
        split_tail12 = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x80000000, 0x80000000))),
                ("region1", reg_pairs((0x880000000, 0x27FF80000))),
                ("region2", reg_pairs((0xAFFF80000, 0x80000))),
            ],
            mem_nodes=[
                (
                    "memory",
                    [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x80000000), (0x880000000, 0x280000000)))],
                    [],
                )
            ],
        )
        _, c_tail12 = self._assert_parse_parity(split_tail12)
        self.assertEqual(c_tail12["info"]["sku_top_reserved_count"], 0)
        c_tail_bad = self._assert_rejected_by_both(split_tail12, sku_top_reserve="12g")
        self.assertEqual(c_tail_bad["status"], "sku top reserve 12g geometry mismatch")

    def test_board_dts_regions_passed_dynamically_exclude_all(self) -> None:
        _, board_regions = DYN["load_board_reserved"](BOARD_DTS)
        stripped = make_base_fdt_for_negative(resv_children=())
        _, c_out = self._assert_parse_parity(stripped, board_reserved=board_regions)
        usable = c_out["outside"] + c_out["main"]
        for r in board_regions:
            self.assertEqual(DYN["subtract"](usable, [r]), DYN["merge"](usable))

    def test_reusable_nomap_overlap_unknown_unaligned_policies(self) -> None:
        # no-map + reusable coexist -> always rejected.
        both_blob = make_base_fdt_for_negative(
            resv_children=[("bad@900000000", [("reg", reg_pairs((0x900000000, 0x100000))), ("no-map", b""), ("reusable", b"")], [])]
        )
        self._assert_rejected_by_both(both_blob)

        # reusable and no-map individually are both conservatively retained.
        split_blob = make_base_fdt_for_negative(
            resv_children=[
                ("nm@900000000", [("reg", reg_pairs((0x900000000, 0x100000))), ("no-map", b"")], []),
                ("ru@901000000", [("reg", reg_pairs((0x901000000, 0x200000))), ("reusable", b"")], []),
            ]
        )
        _, c_split = self._assert_parse_parity(split_blob)
        self.assertEqual(c_split["excluded"], [[0x900000000, 0x900100000], [0x901000000, 0x901200000]])

        # Unknown reserved node: tracked by default, rejected in strict mode.
        unk_blob = make_base_fdt_for_negative(
            resv_children=[("mystery_node", [("compatible", b"vendor,mystery\0")], [])]
        )
        self._assert_parse_parity(unk_blob)
        self._assert_rejected_by_both(unk_blob, reject_unknown=True)

        # Overlapping static reserved nodes: union-merged by default, rejected in strict mode.
        ov_blob = make_base_fdt_for_negative(
            resv_children=[
                ("r1@900000000", [("reg", reg_pairs((0x900000000, 0x200000))), ("no-map", b"")], []),
                ("r2@900100000", [("reg", reg_pairs((0x900100000, 0x200000))), ("reusable", b"")], []),
            ]
        )
        self._assert_parse_parity(ov_blob)
        self._assert_rejected_by_both(ov_blob, reject_overlap=True)

        # Unaligned reservation: rounded outward by default, rejected in strict mode.
        unaligned_rsv = make_base_fdt_for_negative(
            resv_children=[("half@81600000", [("reg", reg_pairs((0x81600000, 0x800))), ("no-map", b"")], [])]
        )
        self._assert_parse_parity(unaligned_rsv)
        self._assert_rejected_by_both(unaligned_rsv, reject_unaligned=True)
        # Also unaligned board_reserved rejected in strict mode.
        self._assert_rejected_by_both(
            make_base_fdt_for_negative(),
            board_reserved=[[0x81600000, 0x81600800]],
            reject_unaligned=True,
        )

    def test_fd_map_dedup_splitboot_and_conflicts_parity(self) -> None:
        blob = make_synthetic_8g_fdt()
        _, layout, _ = DYN["extract_from_fdt"](
            blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )

        base_with_fd_reserved = [
            {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7100000, "kind": "Fixed", "uncached": True},
            {"name": "Kernel", "start": 0xA8000000, "end": 0xC0000000, "kind": "SplitBoot", "uncached": False},
            {"name": "DXE_Heap", "start": 0xC0000000, "end": 0xD3A00000, "kind": "DXE_Heap", "uncached": False},
            {"name": "LowHold", "start": 0x81600000, "end": 0x82000000, "kind": "Fixed", "uncached": True},
        ]
        for label, regions, ramoops in (
            ("dedup_with_fd_reserved", base_with_fd_reserved, SYN_RAMOOPS),
            ("append_without_fd_reserved", base_with_fd_reserved[1:], SYN_RAMOOPS),
        ):
            with self.subTest(case=label):
                py_rows, py_elig = DYN["plan_fd_map"](layout, regions, ramoops)
                rc, c_out = self._run_c_fd_plan(
                    blob, regions, ramoops, board_reserved=SYN_BOARD_RESERVED
                )
                self.assertEqual(rc, 0, f"C rejected valid fd_plan: {c_out}")
                self.assertEqual(c_out["rows"], py_rows)
                self.assertEqual(c_out["outside_eligible"], py_elig)
                if label == "dedup_with_fd_reserved":
                    self.assertEqual([r for r in c_out["rows"] if r["name"] == "Ramoops"], [])
                else:
                    self.assertEqual(len([r for r in c_out["rows"] if r["name"] == "Ramoops"]), 1)
                # Fixed low-RAM overlap must be removed from outside_eligible.
                self.assertEqual(DYN["subtract"](c_out["outside_eligible"], [[0x81600000, 0x82000000]]), c_out["outside_eligible"])

        # SplitBoot partially overlapping outside splits into Held + Boot.
        _, l12, _ = DYN["extract_from_fdt"](
            make_synthetic_12g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        split_regions = [
            {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7100000, "kind": "Fixed", "uncached": True},
            {"name": "BootWin", "start": 0xA7F00000, "end": 0xA8200000, "kind": "SplitBoot", "uncached": False},
            {"name": "DXE_Heap", "start": 0xC0000000, "end": 0xD3A00000, "kind": "DXE_Heap", "uncached": False},
        ]
        py_rows, py_elig = DYN["plan_fd_map"](l12, split_regions, SYN_RAMOOPS)
        rc, c_out = self._run_c_fd_plan(
            make_synthetic_12g_fdt(), split_regions, SYN_RAMOOPS, board_reserved=SYN_BOARD_RESERVED
        )
        self.assertEqual(rc, 0)
        self.assertEqual(c_out["rows"], py_rows)
        self.assertEqual(c_out["outside_eligible"], py_elig)

        # Conflict / fail-closed FD plan negative cases.
        fd_negatives = [
            (
                "cached_fd_reserved",
                [
                    {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7100000, "kind": "Fixed", "uncached": False},
                    *base_with_fd_reserved[1:],
                ],
                SYN_RAMOOPS,
                None,
            ),
            (
                "partial_fd_reserved",
                [
                    {"name": "FD_Reserved", "start": 0xA7000000, "end": 0xA7080000, "kind": "Fixed", "uncached": True},
                    *base_with_fd_reserved[1:],
                ],
                SYN_RAMOOPS,
                None,
            ),
            (
                "usable_overlaps_ramoops",
                [
                    {"name": "Clash", "start": 0xA7000000, "end": 0xA7100000, "kind": "Usable", "uncached": False},
                    *base_with_fd_reserved[1:],
                ],
                SYN_RAMOOPS,
                None,
            ),
            (
                "missing_dxe_heap_overlap",
                base_with_fd_reserved[:2],
                SYN_RAMOOPS,
                None,
            ),
            (
                "max_rows_exceeded",
                base_with_fd_reserved,
                SYN_RAMOOPS,
                3,
            ),
            (
                "overlapping_ddr_base_rows",
                [
                    *base_with_fd_reserved,
                    {"name": "DupFixed", "start": 0xA7080000, "end": 0xA7200000, "kind": "Fixed", "uncached": True},
                ],
                SYN_RAMOOPS,
                None,
            ),
        ]
        for label, regions, ramoops, max_rows in fd_negatives:
            with self.subTest(case=label):
                kwargs = {"max_rows": max_rows} if max_rows is not None else {}
                with self.assertRaises(MemoryLayoutError):
                    DYN["plan_fd_map"](layout, regions, ramoops, **kwargs)
                rc, c_out = self._run_c_fd_plan(
                    blob, regions, ramoops, board_reserved=SYN_BOARD_RESERVED, max_rows=max_rows
                )
                self.assertEqual(rc, 1, f"C unexpectedly accepted {label}: {c_out}")
                self.assertFalse(c_out["ok"])

    def test_boundaries_version_adjacent_banks_and_depth(self) -> None:
        # FDT v16 accepted.
        v16 = build_fdt_raw(
            (
                "",
                [("#address-cells", u32(2)), ("#size-cells", u32(2))],
                [
                    ("ddr-regions", [("region0", reg_pairs((0x880000000, 0x100000000)))], []),
                    ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x100000000)))], []),
                    ("reserved-memory", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
                ],
            ),
            version=16,
            last_comp_version=16,
        )
        self._assert_parse_parity(v16)

        # Adjacent banks merged during HLOS containment check.
        adj = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x880000000, 0x80000000))),
                ("region1", reg_pairs((0x900000000, 0x80000000))),
            ],
            mem_nodes=[
                ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x100000000)))], [])
            ],
        )
        self._assert_parse_parity(adj)

        # Duplicate region0 property in /ddr-regions obeys overwrite semantics.
        dup_ddr = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x880000000, 0x40000000))),
                ("region0", reg_pairs((0x880000000, 0x80000000))),
            ],
            mem_nodes=[
                ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x80000000)))], [])
            ],
        )
        self._assert_parse_parity(dup_ddr)

        # Deep ignored subtree: 20 levels valid; 253 nested under root (= total depth 255) valid; 254 (= 256) rejected.
        deep20 = ("leaf", [("p", u32(1))], [])
        for i in range(20):
            deep20 = (f"lvl-{i}", [("n", u32(i))], [deep20])
        self._assert_parse_parity(make_base_fdt_for_negative(extra_children=[deep20]))

        # Exact capacity boundaries: 16 banks, 128 outside runs, 64 main runs all accepted.
        banks16 = [(f"region{i}", reg_pairs((0x880000000 + i * 0x10000000, 0x10000000))) for i in range(16)]
        self._assert_parse_parity(
            make_base_fdt_for_negative(
                ddr_props=banks16,
                mem_nodes=[
                    ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x880000000, 0x10000000)))], [])
                ],
            )
        )
        low128 = [(0x80000000 + i * 0x2000, 0x1000) for i in range(128)]
        self._assert_parse_parity(
            make_base_fdt_for_negative(
                mem_nodes=[
                    ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs(*low128, (0x880000000, 0x100000000)))], [])
                ]
            )
        )
        high64 = [(0x880000000 + i * 0x200000, 0x100000) for i in range(64)]
        self._assert_parse_parity(
            make_base_fdt_for_negative(
                mem_nodes=[
                    ("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0x80000000, 0x80000000), *high64))], [])
                ]
            )
        )

        # Raw free interval straddling 4 GiB that shrinks to empty is accepted.
        tiny_straddle = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x80000000, 0x80000000))),
                ("region1", reg_pairs((0x100000000, 0x100000000))),
            ],
            mem_nodes=[
                (
                    "memory",
                    [
                        ("device_type", b"memory\0"),
                        ("reg", reg_pairs((0xFFFFF800, 0x1000), (0x100200000, 0x10000000))),
                    ],
                    [],
                )
            ],
        )
        self._assert_parse_parity(tiny_straddle)

        # Max walk depth boundary: 255 nested under root (depth 256 total) accepted; 256 nested rejected.
        for extra_levels, should_pass in ((255, True), (256, False)):
            node_hdr = bytearray()
            for _ in range(extra_levels):
                node_hdr.extend(struct.pack(">I", 1) + b"a\0\0\0")
            for _ in range(extra_levels):
                node_hdr.extend(struct.pack(">I", 2))
            deep_struct = (
                struct.pack(">I", 1)
                + b"\0\0\0\0"
                + struct.pack(">III", 3, 4, 0)
                + u32(2)
                + struct.pack(">III", 3, 4, 15)
                + u32(2)
                + struct.pack(">I", 1)
                + b"ddr-regions\0"
                + struct.pack(">III", 3, 16, 27)
                + reg_pairs((0x880000000, 0x10000000))
                + struct.pack(">I", 2)
                + struct.pack(">I", 1)
                + b"memory\0\0"
                + struct.pack(">III", 3, 7, 35)
                + b"memory\0\0"
                + struct.pack(">III", 3, 16, 47)
                + reg_pairs((0x880000000, 0x10000000))
                + struct.pack(">I", 2)
                + struct.pack(">I", 1)
                + b"reserved-memory\0"
                + struct.pack(">III", 3, 4, 0)
                + u32(2)
                + struct.pack(">III", 3, 4, 15)
                + u32(2)
                + struct.pack(">I", 2)
                + bytes(node_hdr)
                + struct.pack(">I", 2)
                + struct.pack(">I", 9)
            )
            strings = b"#address-cells\0#size-cells\0region0\0device_type\0reg\0"
            # Verify offsets match string positions above.
            assert strings[0:15] == b"#address-cells\0"
            assert strings[15:27] == b"#size-cells\0"
            assert strings[27:35] == b"region0\0"
            assert strings[35:47] == b"device_type\0"
            assert strings[47:51] == b"reg\0"
            deep_blob = build_fdt_raw(
                ("", [], []),
                struct_bytes_override=deep_struct,
                strings_bytes_override=strings,
            )
            if should_pass:
                self._assert_parse_parity(deep_blob)
            else:
                self._assert_rejected_by_both(deep_blob)

    def test_negative_and_adversarial_cases_cross_checked(self) -> None:
        cases: dict[str, bytes] = {
            "bad_magic": build_fdt(("", [], []), magic=0xDEADBEEF),
            "truncated_header": b"\xd0\x0d\xfe\xed" + b"\x00" * 16,
            "missing_end_token": build_fdt(
                ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
                include_end_token=False,
            ),
            "unterminated_rsvmap": build_fdt(
                ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
                mem_reserves=((0x81000000, 0x1000),),
                terminate_rsvmap=False,
            ),
            "missing_ddr_regions": make_base_fdt_for_negative(include_ddr=False),
            "empty_ddr_regions": make_base_fdt_for_negative(ddr_props=[]),
            "zero_only_ddr_bank": make_base_fdt_for_negative(ddr_props=[("region0", reg_pairs((0, 0)))]),
            "short_ddr_prop": make_base_fdt_for_negative(ddr_props=[("region0", b"\x00" * 8)]),
            "missing_reserved_memory": make_base_fdt_for_negative(include_resv=False),
            "missing_memory_node": make_base_fdt_for_negative(mem_nodes=[]),
            "zero_only_memory_node": make_base_fdt_for_negative(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", reg_pairs((0, 0)))], [])]
            ),
            "enabled_memory_missing_reg": make_base_fdt_for_negative(
                mem_nodes=[("memory", [("device_type", b"memory\0")], [])]
            ),
            "empty_status_memory": make_base_fdt_for_negative(
                mem_nodes=[
                    ("memory", [("device_type", b"memory\0"), ("status", b"\0"), ("reg", reg_pairs((0x880000000, 0x10000000)))], [])
                ]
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
            "misaligned_resv_reg": make_base_fdt_for_negative(
                resv_children=[("badreg@900000000", [("reg", b"\x00" * 12)], [])]
            ),
            "u64_overflow_bank": make_base_fdt_for_negative(
                ddr_props=[("region0", reg_pairs((0xFFFFFFFFFFFFF000, 0x2000)))]
            ),
            "u64_overflow_memreserve": make_base_fdt_for_negative(
                mem_reserves=((0xFFFFFFFFFFFFF000, 0x1000),)
            ),
            "u64_overflow_resv_round": make_base_fdt_for_negative(
                resv_children=[("top@fffffffffffff000", [("reg", reg_pairs((0xFFFFFFFFFFFFF000, 0xFFF)))], [])]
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
            "too_many_outside_runs": make_base_fdt_for_negative(
                mem_nodes=[
                    (
                        "memory",
                        [
                            ("device_type", b"memory\0"),
                            (
                                "reg",
                                reg_pairs(
                                    *[(0x80000000 + i * 0x2000, 0x1000) for i in range(129)],
                                    (0x880000000, 0x100000000),
                                ),
                            ),
                        ],
                        [],
                    )
                ]
            ),
            "too_many_main_runs": make_base_fdt_for_negative(
                mem_nodes=[
                    (
                        "memory",
                        [
                            ("device_type", b"memory\0"),
                            (
                                "reg",
                                reg_pairs(
                                    (0x80000000, 0x80000000),
                                    *[(0x880000000 + i * 0x200000, 0x100000) for i in range(65)],
                                ),
                            ),
                        ],
                        [],
                    )
                ]
            ),
            "zero_len_memreserve_nonzero_base": make_base_fdt_for_negative(mem_reserves=((0x81000000, 0),)),
            "bad_version_v15": build_fdt(("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []), version=15),
            "bad_last_comp_v18": build_fdt(
                ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []), last_comp_version=18
            ),
            "non_empty_root_name": build_fdt(("root", [("#address-cells", u32(2)), ("#size-cells", u32(2))], [])),
            "unbalanced_end_node": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">II", 2, 9),
                strings_bytes_override=b"",
            ),
            "unclosed_node_at_end": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">I", 1) + b"\0\0\0\0" + struct.pack(">I", 9),
                strings_bytes_override=b"",
            ),
            "unknown_token": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">I", 0xCAFEBABE),
                strings_bytes_override=b"",
            ),
            "non_ascii_string": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">I", 1) + b"\0\0\0\0" + struct.pack(">III", 3, 0, 0) + struct.pack(">II", 2, 9),
                strings_bytes_override=b"\xff\0",
            ),
            "prop_nameoff_oob": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">I", 1) + b"\0\0\0\0" + struct.pack(">III", 3, 0, 8) + struct.pack(">II", 2, 9),
                strings_bytes_override=b"a\0",
            ),
            "prop_val_oob": build_fdt_raw(
                ("", [], []),
                struct_bytes_override=struct.pack(">I", 1) + b"\0\0\0\0" + struct.pack(">III", 3, 64, 0) + struct.pack(">II", 2, 9),
                strings_bytes_override=b"a\0",
            ),
            "misaligned_rsvmap_off": build_fdt_raw(
                ("", [("#address-cells", u32(2)), ("#size-cells", u32(2))], []),
                off_rsv_align_pad=4,
            ),
        }

        good = bytearray(make_synthetic_8g_fdt())
        struct.pack_into(">I", good, 8, struct.unpack_from(">I", good, 8)[0] + 1)
        cases["misaligned_struct_off"] = bytes(good)

        huge = bytearray(make_synthetic_8g_fdt())
        struct.pack_into(">I", huge, 4, DYN["MAX_FDT_SIZE"] + 4)
        cases["oversized_fdt"] = bytes(huge)

        trunc_total = bytearray(make_synthetic_8g_fdt())
        struct.pack_into(">I", trunc_total, 4, len(trunc_total) + 4)
        cases["totalsize_exceeds_buf"] = bytes(trunc_total)

        for name, blob in cases.items():
            with self.subTest(case=name):
                self._assert_rejected_by_both(blob)

        # Board-fixed reservation leaked case (if a synthetic caller passes an unaligned edge
        # or if FDT is valid — note physical_layout subtracts board_reserved so leak is impossible
        # in normal parse; check malformed board_reserved start >= end rejected by both).
        with self.assertRaises(MemoryLayoutError):
            DYN["extract_from_fdt"](
                make_base_fdt_for_negative(),
                board_dts=None,
                board_reserved=[[0x900000000, 0x900000000]],
                sku_top_reserve="auto",
            )
        rc, c_bad_rsv = self._run_c_parse(
            make_base_fdt_for_negative(), board_reserved=[[0x900000000, 0x900000000]]
        )
        self.assertEqual(rc, 1)
        self.assertFalse(c_bad_rsv["ok"])

        # Exact 16 MiB totalsize FDT accepted (with zero-padded tail).
        base_ok = make_synthetic_8g_fdt()
        padded_16m = base_ok + bytes(DYN["MAX_FDT_SIZE"] - len(base_ok))
        padded_16m = bytearray(padded_16m)
        struct.pack_into(">I", padded_16m, 4, DYN["MAX_FDT_SIZE"])
        self._assert_parse_parity(bytes(padded_16m), board_reserved=SYN_BOARD_RESERVED)

    def test_muyu_memory_py_12g_policy_and_c_oracle_parity(self) -> None:
        top_guard = [0xAFFF00000, 0xB00000000]
        board_regions = STATIC["board_reserved"]()
        raw12_blob = make_synthetic_12g_fdt(include_top_guard=False)
        guarded12_blob = make_synthetic_12g_fdt(include_top_guard=True)
        fdt8_blob = make_synthetic_8g_fdt()

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            raw12_dtb = root / "raw12.dtb"
            guarded12_dtb = root / "guarded12.dtb"
            fdt8_dtb = root / "fdt8.dtb"
            raw12_dtb.write_bytes(raw12_blob)
            guarded12_dtb.write_bytes(guarded12_blob)
            fdt8_dtb.write_bytes(fdt8_blob)

            # (a) 12G live FDT without top_guard -> main_span == 0x27ff00000.
            raw12_json = root / "raw12.json"
            proc = subprocess.run(
                [sys.executable, "-B", str(REPO / "tools/muyu-memory.py"),
                 "--fdt", str(raw12_dtb), "--output", str(raw12_json)],
                capture_output=True, text=True, check=True,
            )
            self.assertEqual(proc.returncode, 0)
            l12_raw = STATIC["load"](raw12_json)
            self.assertEqual(l12_raw["main_span"], 0x27FF00000)
            self.assertEqual(l12_raw["main_base"] + l12_raw["main_span"], 0xAFFF00000)
            self.assertIn(top_guard, l12_raw["reserved"])
            self.assertEqual(l12_raw["reserved"].count(top_guard), 1)

            # (b) 12G JSON already containing top_guard -> unchanged, no duplication.
            guarded12_json = root / "guarded12.json"
            guarded12_extracted = STATIC["extract"](guarded12_dtb, sku_top_reserve="auto")
            self.assertIn(top_guard, guarded12_extracted["reserved"])
            self.assertEqual(guarded12_extracted["reserved"].count(top_guard), 1)
            guarded12_json.write_text(json.dumps(guarded12_extracted, indent=2) + "\n", encoding="utf-8")
            l12_guarded = STATIC["load"](guarded12_json)
            self.assertEqual(l12_guarded["reserved"].count(top_guard), 1)
            for field in ("banks", "granted", "reserved", "main", "excluded", "outside", "main_base", "main_span"):
                self.assertEqual(l12_guarded[field], l12_raw[field], f"idempotence mismatch in {field}")

            # Legacy 12G JSON extracted with --sku-top-reserve none still gets top_guard on load(auto).
            legacy12_json = root / "legacy12.json"
            subprocess.run(
                [sys.executable, "-B", str(REPO / "tools/muyu-memory.py"),
                 "--fdt", str(raw12_dtb), "--sku-top-reserve", "none", "--output", str(legacy12_json)],
                capture_output=True, text=True, check=True,
            )
            self.assertNotIn(top_guard, json.loads(legacy12_json.read_text())["reserved"])
            l12_legacy_loaded = STATIC["load"](legacy12_json)
            self.assertEqual(l12_legacy_loaded["main_span"], 0x27FF00000)
            self.assertEqual(l12_legacy_loaded["reserved"], l12_raw["reserved"])

            # (c) 8G FDT -> never adds top_guard.
            json8_path = root / "fdt8.json"
            subprocess.run(
                [sys.executable, "-B", str(REPO / "tools/muyu-memory.py"),
                 "--fdt", str(fdt8_dtb), "--output", str(json8_path)],
                capture_output=True, text=True, check=True,
            )
            l8 = STATIC["load"](json8_path)
            self.assertNotIn(top_guard, l8["reserved"])
            self.assertEqual(l8["main_base"] + l8["main_span"], 0xA00000000)

            # (d) 8G + explicit 12g -> fail closed (both API and CLI).
            with self.assertRaises(ValueError):
                STATIC["extract"](fdt8_dtb, sku_top_reserve="12g")
            with self.assertRaises(ValueError):
                STATIC["load"](json8_path, sku_top_reserve="12g")
            bad_out = root / "should_not_exist.json"
            bad_proc = subprocess.run(
                [sys.executable, "-B", str(REPO / "tools/muyu-memory.py"),
                 "--fdt", str(fdt8_dtb), "--sku-top-reserve", "12g", "--output", str(bad_out)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_proc.returncode, 0)
            self.assertFalse(bad_out.exists())

            # (e) Python (tools/muyu-memory.py) and C oracle parity on identical FDT inputs.
            for label, blob, py_layout in (
                ("raw12", raw12_blob, l12_raw),
                ("guarded12", guarded12_blob, l12_guarded),
                ("8g", fdt8_blob, l8),
            ):
                with self.subTest(case=label):
                    rc, c_out = self._run_c_parse(blob, board_reserved=board_regions)
                    self.assertEqual(rc, 0, c_out)
                    for field in ("main_base", "main_span", "excluded", "banks", "granted", "reserved", "main", "outside"):
                        self.assertEqual(py_layout[field], c_out[field], f"{label} mismatch in {field}")

    def test_verify_boot_bundle_memory_and_pack_guard(self) -> None:
        make_adt_node = ORACLE["make_adt_node"]
        board_regions = STATIC["board_reserved"]()
        raw12_blob = make_synthetic_12g_fdt(include_top_guard=False)
        _, layout12, _ = DYN["extract_from_fdt"](
            raw12_blob, board_dts=None, board_reserved=board_regions, sku_top_reserve="auto"
        )
        _, layout12_raw, _ = DYN["extract_from_fdt"](
            raw12_blob, board_dts=None, board_reserved=board_regions, sku_top_reserve="none"
        )

        adt_template = make_adt_node(
            [("name", b"device-tree\0")],
            [
                make_adt_node(
                    [
                        ("name", b"chosen\0"),
                        ("dram-base", struct.pack("<Q", 0)),
                        ("dram-size", struct.pack("<Q", 0)),
                    ],
                    [make_adt_node([("name", b"memory-map\0")])],
                )
            ],
        )
        kc_stub = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, 0, 0, 0, 0) + b"\x00" * 32

        def build_bundle(layout: dict) -> bytes:
            tree = STATIC["update_adt"](adt_template, layout)
            fields = [kc_stub, tree, b"SEED", b"TRST"]
            return struct.pack("<4I1024s", *map(len, fields), b"-v") + b"".join(fields)

        good_bundle = build_bundle(layout12)
        bad_size_bundle = build_bundle(layout12_raw)
        bad_excl_layout = {**layout12, "excluded": []}
        bad_excl_bundle = build_bundle(bad_excl_layout)
        bad_out_layout = {**layout12, "outside": layout12["outside"][:-1]}
        bad_out_bundle = build_bundle(bad_out_layout)

        report = DYN["verify_boot_bundle_memory"](good_bundle, layout12)
        self.assertTrue(report["verified"])
        self.assertEqual(report["main_span"], hex(0x27FF00000))

        # Embedded ANDROID! boot.img form is also verified.
        boot_img = bytearray(4096)
        boot_img[:8] = b"ANDROID!"
        boot_img.extend(good_bundle)
        self.assertTrue(DYN["verify_boot_bundle_memory"](bytes(boot_img), layout12)["verified"])

        for label, bad_blob, needle in (
            ("main_span_280", bad_size_bundle, "darwinboot-memory-size mismatch"),
            ("excluded", bad_excl_bundle, "darwinboot-memory-excluded mismatch"),
            ("outside", bad_out_bundle, "darwinboot-memory-outside mismatch"),
        ):
            with self.subTest(case=label):
                with self.assertRaises(DYN["LayoutMismatchError"]) as ctx:
                    DYN["verify_boot_bundle_memory"](bad_blob, layout12)
                self.assertIn(needle, str(ctx.exception))

        build_mod = runpy.run_path(str(REPO / "tools/build"))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dtb12 = root / "live12.dtb"
            dtb12.write_bytes(raw12_blob)
            mem12 = root / "mem12.json"
            mem12.write_text(json.dumps({k: layout12[k] for k in ("banks", "granted", "reserved")}), encoding="utf-8")
            good_path = root / "BOOT-good.BIN"
            bad_path = root / "BOOT-bad.BIN"
            good_path.write_bytes(good_bundle)
            bad_path.write_bytes(bad_size_bundle)

            self.assertTrue(build_mod["verify_packed_boot_memory"](good_path, dtb12, mem12)["verified"])
            with self.assertRaises(SystemExit):
                build_mod["verify_packed_boot_memory"](bad_path, dtb12, mem12)

            # Pre-ABL static DTB (missing /ddr-regions) falls back to memory_map with auto 12G rule.
            pre_abl_dtb = root / "pre_abl.dtb"
            pre_abl_dtb.write_bytes(make_base_fdt_for_negative(include_ddr=False))
            self.assertTrue(build_mod["verify_packed_boot_memory"](good_path, pre_abl_dtb, mem12)["verified"])
            with self.assertRaises(SystemExit):
                build_mod["verify_packed_boot_memory"](bad_path, pre_abl_dtb, mem12)

            # Non-PreInjectedFdtError (bad magic) must NOT fall back to memory_map.
            bad_magic_dtb = root / "bad_magic.dtb"
            bad_magic_bytes = bytearray(raw12_blob)
            bad_magic_bytes[:4] = b"\xde\xad\xbe\xef"
            bad_magic_dtb.write_bytes(bytes(bad_magic_bytes))
            with self.assertRaises(SystemExit) as ctx:
                build_mod["verify_packed_boot_memory"](good_path, bad_magic_dtb, mem12)
            self.assertIn("DTB memory layout validation failed", str(ctx.exception))

            # CLI verification on both tools/muyu-memory.py and tools/muyu_memory_dynamic.py.
            for tool in ("tools/muyu-memory.py", "tools/muyu_memory_dynamic.py"):
                ok_res = subprocess.run(
                    [sys.executable, "-B", str(REPO / tool), "--fdt", str(dtb12), "--verify-bundle", str(good_path)],
                    capture_output=True, text=True,
                )
                self.assertEqual(ok_res.returncode, 0, ok_res.stderr)
                fail_res = subprocess.run(
                    [sys.executable, "-B", str(REPO / tool), "--fdt", str(dtb12), "--verify-bundle", str(bad_path)],
                    capture_output=True, text=True,
                )
                self.assertNotEqual(fail_res.returncode, 0)
                self.assertIn("darwinboot-memory-size mismatch", fail_res.stderr)

    def test_sku_top_reserve_required_and_typed_exceptions(self) -> None:
        raw12_blob = make_synthetic_12g_fdt(include_top_guard=False)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dtb_p = root / "raw12.dtb"
            dtb_p.write_bytes(raw12_blob)
            json_p = root / "raw12.json"
            json_p.write_text(
                json.dumps({"banks": [[0x80000000, 0x100000000]], "granted": [[0x80000000, 0x100000000]], "reserved": []}),
                encoding="utf-8",
            )
            with self.assertRaises(TypeError):
                DYN["sku_top_reservations"]([[0x80000000, 0x100000000]])
            with self.assertRaises(TypeError):
                DYN["physical_layout"]([], [], [])
            with self.assertRaises(TypeError):
                DYN["extract_from_fdt"](raw12_blob, board_dts=None)
            with self.assertRaises(TypeError):
                DYN["load_json_layout"](json_p, board_dts=None)
            with self.assertRaises(TypeError):
                STATIC["extract"](dtb_p)
            with self.assertRaises(TypeError):
                STATIC["physical_layout"]([], [], [])

        # Pre-ABL / unpopulated FDT cases must raise PreInjectedFdtError (subclass of MemoryLayoutError).
        self.assertTrue(issubclass(DYN["PreInjectedFdtError"], MemoryLayoutError))
        self.assertTrue(issubclass(DYN["LayoutMismatchError"], MemoryLayoutError))
        self.assertTrue(issubclass(DYN["LiveFdtError"], MemoryLayoutError))

        pre_cases = {
            "missing_ddr": make_base_fdt_for_negative(include_ddr=False),
            "missing_resv": make_base_fdt_for_negative(include_resv=False),
            "empty_ddr": make_base_fdt_for_negative(ddr_props=[]),
            "zero_mem": make_base_fdt_for_negative(
                mem_nodes=[("memory", [("device_type", b"memory\0"), ("reg", ORACLE["reg_pairs"]((0, 0)))], [])]
            ),
        }
        for name, blob in pre_cases.items():
            with self.subTest(pre_injected=name):
                with self.assertRaises(DYN["PreInjectedFdtError"]):
                    DYN["extract_from_fdt"](blob, board_dts=None, sku_top_reserve="auto")

        # Non-pre-injected error (e.g. bad magic) must NOT be caught as PreInjectedFdtError.
        bad_magic = bytearray(raw12_blob)
        bad_magic[:4] = b"\xde\xad\xbe\xef"
        with self.assertRaises(MemoryLayoutError) as ctx:
            DYN["extract_from_fdt"](bytes(bad_magic), board_dts=None, sku_top_reserve="auto")
        self.assertNotIsInstance(ctx.exception, DYN["PreInjectedFdtError"])

    def test_validate_pack_dtb_rejects_live_fdt_and_accepts_stock(self) -> None:
        build_fdt = ORACLE["build_fdt"]
        reg_pairs = ORACLE["reg_pairs"]
        u32 = ORACLE["u32"]

        def make_stock(*, mem_name="memory", mem_reg=(0, 0), chosen_extra=(), bootargs=b"loglevel=6\0", pad_to=0):
            chosen_props = [("stdout-path", b"/soc/uart\0"), ("bootargs", bootargs), *chosen_extra]
            tree = (
                "",
                [("#address-cells", u32(2)), ("#size-cells", u32(2))],
                [
                    ("ddr-regions", [], []),
                    (mem_name, [("device_type", b"memory\0"), ("reg", reg_pairs(mem_reg))], []),
                    ("chosen", chosen_props, []),
                ],
            )
            blob = build_fdt(tree)
            if pad_to and len(blob) < pad_to:
                buf = bytearray(blob) + bytes(pad_to - len(blob))
                struct.pack_into(">I", buf, 4, pad_to)
                return bytes(buf)
            return blob

        # Synthetic stock DTB passes.
        stock_blob = make_stock()
        report = DYN["validate_pack_dtb"](stock_blob)
        self.assertTrue(report["is_stock"])
        self.assertEqual(report["reasons"], [])

        # Individual synthetic negative triggers.
        negatives = {
            "nonzero_memory": make_stock(mem_reg=(0x80000000, 0x100000)),
            "nonzero_memory_at": make_stock(mem_name="memory@80000000", mem_reg=(0x80000000, 0x0)),
            "initrd_start": make_stock(chosen_extra=[("linux,initrd-start", struct.pack(">Q", 0xB57BD000))]),
            "initrd_end": make_stock(chosen_extra=[("linux,initrd-end", struct.pack(">Q", 0xB7FFF018))]),
            "kaslr_seed": make_stock(chosen_extra=[("kaslr-seed", b"\x00" * 8)]),
            "bootargs_marker": make_stock(bootargs=b"loglevel=6 bootconfig bootinfo.pureason=0x80001\0"),
            "oversized": make_stock(pad_to=DYN["STOCK_DTB_MAX_SIZE"] + 4),
        }
        for label, blob in negatives.items():
            with self.subTest(live_case=label):
                with self.assertRaises(DYN["LiveFdtError"]):
                    DYN["validate_pack_dtb"](blob)

        # Optional read-only images. An explicitly requested missing input is an error.
        def extract_android_dtb(path: Path) -> bytes:
            data = path.read_bytes()
            hdr_ver = struct.unpack_from("<I", data, 40)[0]
            self.assertEqual(hdr_ver, 2)
            k_sz, _, r_sz, _, s_sz, _, _, pg_sz = struct.unpack_from("<8I", data, 8)
            dtbo_sz = struct.unpack_from("<I", data, 1632)[0]
            dtb_sz = struct.unpack_from("<I", data, 1648)[0]
            align = lambda n: (n + pg_sz - 1) // pg_sz * pg_sz
            off = pg_sz + align(k_sz) + align(r_sz) + align(s_sz) + align(dtbo_sz)
            return data[off : off + dtb_sz]

        if stock_img := os.environ.get("MUYU_TEST_STOCK_BOOT_IMG"):
            real_stock = extract_android_dtb(Path(stock_img).expanduser())
            self.assertTrue(DYN["validate_pack_dtb"](real_stock)["is_stock"])
        if live_img := os.environ.get("MUYU_TEST_LIVE_BOOT_IMG"):
            real_live = extract_android_dtb(Path(live_img).expanduser())
            with self.assertRaises(DYN["LiveFdtError"]) as ctx:
                DYN["validate_pack_dtb"](real_live)
            msg = str(ctx.exception)
            self.assertIn("exceeds stock DTB cap", msg)
            self.assertIn("non-zero ABL-injected", msg)
            self.assertIn("linux,initrd-start", msg)
            self.assertIn("kaslr-seed", msg)

    def test_universal_staging_window_hole_free_on_8g_and_12g(self) -> None:
        base = STATIC["UNIVERSAL_STAGING_BASE"]
        end = STATIC["UNIVERSAL_STAGING_END"]
        size = STATIC["UNIVERSAL_STAGING_SIZE"]
        self.assertEqual((base, end, size), (0x880000000, 0x8AF900000, 0x2F900000))
        self.assertEqual(size, 761 * 1024 * 1024)

        sample_mem_c = (
            "STATIC CONST ARM_MEMORY_REGION_DESCRIPTOR_EX gDeviceMemoryDescriptorEx[] = {\n"
            '  {"DXE_Heap", 0xc0000000, 0x13a00000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},\n'
            '  {"FD_Reserved", 0xa7000000, 0x00100000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},\n'
            "  // Other Memory Regions\n"
            "  {0}\n"
            "};\n"
        )

        # Synthetic 8G and real-geometry synthetic 12G maps: default fd_map() emits one universal XNU_RAM window.
        syn12g_real_geom = make_base_fdt_for_negative(
            ddr_props=[
                ("region0", reg_pairs((0x80000000, 0x80000000))),
                ("region1", reg_pairs((0x880000000, 0x100000000))),
                ("region2", reg_pairs((0x980000000, 0x180000000))),
            ],
            mem_nodes=[
                (
                    "memory@0",
                    [
                        ("device_type", b"memory\0"),
                        (
                            "reg",
                            reg_pairs(
                                (0x81600000, 0x06A00000),
                                (0xA6000000, 0x59000000),
                                (0x880000000, 0x02F900000),
                                (0x8B0000000, 0x007F00000),
                                (0x8B8100000, 0x001E00000),
                                (0x8C0000000, 0x240000000),
                            ),
                        ),
                    ],
                    [],
                )
            ],
        )
        for label, blob in (("syn8g", make_synthetic_8g_fdt()), ("syn12g_real_geom", syn12g_real_geom)):
            with self.subTest(case=label):
                _, layout, _ = DYN["extract_from_fdt"](
                    blob, board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
                )
                self.assertEqual(DYN["intersection"](layout["main"], base, end), [[base, end]])
                self.assertEqual(DYN["intersection"](layout["excluded"], base, end), [])
                self.assertEqual(DYN["intersection"](layout["reserved"], base, end), [])

                mapped_univ, _ = STATIC["fd_map"](layout, sample_mem_c)
                self.assertIn(f'{{"XNU_RAM", {base:#x}ULL, {size:#x}ULL,', mapped_univ)
                self.assertNotIn('"XNU_RAM1"', mapped_univ)

                mapped_legacy, _ = STATIC["fd_map"](layout, sample_mem_c, universal_staging=False)
                self.assertIn(f'{{"XNU_RAM", {layout["main"][0][0]:#x}ULL, {layout["main"][0][1] - layout["main"][0][0]:#x}ULL,', mapped_legacy)
                self.assertIn('"XNU_RAM1"', mapped_legacy)

        # Negative: oracle syn12g stops 1 MiB short at 0x8af800000 and must fail closed.
        _, layout_short12, _ = DYN["extract_from_fdt"](
            make_synthetic_12g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        with self.assertRaises(ValueError):
            STATIC["fd_map"](layout_short12, sample_mem_c)

        # Negative: hole or reserved overlap inside universal staging window must raise ValueError.
        _, layout8, _ = DYN["extract_from_fdt"](
            make_synthetic_8g_fdt(), board_dts=None, board_reserved=SYN_BOARD_RESERVED, sku_top_reserve="auto"
        )
        hole_layout = {
            **layout8,
            "main": [[0x880000000, 0x890000000], [0x890100000, 0x8B0000000]],
        }
        with self.assertRaises(ValueError):
            STATIC["fd_map"](hole_layout, sample_mem_c)

        excl_layout = {
            **layout8,
            "excluded": [[0x8AF800000, 0x8AF900000], *layout8["excluded"]],
        }
        with self.assertRaises(ValueError):
            STATIC["fd_map"](excl_layout, sample_mem_c)

        # Always cover the normalized CI map, with optional external captures.
        board_rsv = STATIC["board_reserved"]()
        for label, path in (
            ("ci_8g_json", REPO / "inputs/muyu-memory.json"),
            ("real_8g_json", os.environ.get("MUYU_TEST_MEMORY_8G")),
            ("real_12g_json", os.environ.get("MUYU_TEST_MEMORY_12G")),
        ):
            if path:
                with self.subTest(case=label):
                    layout = STATIC["load"](Path(path).expanduser(), sku_top_reserve="auto")
                    self.assertEqual(DYN["intersection"](layout["main"], base, end), [[base, end]])
                    self.assertEqual(DYN["intersection"](layout["banks"], base, end), [[base, end]])
                    self.assertEqual(DYN["intersection"](layout["granted"], base, end), [[base, end]])
                    self.assertEqual(DYN["intersection"](layout["excluded"], base, end), [])
                    self.assertEqual(DYN["intersection"](layout["reserved"], base, end), [])
                    mapped, _ = STATIC["fd_map"](layout, sample_mem_c)
                    self.assertIn(f'{{"XNU_RAM", {base:#x}ULL, {size:#x}ULL,', mapped)
                    self.assertNotIn('"XNU_RAM1"', mapped)

        if live_dtb := os.environ.get("MUYU_TEST_LIVE_FDT_12G"):
            with self.subTest(case="real_12g_live_fdt"):
                _, layout, _ = DYN["extract_from_fdt"](
                    Path(live_dtb).expanduser().read_bytes(), board_dts=None, board_reserved=board_rsv, sku_top_reserve="auto"
                )
                self.assertEqual(DYN["intersection"](layout["main"], base, end), [[base, end]])
                self.assertEqual(DYN["intersection"](layout["banks"], base, end), [[base, end]])
                self.assertEqual(DYN["intersection"](layout["granted"], base, end), [[base, end]])
                self.assertEqual(DYN["intersection"](layout["excluded"], base, end), [])
                self.assertEqual(DYN["intersection"](layout["reserved"], base, end), [])
                mapped, _ = STATIC["fd_map"](layout, sample_mem_c)
                self.assertIn(f'{{"XNU_RAM", {base:#x}ULL, {size:#x}ULL,', mapped)
                self.assertNotIn('"XNU_RAM1"', mapped)


if __name__ == "__main__":
    unittest.main()
