#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/lab/trace/to_perfetto.py."""
from __future__ import annotations

import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
MOD_PATH = REPO_ROOT / "tools" / "lab" / "trace" / "to_perfetto.py"
SPEC = importlib.util.spec_from_file_location("to_perfetto", MOD_PATH)
assert SPEC and SPEC.loader
to_perfetto = importlib.util.module_from_spec(SPEC)
sys.modules["to_perfetto"] = to_perfetto
SPEC.loader.exec_module(to_perfetto)


def _write_ring(path: Path, entries: list[tuple[int, int, int, int, int]], capacity: int = 64, numer: int = 125, denom: int = 3) -> None:
    # 125/3 ns per tick (24 MHz XO -> 1 ms = 24000 ticks)
    slots = [(0, 0, 0, 0, 0)] * capacity
    for i, e in enumerate(entries):
        slots[i % capacity] = e
    hdr = struct.pack(
        "<IIIIIIIIQQ",
        to_perfetto.ERHAI_TRACE_MAGIC,
        1,
        24,
        capacity,
        0,
        numer,
        denom,
        0,
        len(entries),
        entries[-1][0] if entries else 0,
    )
    buf = bytearray(hdr)
    for slot in slots:
        buf.extend(struct.pack("<QIIII", *slot))
    path.write_bytes(buf)


class TestToPerfetto(unittest.TestCase):
    def test_decode_wrapped_ring(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "ring.bin"
            entries = [(1000 + i * 100, 24, i, 8333, 1) for i in range(10)]
            _write_ring(p, entries, capacity=4)
            numer, denom, wrapped, decoded = to_perfetto.decode_ring(p)
            self.assertEqual((numer, denom, wrapped), (125, 3, 1))
            self.assertEqual(len(decoded), 4)
            self.assertEqual([e[2] for e in decoded], [6, 7, 8, 9])

    def test_classify_all_jank_buckets(self) -> None:
        p = 1000.0 / 120.0
        self.assertEqual(to_perfetto.classify_jank_frame({}, period_ms=p, has_cap_nonzero=True)[0], "thermal")
        self.assertEqual(to_perfetto.classify_jank_frame({}, period_ms=p, thermal_sample={"band": 1, "gpuCap": 0})[0], "thermal")
        self.assertEqual(to_perfetto.classify_jank_frame({"gpu_hw_exec_ms": 8.0}, period_ms=p)[0], "gpu-bound")
        self.assertEqual(to_perfetto.classify_jank_frame({"dpu_work_us": 900.0}, period_ms=p)[0], "dpu-latch-bound")
        self.assertEqual(to_perfetto.classify_jank_frame({"fence_wait_ms": 6.0, "gpu_hw_exec_ms": 1.0}, period_ms=p)[0], "sync-wait")
        self.assertEqual(to_perfetto.classify_jank_frame({}, period_ms=p, has_ktrace_preempt=True)[0], "preemption")
        self.assertEqual(to_perfetto.classify_jank_frame({"compose_ms": 5.0}, period_ms=p)[0], "cpu-bound")
        self.assertEqual(to_perfetto.classify_jank_frame({}, period_ms=p)[0], "unknown")

    def test_end_to_end_synthetic_timeline(self) -> None:
        ms = 24000  # ticks per ms at numer=125, denom=3
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            gpu = [
                (1 * ms, 1, 10, 100, 0),       # GpuSubmit fence=10
                (2 * ms, 2, 10, 9, 0),         # GpuRetire fence=10
                (10 * ms, 1, 11, 100, 0),      # GpuSubmit fence=11
                (19 * ms, 10, 11, 8500, 0),    # GpuHwSpan 8.5 ms (gpu-bound)
                (19 * ms, 2, 11, 10, 0),       # GpuRetire fence=11
            ]
            disp = [
                (1 * ms, 16, 1, 0, 0),         # SwapSubmit swap=1
                (1 * ms, 17, 1, 10, 101),      # SwapProgram fence=10 content=101
                (2 * ms, 21, 101, 1, 0),       # Shown content=101
                (10 * ms, 16, 2, 0, 0),        # SwapSubmit swap=2
                (10 * ms, 17, 2, 11, 102),     # SwapProgram fence=11 content=102
                (22 * ms, 21, 102, 1, 0),      # Shown content=102 (20 ms -> long!)
            ]
            _write_ring(d / "cap.gpu.bin", gpu)
            _write_ring(d / "cap.disp.bin", disp)
            (d / "thermal-series.txt").write_text("ms=100 soc=650 band=0 gpuCap=0 load_mW=7000\n", encoding="utf-8")
            (d / "ktrace.txt").write_text("12000us sched_switch WindowServer -> mds\n", encoding="utf-8")
            (d / "signposts.txt").write_text("1000us begin CA::Commit frame=1\n2000us end CA::Commit frame=1\n", encoding="utf-8")

            trace_doc, report = to_perfetto.convert_to_perfetto(
                gpu_ring=d / "cap.gpu.bin",
                disp_ring=d / "cap.disp.bin",
                thermal_file=d / "thermal-series.txt",
                ktrace_file=d / "ktrace.txt",
                signposts_file=d / "signposts.txt",
                refresh_hz=120.0,
            )
            self.assertIn("traceEvents", trace_doc)
            self.assertEqual(report["total_frames"], 1)
            self.assertEqual(report["long_frames"], 1)
            self.assertEqual(report["jank_counts"], {"gpu-bound": 1})
            self.assertEqual(report["ktrace_events"], 1)
            self.assertEqual(report["signpost_events"], 2)


if __name__ == "__main__":
    unittest.main()
