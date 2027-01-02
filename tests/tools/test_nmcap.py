#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/lab/metal-replay/nmcap.py."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
MOD_PATH = REPO_ROOT / "tools" / "lab" / "metal-replay" / "nmcap.py"
SPEC = importlib.util.spec_from_file_location("nmcap", MOD_PATH)
assert SPEC and SPEC.loader
nmcap = importlib.util.module_from_spec(SPEC)
sys.modules["nmcap"] = nmcap
SPEC.loader.exec_module(nmcap)


class TestNmcap(unittest.TestCase):
    def test_pack_and_read_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "frame0.nmcap"
            meta = json.dumps({"frame": 0, "width": 2, "height": 2}).encode("utf-8")
            px = bytes([10, 20, 30, 255] * 4)
            chunks = [
                (nmcap.CHUNK_META_JSON, 0, meta),
                (nmcap.CHUNK_COMMAND_BATCH, 0, b"NMCB" + b"\x00" * 12),
                (nmcap.CHUNK_GOLDEN_FRAME, 0, nmcap.encode_golden_frame(2, 2, nmcap.FMT_RGBA8, px)),
            ]
            sha1 = nmcap.pack_nmcap(chunks, p)
            summary, out_chunks = nmcap.read_nmcap(p)
            self.assertEqual(summary["sha256"], sha1)
            self.assertEqual(summary["chunk_count"], 3)
            self.assertEqual(out_chunks, chunks)

    def test_diff_pixels(self) -> None:
        a = bytes([100, 100, 100, 255] * 4)
        b_same = bytes([100, 100, 100, 255] * 4)
        b_minor = bytes([101, 100, 99, 255] * 4)
        b_bad = bytes([110, 100, 100, 255] + [100, 100, 100, 255] * 3)

        r_same = nmcap.diff_pixels(a, b_same, width=2, height=2, tolerance=0)
        self.assertTrue(r_same["exact_match"])
        self.assertTrue(r_same["pass"])
        self.assertEqual(r_same["psnr_db"], "inf")

        r_tol = nmcap.diff_pixels(a, b_minor, width=2, height=2, tolerance=1)
        self.assertFalse(r_tol["exact_match"])
        self.assertTrue(r_tol["pass"])
        self.assertEqual(r_tol["max_abs_diff"], 1)

        r_fail = nmcap.diff_pixels(a, b_bad, width=2, height=2, tolerance=2)
        self.assertFalse(r_fail["pass"])
        self.assertEqual(r_fail["failing_pixels"], 1)
        self.assertEqual(r_fail["failing_pct"], 25.0)


if __name__ == "__main__":
    unittest.main()
