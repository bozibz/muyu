#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/effective-config-report.py."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/lab/effective-config-report.py"


def _load_module():
    spec = importlib.util.spec_from_file_location("effective_config_report", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class EffectiveConfigReportTest(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load_module()

    def test_boot_args_diff(self) -> None:
        d = self.mod.diff_boot_args(
            ["-v", "muyu-cpufreq-perf=95", "old=1"],
            ["-v", "muyu-cpufreq-perf=80", "new=2"],
        )
        self.assertEqual(d["added"], {"new": "2"})
        self.assertEqual(d["removed"], {"old": "1"})
        self.assertEqual(d["changed"], {"muyu-cpufreq-perf": {"base": "95", "target": "80"}})

    def test_patch_classification_matches_kfeat_registry(self) -> None:
        default_on_bits = {
            meta["kfeat_bit"]
            for meta in self.mod.XNU_PATCH_META.values()
            if meta["kfeat_bit"] is not None
        }
        self.assertEqual(default_on_bits, set(range(9)))
        self.assertEqual(
            self.mod.classify_xnu_patch("local/cshash-native4k-lazy.patch")["status"],
            "GATED-OFF",
        )
        self.assertEqual(
            self.mod.classify_xnu_patch("local/memwired-kc-segment-release.patch")["status"],
            "GATED-OFF",
        )
        self.assertEqual(
            self.mod.classify_xnu_patch("local/xnuconfig-macos-idle-compressor.patch")["status"],
            "GATED-OFF",
        )
        self.assertEqual(
            self.mod.classify_xnu_patch("local/codesign-pass-exec-and-the-caller-in-launch-constraint-data.patch")["status"],
            "REQUIRED ABI",
        )

    def test_collect_report_json_and_markdown(self) -> None:
        rep = self.mod.collect_report(ROOT, self.mod.DEFAULT_WINW_SHA, "d1c9da1")
        self.assertEqual(
            rep["boot_args_diff"]["added"],
            {"native-ufs-esp": "1", "vm_compressor_validation": "0"},
        )
        self.assertEqual(
            rep["boot_args_diff"]["removed"],
            {
                "-v": "",
                "ca-metal-stats": "1",
                "native-gop-display-status": "1",
                "piano-dpu-cadence": "5",
                "piano-nvram-log": "1",
                "sheng-gpu-timeline": "1",
                "vm_compression_limit": "1572864",
            },
        )
        self.assertEqual(
            rep["boot_args_diff"]["changed"],
            {
                "k27-deny-exec": {
                    "base": "/usr/libexec/mobileactivationd,/usr/libexec/watchdogd,/usr/libexec/PerfPowerServices",
                    "target": "/usr/libexec/mobileactivationd,/usr/libexec/watchdogd",
                },
                "sm8750-bt-delay": {"base": "20", "target": "5"},
                "vm_compressor": {"base": "2", "target": "4"},
                "piano-video-vp9": {"base": "0", "target": "1"},
                "piano-usbhost-delay": {"base": "15", "target": "5"},
            },
        )
        added_names = [x["patch"] for x in rep["xnu_series"]["added"]]
        self.assertIn("local/arm64-el0-timebase-fasttrap.patch", added_names)
        self.assertIn("local/muyu-kfeat-registry.patch", added_names)
        self.assertIn("local/cshash-native4k-stats.patch", added_names)
        driver_ids = {d["id"] for d in rep["driver_changes"]}
        self.assertIn("W5-dpu-clean-skip", driver_ids)
        self.assertIn("kill-idle-wakes-gpu-mailbox", driver_ids)
        self.assertIn("kill-idle-wakes-wifi", driver_ids)
        self.assertIn("W6-2-muyuconfig", driver_ids)

        md = self.mod.render_markdown(rep)
        self.assertIn("muyu-kfeat=0x0", md)
        self.assertIn("118.589 fps", md)
        self.assertIn("Binary-Search Plan", md)

    def test_cli_json_and_self_test(self) -> None:
        res = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--self-test"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn("passed", res.stdout)

        res_json = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--format", "json"],
            capture_output=True,
            text=True,
            check=True,
        )
        payload = json.loads(res_json.stdout)
        self.assertEqual(payload["kfeat_default_mask"], "0x003f")


if __name__ == "__main__":
    unittest.main()
