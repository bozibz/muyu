#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/deploy-nmv2-usb.py."""
from __future__ import annotations

import hashlib
import importlib.util
from pathlib import Path
import io
import contextlib
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "tools" / "lab" / "deploy-nmv2-usb.py"
SPEC = importlib.util.spec_from_file_location("deploy_nmv2_usb", TOOL_PATH)
assert SPEC and SPEC.loader
MOD = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MOD
SPEC.loader.exec_module(MOD)


def _make_nmpack(path: Path, rev: str) -> str:
    rev_b = rev.encode("ascii")
    payload = rev_b + b"ir3"
    hdr = bytearray(128)
    struct.pack_into("<I", hdr, 0, MOD.NMAC_MAGIC)
    struct.pack_into("<I", hdr, 16, len(payload))
    struct.pack_into("<I", hdr, 20, len(rev_b))
    key = hashlib.sha256(rev_b).digest()
    hdr[64:96] = key
    blob = bytes(hdr) + payload
    table_end = 16 + 48
    out = MOD.PACK_MAGIC + struct.pack("<II", 1, 0) + key + struct.pack("<QQ", table_end, len(blob)) + blob
    path.write_bytes(out)
    return hashlib.sha256(out).hexdigest()


class DeployNmv2UsbTests(unittest.TestCase):
    def test_self_test_passes(self) -> None:
        self.assertEqual(MOD.run_self_test(), 0)

    def test_verify_host_codesign_rejects_wrong_pagesize(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td) / MOD.BUNDLE_NAME
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(b"bin")

            fake_4k = mock.Mock(returncode=0, stdout="", stderr="Page size=4096\nCDHash=deadbeef\n")
            with mock.patch.object(MOD.subprocess, "run", return_value=fake_4k):
                with self.assertRaises(ValueError):
                    MOD.verify_host_codesign(bundle, pagesize=16384)

            # Substring decoy (e.g. Page size=163840) must NOT pass line-exact check.
            fake_decoy = mock.Mock(returncode=0, stdout="", stderr="Page size=163840\nCDHash=bad\n")
            with mock.patch.object(MOD.subprocess, "run", return_value=fake_decoy):
                with self.assertRaises(ValueError):
                    MOD.verify_host_codesign(bundle, pagesize=16384)

            fake_16k = mock.Mock(returncode=0, stdout="", stderr="Page size=16384\nCDHash=cafebabe\n")
            with mock.patch.object(MOD.subprocess, "run", return_value=fake_16k) as run_mock:
                self.assertEqual(MOD.verify_host_codesign(bundle, pagesize=16384), "cafebabe")
                # Must invoke codesign -d once for bin, once for bundle, and --verify once (3 calls total).
                self.assertEqual(run_mock.call_count, 3)

    def test_remote_script_is_clt_free_and_atomic(self) -> None:
        sha = "a" * 64
        old = "b" * 64
        np_sha = "c" * 64
        script = MOD.build_remote_install_script(
            stage_parent="/tmp",
            stage_name="nmv2-stage-1",
            install_dir="/System/Library/Extensions",
            backup_path="/private/var/tmp/NativeAdrenoMetalV2.backup",
            host_sha=sha,
            old_sha=old,
            nmpack_sha=np_sha,
            use_sudo=True,
        )
        MOD.assert_remote_script_clean(script)
        self.assertIn("sudo shasum -a 256", script)
        self.assertIn("atomic_swap_failed_rolled_back", script)
        self.assertIn("rollback_and_exit", script)
        self.assertIn("target_stage_nmpack_sha_mismatch", script)
        self.assertLess(script.index("FINAL_NP_SHA="), script.index('rm -rf "$PREV_SLOT"'))
        self.assertIn('BACKUP_PATH=', script)
        self.assertNotIn("python3", script)
        self.assertNotIn("strings", script)
        self.assertNotIn("codesign", script)

        with self.assertRaises(ValueError):
            MOD.build_ssh_command("-oProxyCommand=id", script)
        with self.assertRaises(ValueError):
            MOD.build_remote_install_script(
                stage_parent="/tmp",
                stage_name="../bad",
                install_dir="/System/Library/Extensions",
                backup_path="/private/var/tmp/bak",
                host_sha=sha,
            )

    def test_nmpack_requires_resign_and_stages_signed_copy(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = root / MOD.BUNDLE_NAME
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_text("<plist/>", encoding="utf-8")
            data = b"arm64e-nmv2-z31"
            (bundle / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(data)
            sha = hashlib.sha256(data).hexdigest()
            old = "0" * 64
            nmpack = root / "clean.nmpack"
            np_sha = _make_nmpack(nmpack, "air-to-nir-v124-z31-ns2-tc0")

            fake_16k = mock.Mock(returncode=0, stdout="", stderr="Page size=16384\nCDHash=12345678\n")
            with mock.patch.object(MOD.subprocess, "run", return_value=fake_16k):
                # Default refuses post-codesign injection.
                with self.assertRaises(ValueError):
                    MOD.verify_local_inputs(
                        bundle,
                        expected_sha=sha,
                        old_sha=old,
                        nmpack_path=nmpack,
                        pagesize=16384,
                        require_nmpack_revision="-v124-z31",
                    )
                # Explicit --resign-with-nmpack validates and stages into temp copy without mutating source bundle.
                info = MOD.verify_local_inputs(
                    bundle,
                    expected_sha=sha,
                    old_sha=old,
                    nmpack_path=nmpack,
                    resign_with_nmpack=True,
                    pagesize=16384,
                    require_nmpack_revision="-v124-z31",
                )
                self.assertEqual(info["nmpack_sha"], np_sha)
                self.assertEqual(info["cdhash"], "12345678")

                stage_root = root / "resign-stage"
                staged, new_cdhash = MOD.stage_and_resign_bundle_with_nmpack(
                    bundle, nmpack, stage_root, pagesize=16384
                )
                self.assertEqual(new_cdhash, "12345678")
                self.assertTrue((staged / MOD.NMPACK_REL).is_file())
                self.assertFalse((bundle / MOD.NMPACK_REL).exists())

            tar_bytes = MOD.build_bundle_tar_bytes(staged, "st1")
            with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:") as tf:
                info_bin = tf.getmember(f"st1/{MOD.BUNDLE_NAME}/Contents/MacOS/NativeAdrenoMetalV2")
                self.assertEqual(info_bin.mode, 0o755)
                info_np = tf.getmember(f"st1/{MOD.BUNDLE_NAME}/Contents/Resources/air-cache.nmpack")
                self.assertEqual(info_np.mode, 0o644)

    def test_resign_recomputes_host_sha_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = root / MOD.BUNDLE_NAME
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_text("<plist/>", encoding="utf-8")
            orig_bytes = b"arm64e-nmv2-z31-orig"
            resigned_bytes = b"arm64e-nmv2-z31-resigned-lcsig"
            (bundle / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(orig_bytes)
            orig_sha = hashlib.sha256(orig_bytes).hexdigest()
            resigned_sha = hashlib.sha256(resigned_bytes).hexdigest()
            nmpack = root / "clean.nmpack"
            _make_nmpack(nmpack, "air-to-nir-v124-z31-ns2-tc0")

            def _fake_codesign(cmd: list[str], **_kwargs: object) -> mock.Mock:
                if "--force" in cmd:
                    staged_dir = Path(cmd[-1])
                    (staged_dir / MOD.BIN_REL).write_bytes(resigned_bytes)
                    return mock.Mock(returncode=0, stdout="", stderr="")
                cdhash = "9999aaaa" if "nmv2-resign-" in cmd[-1] else "1111bbbb"
                return mock.Mock(returncode=0, stdout="", stderr=f"Page size=16384\nCDHash={cdhash}\n")

            argv = [
                "deploy-nmv2-usb.py",
                "--dry-run",
                "--target", "root@169.254.77.2",
                "--bundle", str(bundle),
                "--nmpack", str(nmpack),
                "--resign-with-nmpack",
                "--require-nmpack-revision=-v124-z31",
                "--expected-sha", orig_sha,
                "--old-sha", "0" * 64,
                "--pagesize", "16384",
            ]
            out = io.StringIO()
            with (
                mock.patch.object(MOD.subprocess, "run", side_effect=_fake_codesign),
                mock.patch.object(sys, "argv", argv),
                contextlib.redirect_stdout(out),
            ):
                rc = MOD.main()
            self.assertEqual(rc, 0)
            text = out.getvalue()
            self.assertIn(f"HOST_PRE_RESIGN_SHA={orig_sha}", text)
            self.assertEqual(text.count(f"HOST_SHA={resigned_sha}\n"), 2)
            self.assertIn(f"nmv2-stage-{resigned_sha[:12]}-", text)
            self.assertIn("HOST_OLD_CDHASH=1111bbbb", text)
            self.assertIn("HOST_CDHASH=9999aaaa", text)
            # Source bundle must remain untouched.
            self.assertEqual((bundle / MOD.BIN_REL).read_bytes(), orig_bytes)

            # Reject if post-resign SHA unexpectedly collides with --old-sha.
            argv_collide = argv.copy()
            argv_collide[argv_collide.index("--old-sha") + 1] = resigned_sha
            with (
                mock.patch.object(MOD.subprocess, "run", side_effect=_fake_codesign),
                mock.patch.object(sys, "argv", argv_collide),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                with self.assertRaises(ValueError):
                    MOD.main()


if __name__ == "__main__":
    unittest.main()
