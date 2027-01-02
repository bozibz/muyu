#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for default-off Library/Apple measurement in image/apfs_macos.py."""
from __future__ import annotations

from contextlib import contextmanager
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[2]
IMAGE_DIR = REPO_ROOT / "image"
APFS_MACOS_PATH = IMAGE_DIR / "apfs_macos.py"

if str(IMAGE_DIR) not in sys.path:
    sys.path.insert(0, str(IMAGE_DIR))

import apfs_macos  # noqa: E402
import packed_ramdisk  # noqa: E402


class LibraryAppleDefaultBehaviorTests(unittest.TestCase):
    def test_default_constants_match_packed_ramdisk_and_mla(self):
        self.assertIs(apfs_macos.LIBRARY_APPLE_MATERIALIZE_DEFAULT, False)
        self.assertIn("Library/Apple", apfs_macos.SYSTEM["data_copy"])
        self.assertEqual(apfs_macos.MLA_MAX_ENTS, 4096)
        self.assertEqual(apfs_macos.MLA_NAMES_SZ, 393216)
        self.assertEqual(apfs_macos.DBRDISK1_MAX_EXTENTS, 65536)
        self.assertEqual(packed_ramdisk.MAX_INPUT, 256 * 1024**2)

    def test_stage_data_root_keeps_library_apple_excluded_and_symlinked(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mnt = root / "mnt"
            os_mnt = root / "os_mnt"
            template = os_mnt / "System/Library/Templates/Data"
            (template / "private/var").mkdir(parents=True)
            (template / "Library/Apple/System").mkdir(parents=True)
            (template / "Library/Apple/System/sentinel").write_bytes(b"abc")
            mnt.mkdir()

            @contextmanager
            def fake_mount(image, mountpoint, *, readonly=True, section=None):
                del image, readonly, section
                yield mnt if "data" in Path(mountpoint).name or Path(mountpoint).name == "m" else os_mnt

            copy_calls: list[tuple[str, tuple[str, ...]]] = []

            def fake_copy_tar(src_root, dst_root, target, *, excludes=(), rename_to=None, recursive=True):
                del src_root, dst_root, rename_to, recursive
                copy_calls.append((str(target), tuple(excludes)))

            with (
                mock.patch.object(apfs_macos, "mount_apfs_image", side_effect=fake_mount),
                mock.patch.object(apfs_macos, "_copy_tar", side_effect=fake_copy_tar),
                mock.patch.object(apfs_macos, "_extract_overlay"),
                mock.patch.object(apfs_macos, "_run"),
            ):
                apfs_macos._stage_data_root(
                    root / "data.img",
                    root / "os.img",
                    root / "overlay.tar",
                    seed_user="",
                    seed_templates=(),
                    premounted_uuids=(),
                )

            library_copy = [call for call in copy_calls if call[0] == "Library"]
            self.assertEqual(len(library_copy), 1)
            self.assertEqual(library_copy[0][1], tuple(apfs_macos.SYSTEM["data_copy"]))

            apple_link = mnt / "Library/Apple"
            self.assertTrue(apple_link.is_symlink())
            self.assertEqual(
                os.readlink(apple_link),
                f'/{apfs_macos.SYSTEM["data_root"]}/Library/Apple',
            )

    def test_shngseed2_identity_helper_unchanged(self):
        logical = packed_ramdisk.PLAIN_HASH_LIMIT + packed_ramdisk.PAGE
        page0 = b"A" * packed_ramdisk.PAGE
        extents = [(0, memoryview(page0))]
        import hashlib

        expected = hashlib.sha256(
            b"SHNGSEED2" + struct.pack("<Q", logical) + struct.pack("<Q", 0) + page0
        ).hexdigest()
        self.assertEqual(packed_ramdisk.seed_identity(logical, extents), expected)


class MeasureLibraryAppleTests(unittest.TestCase):
    def test_empty_directory_is_eligible_with_warning(self):
        with tempfile.TemporaryDirectory() as tmp:
            apple = Path(tmp) / "Apple"
            apple.mkdir()
            report = apfs_macos.measure_library_apple(apple)
            self.assertIs(report["materialize_default"], False)
            self.assertEqual(report["entry_count"], 0)
            self.assertEqual(report["file_count"], 0)
            self.assertEqual(report["dir_count"], 0)
            self.assertEqual(report["symlink_count"], 0)
            self.assertEqual(report["special_count"], 0)
            self.assertEqual(report["regular_bytes"], 0)
            self.assertEqual(report["allocated_4k_bytes"], 0)
            self.assertTrue(report["fits_dbrd_budget"])
            self.assertTrue(report["fits_mla_limits"])
            self.assertFalse(report["has_special_files"])
            self.assertTrue(report["eligible_for_evaluation"])
            self.assertIn("SHNGSEED2", report["seed_identity_warning"])
            self.assertIn("seedIdentity", report["seed_identity_warning"])
            self.assertIn("macos_data", report["seed_identity_warning"])

    def test_counts_types_bytes_hardlinks_utf8_and_does_not_follow_symlinks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            outside = root / "outside"
            outside.mkdir()
            (outside / "huge.bin").write_bytes(b"X" * 8192)

            apple = root / "Apple"
            sub = apple / "sub"
            sub.mkdir(parents=True)
            f1 = sub / "a.bin"
            f1.write_bytes(b"1" * 10)
            f1_link = sub / "a-hard.bin"
            os.link(f1, f1_link)
            empty_file = apple / "empty"
            empty_file.write_bytes(b"")
            utf8_file = sub / "测试"
            utf8_file.write_bytes(b"2" * 5000)
            sym = apple / "link-out"
            os.symlink(outside, sym)
            fifo = apple / "pipe0"
            os.mkfifo(fifo)

            report = apfs_macos.measure_library_apple(apple)

            self.assertEqual(report["dir_count"], 1)
            self.assertEqual(report["file_count"], 4)
            self.assertEqual(report["nonempty_file_count"], 3)
            self.assertEqual(report["symlink_count"], 1)
            self.assertEqual(report["special_count"], 1)
            self.assertEqual(report["special_types"], {"fifo": 1})
            self.assertEqual(report["special_samples"], ["pipe0"])
            self.assertEqual(report["entry_count"], 7)

            self.assertEqual(report["regular_bytes"], 10 + 10 + 0 + 5000)
            self.assertEqual(report["unique_regular_bytes"], 10 + 0 + 5000)
            self.assertEqual(report["hardlink_extra_entries"], 1)
            self.assertEqual(report["allocated_4k_bytes"], 4096 + 4096 + 0 + 8192)
            self.assertEqual(report["symlink_target_bytes"], len(os.fsencode(str(outside))))

            # UTF-8 byte lengths: "sub/a-hard.bin" (14), "a-hard.bin" (10), "sub/测试" (10)
            self.assertEqual(report["max_path_bytes"], len(b"sub/a-hard.bin"))
            self.assertEqual(report["max_name_bytes"], len(b"a-hard.bin"))
            expected_total_names = sum(
                len(os.fsencode(rel)) + 1
                for rel in ("empty", "link-out", "pipe0", "sub", "sub/a-hard.bin", "sub/a.bin", "sub/测试")
            )
            self.assertEqual(report["total_name_bytes"], expected_total_names)
            self.assertTrue(report["fits_dbrd_budget"])
            self.assertTrue(report["fits_mla_limits"])
            self.assertTrue(report["has_special_files"])
            self.assertFalse(report["eligible_for_evaluation"])

    def test_symlink_root_and_negative_args_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            real = root / "real"
            real.mkdir()
            link = root / "sym"
            os.symlink(real, link)
            with self.assertRaises(ValueError):
                apfs_macos.measure_library_apple(link)
            with self.assertRaises(ValueError):
                apfs_macos.measure_library_apple(real, base_packed_bytes=-1)
            with self.assertRaises(ValueError):
                apfs_macos.measure_library_apple(real, base_extents=-1)

    def test_budget_limits_dbrd_and_mla(self):
        with tempfile.TemporaryDirectory() as tmp:
            apple = Path(tmp) / "Apple"
            apple.mkdir()
            (apple / "one").write_bytes(b"a")
            (apple / "two").write_bytes(b"b")
            (apple / "three-long-name").write_bytes(b"c")

            # DBRDISK1 byte limit exceeded when combined with base_packed_bytes.
            near_cap = packed_ramdisk.MAX_INPUT - 4096
            over_bytes = apfs_macos.measure_library_apple(apple, base_packed_bytes=near_cap)
            self.assertTrue(over_bytes["exceeds_dbrd_bytes"])
            self.assertFalse(over_bytes["fits_dbrd_budget"])
            self.assertFalse(over_bytes["eligible_for_evaluation"])

            # DBRDISK1 extent limit exceeded (65534 + 3 = 65537 > 65536).
            over_extents = apfs_macos.measure_library_apple(apple, base_extents=65534)
            self.assertFalse(over_extents["exceeds_dbrd_bytes"])
            self.assertTrue(over_extents["exceeds_dbrd_extents"])
            self.assertFalse(over_extents["fits_dbrd_budget"])
            self.assertFalse(over_extents["eligible_for_evaluation"])

            # Exact extent limit fits (65533 + 3 = 65536).
            exact_extents = apfs_macos.measure_library_apple(apple, base_extents=65533)
            self.assertFalse(exact_extents["exceeds_dbrd_extents"])
            self.assertTrue(exact_extents["fits_dbrd_budget"])
            self.assertTrue(exact_extents["eligible_for_evaluation"])

            # MLA_MAX_ENTS exceeded.
            over_ents = apfs_macos.measure_library_apple(apple, max_ents=2)
            self.assertTrue(over_ents["exceeds_mla_ents"])
            self.assertFalse(over_ents["fits_mla_limits"])
            self.assertFalse(over_ents["eligible_for_evaluation"])

            # MLA_NAMES_SZ exceeded.
            over_names = apfs_macos.measure_library_apple(apple, max_names_bytes=10)
            self.assertTrue(over_names["exceeds_mla_names"])
            self.assertFalse(over_names["fits_mla_limits"])
            self.assertFalse(over_names["eligible_for_evaluation"])

    def test_cli_isolated_mode_and_fail_on_exceed(self):
        with tempfile.TemporaryDirectory() as tmp:
            apple = Path(tmp) / "Apple"
            apple.mkdir()
            (apple / "ok.bin").write_bytes(b"ok")

            proc_ok = subprocess.run(
                [sys.executable, "-I", str(APFS_MACOS_PATH), "measure-library-apple", str(apple), "--fail-on-exceed"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc_ok.returncode, 0, proc_ok.stderr)
            payload = json.loads(proc_ok.stdout)
            self.assertIs(payload["materialize_default"], False)
            self.assertEqual(payload["file_count"], 1)
            self.assertTrue(payload["eligible_for_evaluation"])

            proc_over = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(APFS_MACOS_PATH),
                    "measure-library-apple",
                    str(apple),
                    "--base-packed-bytes",
                    str(packed_ramdisk.MAX_INPUT),
                    "--fail-on-exceed",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc_over.returncode, 2, proc_over.stderr)
            payload_over = json.loads(proc_over.stdout)
            self.assertTrue(payload_over["exceeds_dbrd_bytes"])
            self.assertFalse(payload_over["eligible_for_evaluation"])


if __name__ == "__main__":
    unittest.main()
