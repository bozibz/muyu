# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/lab/regdiff/ using synthetic Android and macOS dumps."""
from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/lab"))

from regdiff.diff import diff_dumps, main as regdiff_main, render_markdown  # noqa: E402
from regdiff.macos_adapter import collect_macos_dump, export_android_tsv, load_manifest  # noqa: E402


class TestRegDiff(unittest.TestCase):
    def setUp(self) -> None:
        self.manifest_path = ROOT / "tools" / "lab" / "regdiff" / "manifest.json"
        self.manifest = load_manifest(self.manifest_path)

    def test_manifest_covers_all_required_subsystems(self) -> None:
        subsystems = set(self.manifest["subsystems"])
        expected = {"llcc", "dpu_qos", "gpu_gmu_acd", "icc_bcm", "epss_lut", "smmu_attrs"}
        self.assertTrue(expected.issubset(subsystems), f"missing: {expected - subsystems}")

    def test_macos_adapter_enforces_allowlist_and_skips_unverified(self) -> None:
        queried: list[int] = []

        def fake_reader(addr: int, width: int) -> int:
            self.assertEqual(width, 32)
            queried.append(addr)
            return 0x12345678

        dump = collect_macos_dump(self.manifest, fake_reader, allow_unverified=False)
        self.assertEqual(dump["source"], "macos-w7-devproxy")
        self.assertEqual(dump["registers"]["llcc.bank0.hw_info"]["value"], "0x12345678")
        # Unverified DPU QoS LUT must be skipped by default.
        self.assertFalse(dump["registers"]["dpu.vig0.danger_lut"]["raw_ok"])
        self.assertEqual(dump["registers"]["dpu.vig0.danger_lut"]["reason"], "unverified_skipped")
        self.assertNotIn(0x0AE05060, queried)
        # Never touch forbidden 0x17d90000 EPSS global page.
        self.assertNotIn(0x17D90000, queried)

    def test_diff_detects_diffs_respects_masks_and_emits_overrides(self) -> None:
        android_vals = {
            "llcc.bank0.hw_info": 0x00010002,
            "llcc.scid9.attr1": 0x00C80010,
            "dpu.top.danger": 0x0000FFFF,
            "dpu.vig0.danger_lut": 0x00005555,
            "epss.dom1.domain_state": 0x0000AA73,  # high bits differ, mask=0xff matches
            "smmu.dpu_cb.tcr2": 0x00000060,        # TBI0/TBI1 bits 5/6 masked out
        }
        macos_vals = {
            "llcc.bank0.hw_info": 0x00010002,      # match
            "llcc.scid9.attr1": 0x00C80014,        # diff -> override candidate
            "dpu.top.danger": 0x000000FF,          # diff -> override candidate
            "dpu.vig0.danger_lut": 0x00001111,     # diff -> override candidate
            "epss.dom1.domain_state": 0x0000BB73,  # masked match
            "smmu.dpu_cb.tcr2": 0x00000000,        # masked match
        }
        android_dump = {
            "source": "android-synth",
            "registers": {k: {"addr": "0x0", "value": f"0x{v:08x}", "raw_ok": True} for k, v in android_vals.items()},
        }
        macos_dump = {
            "source": "macos-synth",
            "registers": {k: {"addr": "0x0", "value": f"0x{v:08x}", "raw_ok": True} for k, v in macos_vals.items()},
        }

        report = diff_dumps(self.manifest, android_dump, macos_dump)
        self.assertEqual(report["summary"]["match"], 3)
        self.assertEqual(report["summary"]["diff"], 3)

        ov = report["candidate_muyucore_overrides"]
        self.assertIn("llcc.scid9.attr1", ov)
        self.assertIn("dpu.top_danger", ov)
        self.assertIn("dpu.vig0.danger_lut", ov)
        self.assertEqual(ov["dpu.top_danger"]["candidate_value"], "0x0000ffff")
        self.assertFalse(ov["dpu.top_danger"]["safe_to_override"])

        md = render_markdown(report)
        self.assertIn("3 diff", md)
        self.assertIn("Candidate MuyuCore Config Overrides", md)

    def test_export_tsv_and_cli_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            tsv = td / "android.tsv"
            count = export_android_tsv(self.manifest, tsv)
            self.assertGreater(count, 20)
            text = tsv.read_text(encoding="utf-8")
            self.assertNotIn("logical:", text)
            self.assertNotIn("0x17d90000", text)

            a_path = td / "a.json"
            m_path = td / "m.json"
            out_md = td / "report.md"
            out_ov = td / "overrides.json"
            a_path.write_text(json.dumps({"source": "a", "registers": {
                "dpu.top.safe": {"addr": "0x0ae01364", "value": "0x0000000f", "raw_ok": True}
            }}), encoding="utf-8")
            m_path.write_text(json.dumps({"source": "m", "registers": {
                "dpu.top.safe": {"addr": "0x0ae01364", "value": "0x00000001", "raw_ok": True}
            }}), encoding="utf-8")
            rc = regdiff_main([
                "diff",
                "--manifest", str(self.manifest_path),
                "--android", str(a_path),
                "--macos", str(m_path),
                "--out-md", str(out_md),
                "--out-overrides", str(out_ov),
            ])
            self.assertEqual(rc, 0)
            ov = json.loads(out_ov.read_text(encoding="utf-8"))
            self.assertIn("dpu.top_safe", ov)
            self.assertIn("dpu.top.safe", out_md.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
