#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/upstream-sync/sync.py."""
from __future__ import annotations

import importlib.util
from pathlib import Path
import tempfile
import unittest

SYNC_PATH = Path(__file__).resolve().parents[1] / "sync.py"
SPEC = importlib.util.spec_from_file_location("upstream_sync", SYNC_PATH)
assert SPEC and SPEC.loader
sync = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(sync)


def write(root: Path, rel: str, content: bytes | str) -> None:
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, str):
        p.write_text(content, encoding="utf-8")
    else:
        p.write_bytes(content)


class SyncEngineTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.base = self.tmp / "base"
        self.theirs = self.tmp / "theirs"
        self.ours = self.tmp / "ours"
        for d in (self.base, self.theirs, self.ours):
            d.mkdir()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_ours_unchanged_takes_theirs(self) -> None:
        write(self.base, "a.txt", "v1\n")
        write(self.ours, "a.txt", "v1\n")
        write(self.theirs, "a.txt", "v2\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True)
        self.assertEqual((self.ours / "a.txt").read_text(encoding="utf-8"), "v2\n")
        self.assertEqual(report.summary().get("take_theirs"), 1)
        self.assertEqual(report.conflicts, [])

    def test_theirs_unchanged_keeps_ours(self) -> None:
        write(self.base, "a.txt", "v1\n")
        write(self.theirs, "a.txt", "v1\n")
        write(self.ours, "a.txt", "local\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True)
        self.assertEqual((self.ours / "a.txt").read_text(encoding="utf-8"), "local\n")
        self.assertEqual(report.summary().get("keep_ours"), 1)

    def test_both_changed_clean_merge(self) -> None:
        write(self.base, "m.txt", "line1\nline2\nline3\nline4\nline5\n")
        write(self.ours, "m.txt", "OURS1\nline2\nline3\nline4\nline5\n")
        write(self.theirs, "m.txt", "line1\nline2\nline3\nline4\nTHEIRS5\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True)
        self.assertEqual(report.conflicts, [])
        self.assertEqual(report.summary().get("merged"), 1)
        self.assertEqual(
            (self.ours / "m.txt").read_text(encoding="utf-8"),
            "OURS1\nline2\nline3\nline4\nTHEIRS5\n",
        )

    def test_both_changed_conflict_listed(self) -> None:
        write(self.base, "c.txt", "same\n")
        write(self.ours, "c.txt", "ours\n")
        write(self.theirs, "c.txt", "theirs\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True, write_conflict_markers=False)
        self.assertEqual([c.path for c in report.conflicts], ["c.txt"])
        self.assertEqual((self.ours / "c.txt").read_text(encoding="utf-8"), "ours\n")

    def test_conflict_markers_written_when_requested(self) -> None:
        write(self.base, "c.txt", "same\n")
        write(self.ours, "c.txt", "ours\n")
        write(self.theirs, "c.txt", "theirs\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True, write_conflict_markers=True)
        self.assertEqual(len(report.conflicts), 1)
        merged = (self.ours / "c.txt").read_text(encoding="utf-8")
        self.assertIn("<<<<<<< ours", merged)
        self.assertIn(">>>>>>> theirs", merged)

    def test_converged_when_both_match(self) -> None:
        write(self.base, "x.txt", "v1\n")
        write(self.ours, "x.txt", "v2\n")
        write(self.theirs, "x.txt", "v2\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=False)
        self.assertEqual(report.summary().get("converged"), 1)

    def test_deleted_upstream_when_ours_unchanged(self) -> None:
        write(self.base, "old.txt", "gone\n")
        write(self.ours, "old.txt", "gone\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True)
        self.assertFalse((self.ours / "old.txt").exists())
        self.assertEqual(report.summary().get("delete_theirs"), 1)

    def test_excluded_soc_dirs_skipped(self) -> None:
        write(self.base, "drivers/soc/sm8750/a.c", "v1\n")
        write(self.ours, "drivers/soc/sm8750/a.c", "v1\n")
        write(self.theirs, "drivers/soc/sm8750/a.c", "v2\n")
        report = sync.run_sync(
            self.base,
            self.theirs,
            self.ours,
            excludes=["drivers/soc/sm8750/**"],
            apply_changes=True,
        )
        self.assertEqual((self.ours / "drivers/soc/sm8750/a.c").read_text(encoding="utf-8"), "v1\n")
        self.assertEqual(report.summary().get("excluded"), 1)

    def test_binary_conflict_reported(self) -> None:
        write(self.base, "bin.dat", b"\x00\x01\x02")
        write(self.ours, "bin.dat", b"\x00\x01\x03")
        write(self.theirs, "bin.dat", b"\x00\x01\x04")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=True)
        self.assertEqual(len(report.conflicts), 1)
        self.assertIn("binary", report.conflicts[0].detail)

    def test_dry_run_does_not_modify_ours(self) -> None:
        write(self.base, "n.txt", "v1\n")
        write(self.ours, "n.txt", "v1\n")
        write(self.theirs, "n.txt", "v2\n")
        report = sync.run_sync(self.base, self.theirs, self.ours, apply_changes=False)
        self.assertEqual((self.ours / "n.txt").read_text(encoding="utf-8"), "v1\n")
        self.assertEqual(report.summary().get("take_theirs"), 1)

    def test_config_excludes_loaded(self) -> None:
        cfg = self.tmp / "sync.toml"
        cfg.write_text('exclude = ["boards/**", "drivers/soc/sm8750/**"]\n', encoding="utf-8")
        self.assertEqual(sync.load_config_excludes(cfg), ["boards/**", "drivers/soc/sm8750/**"])


if __name__ == "__main__":
    unittest.main()
