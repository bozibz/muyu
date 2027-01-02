#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for Wave B6 tools hygiene, mixed16k codesign wiring, and trust gate."""
from __future__ import annotations

import hashlib
import importlib.util
import os
from pathlib import Path
import plistlib
import runpy
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "image"))


def _load(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class B6ToolsHygieneTest(unittest.TestCase):
    def test_refresh_iig_mtimes(self) -> None:
        build_mod = runpy.run_path(str(ROOT / "tools/build"))
        refresh = build_mod["refresh_iig_mtimes"]
        with tempfile.TemporaryDirectory() as tmp:
            builder = Path(tmp) / "builder"
            iig_file = builder / "k27/iig/iokit/IOUserClient.h"
            iig_file.parent.mkdir(parents=True)
            iig_file.write_text("// pregenerated\n")

            targets = []
            for dname in ("hdrs-obj", "hdrs-16k-obj", "native-obj", "native-16k-obj"):
                t = builder / "out/x12377/build/xnu" / dname / "iokit/IOUserClient.h"
                t.parent.mkdir(parents=True)
                t.write_text("// pregenerated\n")
                os.utime(t, (1_000_000_000, 1_000_000_000))
                targets.append(t)

            # When a .iig source changed, do NOT bump pre-generated header mtimes.
            skipped = refresh(builder, ["iokit/Kernel/IOUserClient.iig"])
            self.assertEqual(skipped, 0)
            for t in targets:
                self.assertEqual(int(t.stat().st_mtime), 1_000_000_000)

            # When only non-.iig files changed, bump all four obj dirs.
            touched = refresh(builder, ["osfmk/vm/vm_resident.c"])
            self.assertEqual(touched, 4)
            for t in targets:
                self.assertGreater(t.stat().st_mtime, 1_000_000_000)

    def test_build_boot_args_clean_defaults(self) -> None:
        build_mod = runpy.run_path(str(ROOT / "tools/build"))
        args = build_mod["build_boot_args"](0xA7000000, 0x100000, seeded=True)
        tokens = args.split()
        self.assertNotIn("-v", tokens)
        self.assertFalse(any(t.startswith("vm_compression_limit=") for t in tokens))
        self.assertIn("vm_compressor=4", tokens)
        self.assertIn("vm_compressor_validation=0", tokens)
        self.assertNotIn("vm_compressor=2", tokens)

    def test_check_boot_args_golden_b5_fixture_and_boot16k(self) -> None:
        chk = _load("check_boot_args_golden", "tools/checks/check-boot-args-golden.py")
        b5_tokens = [
            "sheng-smp=1",
            "armcpu-spi-ipi=1",
            "vm_compressor=4",
            "vm_compressor_validation=0",
            "sm8750-bt-delay=5",
            "piano-usbhost-delay=5",
            "native-ufs-esp=1",
            "muyu-audio=192",
            "muyu-thermal-performance=1",
        ]
        for forbidden in ("-v", "vm_compression_limit", "ca-metal-stats", "piano-dpu-cadence", "muyu-touch-doze-rearm"):
            self.assertFalse(any(t == forbidden or t.startswith(forbidden + "=") for t in b5_tokens))

        with tempfile.TemporaryDirectory() as tmp:
            plist_path = Path(tmp) / "Sample.plist"
            plist_path.write_bytes(
                plistlib.dumps(
                    {
                        "NVRAM": {
                            "Add": {
                                chk.APPLE_COMMON_GUID: {
                                    "boot-args": " ".join(b5_tokens),
                                }
                            }
                        }
                    }
                )
            )
            boot16k = chk.build_synthetic_boot_bin(" ".join(b5_tokens), Path(tmp) / "BOOT-16k.BIN")
            ok, notes = chk.check_external_boot_args(plist_path, external_dir=Path(tmp))
            self.assertTrue(ok, notes)
            self.assertTrue(any("BOOT-16k.BIN" in n and n.startswith("PASS") for n in notes), notes)

            # Adding a dropped B5 flag fails lint.
            drifted = chk.build_synthetic_boot_bin(" ".join([*b5_tokens, "-v"]), Path(tmp) / "drift.BIN")
            ok2, _, errs2 = chk.lint_boot_bin(drifted, plist_path)
            self.assertFalse(ok2)
            self.assertIn("added: -v", errs2)
            self.assertTrue(boot16k.is_file())

    def test_menubar_codesign_pagesize(self) -> None:
        mb = _load("menubar_build", "userland/menubar/build.py")
        cmd_rc = mb.make_signer_command("/opt/rcodesign", Path("/tmp/MuyuControl"), codesign_pagesize=16384)
        self.assertIn("--pagesize", cmd_rc)
        self.assertEqual(cmd_rc[cmd_rc.index("--pagesize") + 1], "16384")

        cmd_cs = mb.make_signer_command("/usr/bin/codesign", Path("/tmp/MuyuControl"), codesign_pagesize=16384)
        self.assertEqual(cmd_cs[:4], ["/usr/bin/codesign", "--force", "--sign", "-"])
        self.assertIn("--pagesize", cmd_cs)
        self.assertEqual(cmd_cs[cmd_cs.index("--pagesize") + 1], "16384")

        with self.assertRaises(ValueError):
            mb.make_signer_command("/usr/bin/codesign", Path("/tmp/MuyuControl"), codesign_pagesize=8192)

    def test_trust_gate_rejects_4k_under_min_pagesize_16384(self) -> None:
        import trust_gate

        with tempfile.TemporaryDirectory() as tmp:
            root_img = Path(tmp) / "root.img"
            seed_img = Path(tmp) / "seed.img"
            root_img.write_bytes(b"root-bytes")
            seed_img.write_bytes(b"seed-bytes")
            binding = trust_gate.root_binding(root_img)
            seed_sha = hashlib.sha256(seed_img.read_bytes()).hexdigest()

            inv_bad = dict(
                **binding,
                seed_sha256=seed_sha,
                project_sha256=None,
                records=[
                    dict(
                        path="/image/Project/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
                        cpu=0x100000C,
                        subtype=2,
                        filetype=6,
                        hash_type=2,
                        cdhash="aa" * 20,
                        page_size=4096,
                    )
                ],
            )
            self.assertFalse(trust_gate.gate(inv_bad, root_img, seed_img, [], min_pagesize=16384))

            inv_ok = dict(
                **binding,
                seed_sha256=seed_sha,
                project_sha256=None,
                records=[
                    dict(
                        path="/image/Project/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
                        cpu=0x100000C,
                        subtype=2,
                        filetype=6,
                        hash_type=2,
                        cdhash="bb" * 20,
                        page_size=16384,
                    ),
                    dict(
                        path="/image/Data/unpaged",
                        cpu=0x100000C,
                        subtype=2,
                        filetype=2,
                        hash_type=2,
                        cdhash="cc" * 20,
                        page_size=0,
                    ),
                ],
            )
            self.assertTrue(trust_gate.gate(inv_ok, root_img, seed_img, [], min_pagesize=16384))


if __name__ == "__main__":
    unittest.main()
