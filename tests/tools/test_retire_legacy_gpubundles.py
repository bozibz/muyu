#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/migrations/retire-legacy-gpubundles.sh."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools" / "migrations" / "retire-legacy-gpubundles.sh"


class RetireLegacyGpuBundlesTests(unittest.TestCase):
    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["sh", str(SCRIPT), *args],
            text=True,
            capture_output=True,
            check=False,
        )

    def test_moves_legacy_bundle_and_marker_when_sle_exists(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            data = root / "data"
            sysr = root / "sys"
            (sysr / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents").mkdir(parents=True)
            old_b = data / "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents"
            old_b.mkdir(parents=True)
            (old_b / "Info.plist").write_text("<plist/>")
            old_m = data / "Library/GPUBundles/NativeAdrenoMetalV2.publish"
            old_m.write_text("")

            res = self._run("--data-root", str(data), "--sys-root", str(sysr))
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("MOVED", res.stdout)
            self.assertFalse((data / "Library/GPUBundles/NativeAdrenoMetalV2.bundle").exists())
            self.assertFalse((data / "Library/GPUBundles/NativeAdrenoMetalV2.publish").exists())
            archived = list((data / "Library/GPUBundles").glob(".legacy-gpubundles-*"))
            self.assertEqual(len(archived), 1)
            self.assertTrue((archived[0] / "NativeAdrenoMetalV2.bundle/Contents/Info.plist").is_file())
            self.assertTrue((archived[0] / "NativeAdrenoMetalV2.publish").is_file())

            # Re-running is an idempotent no-op.
            res2 = self._run("--data-root", str(data), "--sys-root", str(sysr))
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertIn("OK (no legacy bundle", res2.stdout)

    def test_skips_when_sle_bundle_missing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            data = root / "data"
            sysr = root / "sys"
            (data / "Library/GPUBundles/NativeAdrenoMetalV2.bundle").mkdir(parents=True)
            res = self._run("--data-root", str(data), "--sys-root", str(sysr))
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("SKIP", res.stdout)
            self.assertTrue((data / "Library/GPUBundles/NativeAdrenoMetalV2.bundle").is_dir())

    def test_refuses_symlink_in_legacy_path(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            data = root / "data"
            sysr = root / "sys"
            (sysr / "System/Library/Extensions/NativeAdrenoMetalV2.bundle").mkdir(parents=True)
            gpu = data / "Library/GPUBundles"
            gpu.mkdir(parents=True)
            target = root / "outside"
            target.mkdir()
            (gpu / "NativeAdrenoMetalV2.bundle").symlink_to(target)
            res = self._run("--data-root", str(data), "--sys-root", str(sysr))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("refusing to move symlink", res.stderr)
            self.assertTrue((gpu / "NativeAdrenoMetalV2.bundle").is_symlink())


if __name__ == "__main__":
    unittest.main()
