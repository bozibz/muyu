#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/muyu-validate, tools/muyu-config, and Sample.plist migration."""
from __future__ import annotations

from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[3]
SAMPLE_PLIST = ROOT / "boards/muyu/Sample.plist"
LEGACY_TOML = ROOT / "boards/muyu/boot-args-golden.toml"
VALIDATE_TOOL = ROOT / "tools/muyu-validate"
CONFIG_TOOL = ROOT / "tools/muyu-config"
APPLE_COMMON_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"


def load_tool(name: str, path: Path):
    loader = SourceFileLoader(name, str(path))
    spec = spec_from_loader(name, loader)
    assert spec is not None
    mod = module_from_spec(spec)
    loader.exec_module(mod)
    return mod


class MuyuCoreToolsTest(unittest.TestCase):
    def test_sample_plist_valid_and_matches_legacy_golden_toml(self):
        proc = subprocess.run(
            [sys.executable, "-B", str(VALIDATE_TOOL), str(SAMPLE_PLIST)],
            capture_output=True, text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS", proc.stdout)

        pdata = plistlib.loads(SAMPLE_PLIST.read_bytes())
        plist_tokens = pdata["NVRAM"]["Add"][APPLE_COMMON_GUID]["boot-args"].split()
        toml_tokens = tomllib.loads(LEGACY_TOML.read_text(encoding="utf-8"))["baseline"]["tokens"]
        self.assertEqual(plist_tokens, toml_tokens)

        # Verify three profiles and W7 DevProxy schema key exist.
        self.assertEqual(set(pdata["Misc"]["Profiles"]), {"Performance", "Balanced", "Battery"})
        self.assertIs(pdata["Misc"]["Debug"]["DevProxy"], False)

    def test_validate_self_test_and_cli_fail(self):
        proc = subprocess.run(
            [sys.executable, "-B", str(VALIDATE_TOOL), "--self-test"],
            capture_output=True, text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.plist"
            bad.write_bytes(b"<plist><dict><broken")
            res = subprocess.run(
                [sys.executable, "-B", str(VALIDATE_TOOL), str(bad)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("FAIL", res.stderr)

    def test_muyu_config_get_set_profile_atomic_and_reject_invalid(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / "config.plist"
            prev = Path(tmp) / "config.prev.plist"
            shutil.copy2(SAMPLE_PLIST, cfg)
            orig_bytes = cfg.read_bytes()

            def run_cfg(*args: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(
                    [sys.executable, "-B", str(CONFIG_TOOL), "--file", str(cfg), *args],
                    capture_output=True, text=True,
                )

            # get
            res = run_cfg("get", "Misc.Boot.Profile")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout.strip(), "Performance")

            # profile list
            res = run_cfg("profile", "list")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("* Performance", res.stdout)
            self.assertIn("Balanced", res.stdout)
            self.assertIn("Battery", res.stdout)

            # profile switch with Chinese alias preserves config.prev.plist
            res = run_cfg("profile", "续航")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue(prev.is_file())
            self.assertEqual(prev.read_bytes(), orig_bytes)
            self.assertEqual(run_cfg("get", "Misc.Boot.Profile").stdout.strip(), "Battery")

            # set boolean DevProxy
            res = run_cfg("set", "Misc.Debug.DevProxy", "true")
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(run_cfg("get", "Misc.Debug.DevProxy").stdout.strip(), "true")
            self.assertEqual(
                plistlib.loads(prev.read_bytes())["Misc"]["Boot"]["Profile"],
                "Battery",
            )

            # Reject invalid edit (Timeout out of range) without modifying config.plist or config.prev.plist
            before_cfg = cfg.read_bytes()
            before_prev = prev.read_bytes()
            res = run_cfg("set", "Misc.Boot.Timeout", "999")
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("Refusing to write invalid config.plist", res.stderr)
            self.assertEqual(cfg.read_bytes(), before_cfg)
            self.assertEqual(prev.read_bytes(), before_prev)


if __name__ == "__main__":
    unittest.main()
