#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/pack-air-cache-overlay.py."""
from __future__ import annotations

import hashlib
import importlib.util
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "tools" / "pack-air-cache-overlay.py"
SPEC = importlib.util.spec_from_file_location("pack_air_cache_overlay", TOOL_PATH)
assert SPEC and SPEC.loader
MOD = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MOD
SPEC.loader.exec_module(MOD)


def _make_nmir3(key_byte: int, payload: bytes = b"ir3-payload", *, revision: str | None = None) -> bytes:
    header = bytearray(128)
    struct.pack_into("<I", header, 0, MOD.NMAC_MAGIC)
    rev_bytes = revision.encode("ascii") if revision is not None else b""
    body = rev_bytes + payload
    if revision is not None:
        struct.pack_into("<I", header, 16, len(body))
        struct.pack_into("<I", header, 20, len(rev_bytes))
    key = bytes([key_byte]) * 32
    header[64:96] = key
    return bytes(header) + body


class PackAirCacheOverlayTests(unittest.TestCase):
    def test_pack_is_deterministic_sorted_and_verified(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cdir = root / "cache"
            (cdir / "b").mkdir(parents=True)
            (cdir / "a").mkdir(parents=True)
            (cdir / "b" / "z.nmir3").write_bytes(_make_nmir3(0x22, b"second"))
            (cdir / "a" / "x.nmir3").write_bytes(_make_nmir3(0x11, b"first"))

            out1 = root / "p1.nmpack"
            out2 = root / "p2.nmpack"
            n1, s1, h1 = MOD.pack_air_cache_dir(cdir, out1)
            n2, s2, h2 = MOD.pack_air_cache_dir(cdir, out2)
            self.assertEqual((n1, s1, h1), (n2, s2, h2))
            self.assertEqual(n1, 2)
            self.assertEqual(hashlib.sha256(out1.read_bytes()).hexdigest(), h1)
            self.assertEqual(MOD.verify_air_cache_pack(out1), 2)

            # Corrupt magic must fail verification.
            bad = bytearray(out1.read_bytes())
            bad[0:4] = b"NOPE"
            out_bad = root / "bad.nmpack"
            out_bad.write_bytes(bad)
            with self.assertRaises(ValueError):
                MOD.verify_air_cache_pack(out_bad)

    def test_stage_bundle_plan_a_with_pack_and_publish_marker(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = root / "NativeAdrenoMetalV2.bundle"
            (bundle / "Contents" / "MacOS").mkdir(parents=True)
            (bundle / "Contents" / "Info.plist").write_text("<plist/>")
            (bundle / "Contents" / "MacOS" / "NativeAdrenoMetalV2").write_bytes(b"bin")
            cdir = root / "cache"
            cdir.mkdir()
            (cdir / "s0.nmir3").write_bytes(_make_nmir3(0x33, b"shader"))

            overlay = root / "overlay"
            marker_rel, count = MOD.stage_bundle_overlay_dir(
                bundle, overlay, stage_dir="System/Library/Extensions", air_cache_dir=cdir
            )
            self.assertEqual(marker_rel, "System/Library/Extensions/NativeAdrenoMetalV2.publish")
            self.assertEqual(count, 1)
            self.assertTrue((overlay / marker_rel).is_file())
            pack_path = (
                overlay
                / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack"
            )
            self.assertTrue(pack_path.is_file())
            self.assertEqual(MOD.verify_air_cache_pack(pack_path), 1)

    def test_rejects_bad_stage_dir_and_duplicate_conflict(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = root / "NativeAdrenoMetalV2.bundle"
            bundle.mkdir()
            with self.assertRaises(ValueError):
                MOD.stage_bundle_overlay_dir(bundle, root / "ov", stage_dir="usr/local/bin")

            cdir = root / "cache"
            cdir.mkdir()
            (cdir / "a.nmir3").write_bytes(_make_nmir3(0x44, b"one"))
            (cdir / "b.nmir3").write_bytes(_make_nmir3(0x44, b"two"))
            with self.assertRaises(ValueError):
                MOD.pack_air_cache_dir(cdir, root / "dup.nmpack")

    def test_keep_revision_filters_stale_dir_and_pack_entries(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cdir = root / "cache"
            cdir.mkdir()
            (cdir / "v121.nmir3").write_bytes(
                _make_nmir3(0x11, b"old121", revision="air-to-nir-v121-nospill2-tc0")
            )
            (cdir / "v122.nmir3").write_bytes(
                _make_nmir3(0x22, b"old122", revision="air-to-nir-v122-ns2-ir3opt1-tc0")
            )
            (cdir / "v123.nmir3").write_bytes(
                _make_nmir3(0x33, b"old123", revision="air-to-nir-v123-ns2-ir3opt1-tc0")
            )
            (cdir / "v124a.nmir3").write_bytes(
                _make_nmir3(0x44, b"new124a", revision="air-to-nir-v124-z31-ns2-ir3opt1-tc0")
            )
            (cdir / "v124b.nmir3").write_bytes(
                _make_nmir3(0x55, b"new124b", revision="air-to-nir-v124-z31-ns2-ir3opt1-tc1")
            )
            (cdir / "legacy.nmir3").write_bytes(_make_nmir3(0x66, b"norev"))

            # Unfiltered pack preserves all 6 entries (backward compatibility).
            full_pack = root / "full.nmpack"
            n_full, _, _ = MOD.pack_air_cache_dir(cdir, full_pack)
            self.assertEqual(n_full, 6)
            revs = MOD.summarize_pack_revisions(full_pack)
            self.assertEqual(revs["<unknown>"], 1)
            self.assertEqual(revs["air-to-nir-v124-z31-ns2-ir3opt1-tc0"], 1)

            # Filtered pack from dir keeps only the 2 matching -v124-z31 entries.
            dir_clean = root / "dir-clean.nmpack"
            n_clean, _, h_dir = MOD.pack_air_cache_dir(cdir, dir_clean, keep_revision="-v124-z31")
            self.assertEqual(n_clean, 2)
            self.assertEqual(MOD.verify_air_cache_pack(dir_clean), 2)
            clean_revs = MOD.summarize_pack_revisions(dir_clean)
            self.assertEqual(
                clean_revs,
                {
                    "air-to-nir-v124-z31-ns2-ir3opt1-tc0": 1,
                    "air-to-nir-v124-z31-ns2-ir3opt1-tc1": 1,
                },
            )

            # Filtering the pre-packed full.nmpack produces byte-identical output.
            pack_clean = root / "pack-clean.nmpack"
            kept, dropped, _, h_pack, dropped_revs = MOD.filter_air_cache_pack(
                full_pack, pack_clean, keep_revision="-v124-z31"
            )
            self.assertEqual((kept, dropped), (2, 4))
            self.assertEqual(h_pack, h_dir)
            self.assertEqual(dropped_revs["<unknown>"], 1)
            self.assertEqual(dropped_revs["air-to-nir-v121-nospill2-tc0"], 1)
            self.assertEqual(dropped_revs["air-to-nir-v122-ns2-ir3opt1-tc0"], 1)
            self.assertEqual(dropped_revs["air-to-nir-v123-ns2-ir3opt1-tc0"], 1)

            # Staging an overlay with keep_revision filters stale pack entries in place.
            bundle = root / "NativeAdrenoMetalV2.bundle"
            (bundle / "Contents" / "MacOS").mkdir(parents=True)
            (bundle / "Contents" / "Info.plist").write_text("<plist/>")
            (bundle / "Contents" / "MacOS" / "NativeAdrenoMetalV2").write_bytes(b"bin")
            _, staged_count = MOD.stage_bundle_overlay_dir(
                bundle,
                root / "ov-filtered",
                stage_dir="System/Library/Extensions",
                air_cache_pack=full_pack,
                keep_revision="-v124-z31",
            )
            self.assertEqual(staged_count, 2)
            staged_pack = (
                root
                / "ov-filtered/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack"
            )
            self.assertEqual(hashlib.sha256(staged_pack.read_bytes()).hexdigest(), h_dir)

            # Fail closed if no entries match keep_revision.
            with self.assertRaises(ValueError):
                MOD.filter_air_cache_pack(full_pack, root / "empty.nmpack", keep_revision="-v999-none")
            with self.assertRaises(ValueError):
                MOD.pack_air_cache_dir(cdir, root / "empty2.nmpack", keep_revision="-v999-none")

    def test_pagesize_cli_flag_defaults_to_4096_and_accepts_16384(self) -> None:
        help_out = subprocess.run(
            [sys.executable, "-B", str(TOOL_PATH), "--help"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        self.assertIn("--pagesize {4096,16384}", help_out)
        self.assertIn("--turnip-bundle", help_out)
        self.assertIn("--extra-file", help_out)
        self.assertIn("--extra-dir", help_out)
        self.assertIn("--sync-disabled-jobs", help_out)
        self.assertIn("--disabled-jobs", help_out)
        bad = subprocess.run(
            [sys.executable, "-B", str(TOOL_PATH), "--pagesize", "8192"],
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("invalid choice", bad.stderr)

    def test_extra_file_and_dir_validation_and_staging(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_bin = root / "helper"
            src_bin.write_bytes(b"#!/bin/sh\necho ok\n")
            src_bin.chmod(0o755)
            src_plist = root / "org.muyu.test.plist"
            src_plist.write_text("<plist/>")
            src_dir = root / "assets"
            (src_dir / "sub").mkdir(parents=True)
            (src_dir / "sub" / "cfg.txt").write_text("hello")

            # Reject DISALLOWED_SHARED_DIRS (would lock writable Data dirs read-only).
            for bad_dest in (
                "usr/local/bin/muyu-battery-limit",
                "usr/local/libexec/muyu-osk",
                "Library/LaunchAgents/org.muyu.osk.plist",
                "Library/LaunchDaemons/org.muyu.daemon.plist",
                "private/etc/test.conf",
                "Applications/Foo.app/Contents/MacOS/Foo",
            ):
                with self.assertRaises(ValueError, msg=bad_dest):
                    MOD.resolve_extra_mount_dir(bad_dest)

            # Reject Library/Preferences (non-System/ mount lacks MNT_UNION and hides base-data-seed prefs).
            with self.assertRaises(ValueError):
                MOD.resolve_extra_mount_dir("Library/Preferences/com.apple.airplay.plist")
            with self.assertRaises(ValueError):
                MOD.resolve_extra_mount_dir("Library/Preferences")

            # Reject traversal and unknown mounts.
            for bad_dest in ("../System/Library/Extensions/x", "Library/Unknown/foo"):
                with self.assertRaises(ValueError, msg=bad_dest):
                    MOD.resolve_extra_mount_dir(bad_dest)

            # Stage valid extra files/dir beneath allowed union/project-owned mount prefixes.
            overlay = root / "overlay"
            bundle = root / "NativeAdrenoMetalV2.bundle"
            (bundle / "Contents" / "MacOS").mkdir(parents=True)
            (bundle / "Contents" / "MacOS" / "NativeAdrenoMetalV2").write_bytes(b"bin")
            marker_rel, _ = MOD.stage_bundle_overlay_dir(bundle, overlay)
            mounts = MOD.stage_extra_entries(
                overlay,
                extra_files=[
                    f"{src_plist}:System/Library/LaunchAgents/org.muyu.test.plist:0644",
                    f"{src_bin}:Library/Application Support/Muyu/helper:0755",
                ],
                extra_dirs=[f"{src_dir}:Library/Application Support/Muyu/assets"],
                reserved_paths={f"System/Library/Extensions/{MOD.BUNDLE_NAME}", marker_rel},
            )
            self.assertEqual(
                mounts,
                ["Library/Application Support/Muyu", "System/Library/LaunchAgents"],
            )
            staged_plist = overlay / "System/Library/LaunchAgents/org.muyu.test.plist"
            staged_bin = overlay / "Library/Application Support/Muyu/helper"
            staged_cfg = overlay / "Library/Application Support/Muyu/assets/sub/cfg.txt"
            self.assertTrue(staged_plist.is_file())
            self.assertEqual(stat.S_IMODE(staged_plist.stat().st_mode), 0o644)
            self.assertTrue(staged_bin.is_file())
            self.assertEqual(stat.S_IMODE(staged_bin.stat().st_mode), 0o755)
            self.assertEqual(staged_cfg.read_text(), "hello")

            # Reject collision with staged bundle or publish marker.
            with self.assertRaises(ValueError):
                MOD.stage_extra_entries(
                    overlay,
                    extra_files=[f"{src_plist}:System/Library/Extensions/{MOD.PUBLISH_MARKER_NAME}:0644"],
                    reserved_paths={f"System/Library/Extensions/{MOD.BUNDLE_NAME}", marker_rel},
                )

    def test_sync_disabled_jobs_staging(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            overlay = root / "overlay"
            bundle = root / "NativeAdrenoMetalV2.bundle"
            (bundle / "Contents" / "MacOS").mkdir(parents=True)
            (bundle / "Contents" / "Info.plist").write_text("<plist/>")
            (bundle / "Contents" / "MacOS" / "NativeAdrenoMetalV2").write_bytes(b"bin")
            marker_rel, _ = MOD.stage_bundle_overlay_dir(bundle, overlay)
            specs = MOD.build_disabled_jobs_extra_files()
            mounts = MOD.stage_extra_entries(
                overlay,
                extra_files=specs,
                reserved_paths={f"System/Library/Extensions/{MOD.BUNDLE_NAME}", marker_rel},
            )
            self.assertEqual(
                mounts,
                ["Library/Application Support/Muyu", "System/Library/LaunchDaemons"],
            )
            jobs_dst = overlay / MOD.OVERLAY_DISABLED_JOBS_DEST
            sh_dst = overlay / MOD.OVERLAY_PROJECT_LINKS_SCRIPT_DEST
            pl_dst = overlay / MOD.OVERLAY_PROJECT_LINKS_PLIST_DEST
            self.assertEqual(jobs_dst.read_bytes(), MOD.DEFAULT_DISABLED_JOBS_SRC.read_bytes())
            self.assertEqual(sh_dst.read_bytes(), MOD.DEFAULT_PROJECT_LINKS_SCRIPT_SRC.read_bytes())
            self.assertEqual(pl_dst.read_bytes(), MOD.DEFAULT_PROJECT_LINKS_PLIST_SRC.read_bytes())
            self.assertEqual(stat.S_IMODE(jobs_dst.stat().st_mode), 0o644)
            self.assertEqual(stat.S_IMODE(sh_dst.stat().st_mode), 0o755)
            self.assertEqual(stat.S_IMODE(pl_dst.stat().st_mode), 0o644)

    def test_turnip_bundle_staging_modes_and_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nmv2 = root / "NativeAdrenoMetalV2.bundle"
            (nmv2 / "Contents/MacOS").mkdir(parents=True)
            (nmv2 / "Contents/Info.plist").write_text("<plist/>")
            (nmv2 / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(b"nmv2")

            turnip = root / "TurnipMetal.bundle"
            (turnip / "Contents/MacOS").mkdir(parents=True)
            (turnip / "Contents/Resources").mkdir(parents=True)
            (turnip / "Contents/_CodeSignature").mkdir(parents=True)
            (turnip / "Contents/MacOS/TurnipMetal").write_bytes(b"turnip")
            (turnip / "Contents/Resources/libAdrenoCompiler.dylib").write_bytes(b"dylib")
            (turnip / "Contents/Resources/compiler.identity").write_text("a735-id\n")
            (turnip / "Contents/Info.plist").write_text("<plist/>")
            (turnip / "Contents/_CodeSignature/CodeResources").write_text("<plist/>")

            overlay = root / "overlay"
            marker_rel, _ = MOD.stage_bundle_overlay_dir(
                nmv2,
                overlay,
                stage_dir="System/Library/Extensions",
                turnip_bundle=turnip,
            )
            self.assertEqual(marker_rel, "System/Library/Extensions/NativeAdrenoMetalV2.publish")
            for rel, expected_mode in MOD.TURNIP_BUNDLE_REQUIRED_MODES.items():
                dst = overlay / "System/Library/Extensions/TurnipMetal.bundle" / rel
                self.assertTrue(dst.is_file(), rel)
                self.assertEqual(stat.S_IMODE(dst.stat().st_mode), expected_mode, rel)

            # Empty compiler.identity fails closed.
            (turnip / "Contents/Resources/compiler.identity").write_text("  \n")
            with self.assertRaisesRegex(ValueError, "compiler.identity"):
                MOD.stage_turnip_bundle(turnip, root / "ov-empty-id")

            # Missing libAdrenoCompiler.dylib fails closed.
            (turnip / "Contents/Resources/compiler.identity").write_text("a735-id\n")
            (turnip / "Contents/Resources/libAdrenoCompiler.dylib").unlink()
            with self.assertRaisesRegex(ValueError, "libAdrenoCompiler.dylib"):
                MOD.stage_turnip_bundle(turnip, root / "ov-missing-dylib")


if __name__ == "__main__":
    unittest.main()
