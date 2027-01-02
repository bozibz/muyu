# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure Python fixtures for the passive drag analyzer. No driver, sysctl or device."""
import importlib.util
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/bench/finger_drag.py"
spec = importlib.util.spec_from_file_location("finger_drag", SCRIPT)
fd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fd)
START = (3 << 32) - 300000
T = 200000  # 24 MHz, 120 Hz
END = START + T * 120


def ring(path, entries, capacity=2048, num=125, den=3):
    head = struct.pack("<8I2Q", 0x31525445, 1, 24, capacity, 0, num, den, 0,
                       len(entries), END + 2*T)
    body = bytearray(capacity * 24)
    for i, entry in enumerate(sorted(entries)):
        struct.pack_into("<Q4I", body, i % capacity * 24, *entry)
    path.write_bytes(head + body)


def fixture(path, bottleneck=None, no_irq=False, no_latch=False, no_gpu=False):
    touch, disp, gpu = [], [], []
    for i in range(120):
        t = START + i*T
        # Seven in twelve slots, 70 distinct updates per second, 50 missed refreshes.
        drop = i % 12 in (1, 3, 6, 8, 10)
        latch = t + 185000
        disp.append((latch, 24, i, 8333, 3))
        if drop and bottleneck == "chip":
            continue
        scan = t + 1000
        lo, hi = scan & 0xffffffff, scan >> 32
        chip = (65520 + i) % 65536
        if not no_irq:
            touch.append((t, 32, i+1, 0, 0))
        if drop and bottleneck in ("header", "aux"):
            status = 0 if bottleneck == "header" else (3 << 16) | chip
            touch.extend([(t+2000, 33, lo, hi, i+1), (t+52000, 34, lo, hi, status)])
            continue
        touch.extend([(t+2000, 33, lo, hi, 0 if no_irq else i+1),
                      (t+52000, 34, lo, hi, 65536 | chip),
                      (t+54000, 35, lo, hi, chip),
                      (t+55000, 40, lo, hi, 0),
                      (t+56000, 36, lo, hi, {"filter": 2049, "raw": 1}.get(bottleneck, 6145) if drop else 6145)])
        if drop and bottleneck in ("raw", "filter"):
            touch.append((t+58000, 37, lo, hi, 512))
            continue
        if drop and bottleneck in ("dup", "div"):
            touch.append((t+58000, 37, lo, hi, 512 if bottleneck == "dup" else 1025))
            continue
        touch.append((t+58000, 37, lo, hi, 1))
        if drop and bottleneck == "pacer":
            continue
        touch.append((t+60000, 38, lo, hi, 1))
        if drop and bottleneck == "hid":
            touch.append((t+62000, 39, lo, hi, 0xe0000001))
            continue
        touch.append((t+62000, 39, lo, hi, 0))
        # Neither cursor jobs nor delayed legacy Shown callbacks count as desktop updates.
        disp.extend([(t+64000, 16, 500+i, 0, 0), (t+65000, 17, 500+i, 0, 600+i),
                     (t+65500, 29, 500+i, 600+i, 1), (t+66000, 26, 600+i, 0, 1),
                     (t+67000, 21, 600+i, 1, 0)])
        if drop and bottleneck == "ws":
            continue
        key, swap, fence = 101+i, (0xffffffd0+i) & 0xffffffff, 1001+i
        disp.extend([(t+70000, 16, swap, 0, 0), (t+74000, 17, swap, fence, key),
                     (t+74500, 29, swap, key, 2)])
        if drop and bottleneck == "queue":
            continue
        disp.append((t+76000, 26, key, 83, 2))
        if drop and bottleneck == "gpu":
            disp.extend([(t+110000, 18, key, fence, 6), (t+115000, 25, key, fence, (i+1) << 8)])
            continue
        if not no_gpu:
            gpu.extend([(t+68000, 1, fence, 88, 1), (t+100000, 2, fence, fence-1, 0),
                        (t+101000, 10, fence, 840, 0)])
        disp.extend([(t+110000, 18, key, fence, 7), (t+115000, 19, key, 0, 0)])
        if drop and bottleneck == "panel":
            continue
        hw = 0 if no_latch else latch
        disp.extend([(t+187000, 20, key, 65536, 2916), (t+188000, 28, key, 16, 65536),
                     (t+190000, 30, key, hw & 0xffffffff, hw >> 32),
                     (t+195000, 21, key, 1, 0)])
    for name, events in (("touch", touch), ("disp", disp), ("gpu", gpu)):
        ring(path / f"cap.{name}.bin", events)
    for suffix in ("before", "after"):
        (path / f"touch.{suffix}.txt").write_text("mode=spi-irq+tlmm active_div=1 frames=12000")
    (path / "cap.window.json").write_text(json.dumps({"start": START, "end": END}))
    return touch, disp, gpu


class FingerDragTest(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.path = Path(d.name)

    def test_event_numbers_match_driver_header(self):
        header = (ROOT / "drivers/soc/frametrace/FrameTrace.h").read_text()
        wire = dict(re.findall(r"k(?:Erhai|Muyu)Trace(\w+)\s*=\s*(\d+),", header))
        for name, number in {
            "GpuSubmit": fd.GPU_SUBMIT, "GpuRetire": fd.GPU_RETIRE, "GpuHwSpan": fd.GPU_HW,
            "SwapSubmit": fd.SUBMIT, "SwapProgram": fd.PROGRAM, "FenceDone": fd.FENCE,
            "FlipRequest": fd.FLIP, "FlipDone": fd.FLIP_DONE, "Vsync": fd.VSYNC,
            "Unfinished": fd.UNFINISHED, "CopyWake": fd.WAKE, "ComposeDone": fd.COMPOSE,
            "FlipWork": fd.WORK, "SwapKind": fd.SWAP_KIND, "PanelFull": fd.PANEL,
            "PanelRetry": fd.RETRY, "TouchIrq": fd.IRQ, "ReadBegin": fd.READ, "ReadEnd": fd.END,
            "Matrix": fd.MATRIX, "TrackBegin": fd.TRACK_BEGIN, "Track": fd.TRACK,
            "Route": fd.ROUTE, "HidBegin": fd.HID, "HidEnd": fd.RESULT,
        }.items():
            self.assertEqual(int(wire[name]), number, name)

    def test_normal_and_high_words(self):
        fixture(self.path)
        r = fd.analyze(self.path)
        for stage in fd.STAGES:
            self.assertEqual(r["stages"][stage]["rate"], 240 if stage == "swap_all" else 120, stage)
        self.assertEqual(r["vsync_without_known_full_latch"], 0)
        self.assertEqual(r["counters"].get("chip_discontinuities", 0), 0)
        self.assertAlmostEqual(r["latency_ms"]["irq_latch_est"]["p95"], 185/24, places=3)
        self.assertAlmostEqual(r["latency_ms"]["spi"]["p50"], 50/24, places=3)
        self.assertEqual(r["latency_ms"]["gpu_hw"]["p95"], .84)
        self.assertEqual(r["coverage"]["irq_to_latch_est"]["pct"], 100)
        self.assertEqual(r["frames_abs"][0]["input_est"]["read"], START + 2000)
        self.assertEqual(r["frames_abs"][0]["gpu_retire"], START + 100000)
        self.assertEqual(r["warnings"], [])

    def test_first_divergence_and_two_period_misses(self):
        for loss, stage in [("chip", "read"), ("header", "read_ok"), ("aux", "matrix"),
                            ("raw", "raw"), ("filter", "filtered"),
                            ("dup", "changed"), ("div", "passed"), ("pacer", "hid_call"),
                            ("hid", "hid_ok"), ("ws", "submit"), ("queue", "wake"),
                            ("gpu", "fence"), ("panel", "present")]:
            with self.subTest(loss=loss):
                fixture(self.path, loss)
                r = fd.analyze(self.path)
                self.assertEqual(r["stages"][stage]["rate"], 70)
                self.assertIn(fd.STAGES[stage], r["diagnosis"])
                self.assertEqual(r["stages"]["latch"]["gaps_over_1_5T"], 50)
                self.assertEqual(r["vsync_without_known_full_latch"], 50)
                self.assertEqual(r["stages"]["latch"]["n"], 70)
                self.assertEqual(r["latency_ms"]["irq_latch_est"]["n"], 70)
        fixture(self.path, "dup")
        self.assertEqual(fd.analyze(self.path)["counters"]["duplicate_moves"], 50)

    def test_missing_timestamps_are_not_zero_latency(self):
        fixture(self.path, no_irq=True, no_gpu=True, no_latch=True)
        r = fd.analyze(self.path)
        self.assertEqual(r["stages"]["latch"]["n"], 0)
        self.assertEqual(r["stages"]["present"]["n"], 120)
        for key in ("irq_hid", "gpu_job", "irq_latch_est", "flip_latch"):
            self.assertIsNone(r["latency_ms"][key]["p95"])
        self.assertIn("无法确认上屏", r["diagnosis"])
        self.assertTrue(r["warnings"])

    def test_margins_do_not_inflate_coverage(self):
        touch, disp, _ = fixture(self.path)
        # Last worker timestamp and latch inside, read and completion outside.
        touch = [(END+1 if k == 33 and t > END-T else t, k,a,b,c)
                 for t,k,a,b,c in touch if t < END-T or k in (32, 33)]
        disp = [(END+1 if k == 30 and t > END-T else t, k,a,b,c) for t,k,a,b,c in disp]
        ring(self.path / "cap.touch.bin", touch)
        ring(self.path / "cap.disp.bin", disp)
        r = fd.analyze(self.path)
        self.assertEqual(r["stages"]["latch"]["n"], 120)
        self.assertEqual(r["stages"]["present"]["n"], 119)
        for key in ("hardware_timestamp", "irq_to_worker"):
            self.assertEqual(r["coverage"][key], {"matched": 119, "total": 119, "pct": 100.0})

    def test_copy_with_no_timestamp_and_partial_contact(self):
        touch, disp, _ = fixture(self.path)
        # A copy succeeds while no DPU latch time was returned. Exclude aborted work.
        disp = [(t,k,a,0,0) if k == 30 and a == 101 else (t,k,a,b,c)
                for t,k,a,b,c in disp if not (k in (19,20,28) and a == 101)]
        disp += [(START+120000, 27, 101, 1480, 1), (START+T+120000, 27, 102, 50, 9)]
        ring(self.path / "cap.disp.bin", disp)
        touch = [(t,k,a,b,0 if k == 36 and t < START+40*T else c) for t,k,a,b,c in touch]
        ring(self.path / "cap.touch.bin", touch)
        r = fd.analyze(self.path)
        self.assertEqual(r["coverage"]["hardware_timestamp"]["matched"], 119)
        self.assertEqual(r["latency_ms"]["compose"]["p95"], 1.48)
        self.assertEqual(r["counters"]["compose_aborted"], 1)
        self.assertIn("单指跟踪覆盖不足", r["diagnosis"])

    def test_deferred_move_and_stale_matches(self):
        touch, disp, _ = fixture(self.path)
        # Delay one report by a period, such that its scan ID differs from that of the next read.
        touch = [(t+T if k in (38, 39) and t < START+T else t, k, a, b, c) for t,k,a,b,c in touch]
        ring(self.path / "cap.touch.bin", touch)
        r = fd.analyze(self.path)
        self.assertGreater(r["latency_ms"]["pacer"]["max"], 8)
        self.assertEqual(r["latency_ms"]["hid_submit_est"]["n"], 119)
        # Never reuse a single HID report across several desktop submissions.
        ring(self.path / "cap.touch.bin", touch[:8])
        r = fd.analyze(self.path)
        self.assertLessEqual(r["latency_ms"]["hid_submit_est"]["n"], 1)
        self.assertIn("证据不足", r["diagnosis"])

    def test_ambiguous_gpu_fence_and_partial_contact(self):
        touch, _, gpu = fixture(self.path)
        gpu.append((START+68100, 1, 1001, 42, 1))
        ring(self.path / "cap.gpu.bin", gpu)
        touch = [(t,k,a,b, 2 if k == 36 and t < START+T*15 else c) for t,k,a,b,c in touch]
        ring(self.path / "cap.touch.bin", touch)
        r = fd.analyze(self.path)
        self.assertEqual(r["latency_ms"]["gpu_job"]["n"], 119)
        self.assertEqual(r["stages"]["tracked"]["n"], 105)
        self.assertIn("多指", r["diagnosis"])

    def test_reject_incomplete_captures(self):
        _, disp, gpu = fixture(self.path)
        f = self.path / "cap.gpu.bin"
        ring(f, gpu, num=1)
        with self.assertRaisesRegex(ValueError, "时钟"):
            fd.analyze(self.path)
        ring(f, gpu, capacity=128)
        with self.assertRaisesRegex(ValueError, "回绕"):
            fd.analyze(self.path)
        f.write_bytes(f.read_bytes()[:-1])
        with self.assertRaisesRegex(ValueError, "长度"):
            fd.analyze(self.path)
        ring(f, gpu)
        ring(self.path / "cap.disp.bin", [e for e in disp if e[1] != 29])
        with self.assertRaisesRegex(ValueError, "分类"):
            fd.analyze(self.path)

    def test_cli_json(self):
        fixture(self.path, "ws")
        p = subprocess.run([sys.executable, str(SCRIPT), str(self.path), "--json"],
                           text=True, capture_output=True, check=True)
        self.assertEqual(json.loads(p.stdout)["stages"]["hid_ok"]["rate"], 120)
        self.assertEqual(json.loads(p.stdout)["stages"]["latch"]["rate"], 70)

    def test_appkit_log_is_optional_and_not_used_as_panel_fps(self):
        fixture(self.path, "ws")
        window = self.path / "window.txt"
        moves = "".join(f"move {START + 69000 + i*T}\n" for i in range(0, 120, 2))
        window.write_text(f"begin {START-1}\n{moves}end {END+1}\n")
        r = fd.analyze(self.path, window_log=window)
        self.assertEqual(r["stages"]["window"]["n"], 60)
        self.assertEqual(r["latency_ms"]["hid_window_est"]["n"], 60)
        self.assertEqual(r["stages"]["latch"]["n"], 70)
        # Notifications at slots 6/8/10 match the following 7/9/11 submissions.
        # Slot 5 has none and must not reuse the notification from slot 4.
        self.assertEqual(r["coverage"]["hid_to_submit_est"]["pct"], 100)
        self.assertEqual(r["coverage"]["hid_used_by_submit_est"]["pct"], 58.33)
        self.assertEqual(r["coverage"]["window_to_latch_est"]["matched"], 60)
        self.assertNotIn("window_est", r["frames_abs"][3])
        self.assertEqual(r["frames_abs"][0]["window_est"], START + 69000)
        self.assertEqual(r["latency_ms"]["window_submit_est"]["n"], 60)
        window.write_text(window.read_text() + f"end {END+1000}\n")
        r = fd.analyze(self.path, window_log=window)
        self.assertEqual(r["stages"]["window"]["n"], 60)
        self.assertTrue(any("重复" in s for s in r["warnings"]))
        window.write_text(f"begin {START-1}\n{moves}end {END-1}\nend {END+1000}\n")
        with self.assertRaisesRegex(ValueError, "窗口日志"):
            fd.analyze(self.path, window_log=window)
        window.write_text(f"begin {START-1}\n{moves}")
        with self.assertRaisesRegex(ValueError, "窗口日志"):
            fd.analyze(self.path, window_log=window)

    def test_refresh_is_not_a_second_flip(self):
        _, disp, _ = fixture(self.path, "gpu")
        # The first unfinished swap is index 1. A refresh retries it under the same ID.
        t = START + T
        disp.extend([(t+118000, 26, 102, 0, 258), (t+119000, 18, 102, 1002, 15),
                     (t+120000, 19, 102, 0, 0), (t+122000, 20, 102, 65536, 50),
                     (t+188000, 31, 102, (t+185000) & 0xffffffff, (t+185000) >> 32),
                     (t+189000, 31, 102, 0, 0), (t+190000, 31, 601, 0, 0)])
        ring(self.path / "cap.disp.bin", disp)
        r = fd.analyze(self.path)
        self.assertEqual(r["stages"]["flip"]["n"], 70)
        self.assertEqual(r["stages"]["present"]["n"], 71)
        self.assertEqual(r["stages"]["latch"]["n"], 71)
        self.assertEqual(r["counters"]["presented_on_retry"], 1)
        self.assertEqual(r["counters"]["unfinished"], 50)

    def test_bad_headers_aux_and_range_rejection(self):
        touch, _, _ = fixture(self.path)
        for i, status in enumerate([0, 1 << 18, 3 << 16]):
            t = START + T*i + 190000
            lo, hi = t & 0xffffffff, t >> 32
            touch.extend([(t, 33, lo, hi, 0), (t+1000, 34, lo, hi, status)])
        ring(self.path / "cap.touch.bin", touch)
        r = fd.analyze(self.path)
        self.assertEqual(r["stages"]["read"]["n"], 123)
        self.assertEqual(r["stages"]["matrix"]["n"], 120)
        for key in ("bad_headers", "aux_reads", "read_errors"):
            self.assertEqual(r["counters"][key], 1)
        for rate in (0, -1, float("nan")):
            with self.assertRaises(ValueError):
                fd.analyze(self.path, rate)


if __name__ == "__main__":
    unittest.main()
