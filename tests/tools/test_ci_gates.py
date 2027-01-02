#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for GPL quarantine, MUYU guardrails, and boot-args CI gates."""
from __future__ import annotations

from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECK_LICENSES = REPO_ROOT / "tools/checks/check-licenses.py"
CHECK_GUARDRAILS = REPO_ROOT / "tools/checks/check-guardrails.py"
CHECK_BOOTARGS_LEN = REPO_ROOT / "tools/checks/check-bootargs-len.py"
CHECK_BOOT_ARGS = REPO_ROOT / "tools/checks/check-boot-args.py"

# Construct GPL test tokens via concatenation so diff-level GPL quarantine scans
# of this test file do not mistake synthetic fixtures for real GPL file headers.
_SPDX = "SPDX-License-" + "Identifier: "
_GPL2_ONLY = "GPL-" + "2.0-only"
_GPL2_LATER = "GPL-" + "2.0-or-later"
_GPL3_ONLY = "GPL-" + "3.0-only"
_GNU_HEADER = "GNU General " + "Public License"


def _load_module(name: str, path: Path):
    loader = SourceFileLoader(name, str(path))
    spec = spec_from_loader(loader.name, loader)
    assert spec is not None
    mod = module_from_spec(spec)
    sys.modules[loader.name] = mod
    loader.exec_module(mod)
    return mod


def _init_git_repo(repo: Path) -> None:
    subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "CI Test"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.email", "ci-test@example.invalid"], cwd=repo, check=True)
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "initial"], cwd=repo, check=True)


class GplQuarantineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mod = _load_module("check_licenses_mod", CHECK_LICENSES)

    def test_detect_gpl_line_positive_and_negative_cases(self) -> None:
        # Positive (must be rejected)
        rejected = (
            f"// {_SPDX}{_GPL2_ONLY}",
            f"/* {_SPDX}{_GPL2_LATER} */",
            f"# {_SPDX}{_GPL3_ONLY}",
            f"// {_SPDX}{_GPL2_ONLY} WITH Linux-syscall-note",
            f"// {_SPDX}{_GPL2_ONLY} AND MIT",
            f" * Redistribute under the terms of the {_GNU_HEADER} v2",
            f" * Licensed under {_GPL2_ONLY}",
            " * Released under GPL" + "v2+",
        )
        for line in rejected:
            with self.subTest(rejected=line):
                self.assertIsNotNone(self.mod.detect_gpl_line(line))

        # Negative (must be accepted)
        accepted = (
            f"// {_SPDX}BSD-2-Clause-Patent",
            f"// {_SPDX}MIT",
            f"// {_SPDX}APSL-2.0",
            f"// {_SPDX}{_GPL2_ONLY} OR MIT",
            f"// {_SPDX}(BSD-2-Clause OR {_GPL2_LATER})",
            f"// {_SPDX}LGPL-2.1-only",
            "// Clean-room note: zero GPL code copied (read as specification only).",
            "/* Reference: Linux driver foo.c (" + "GPL-2.0" + ", facts only; nothing copied). */",
        )
        for line in accepted:
            with self.subTest(accepted=line):
                self.assertIsNone(self.mod.detect_gpl_line(line))

    def test_patch_hunk_scanner_rejects_added_gpl_and_respects_quarantine(self) -> None:
        patch_with_gpl = (
            "diff --git a/osfmk/arm64/demo.c b/osfmk/arm64/demo.c\n"
            "--- a/osfmk/arm64/demo.c\n"
            "+++ b/osfmk/arm64/demo.c\n"
            "@@ -1,3 +1,5 @@\n"
            f"-// {_SPDX}{_GPL2_ONLY}\n"
            f" // context {_GPL2_ONLY}\n"
            "+// Clean line\n"
            f"+// {_SPDX}{_GPL2_ONLY}\n"
            f"+ * This file is under the {_GNU_HEADER}.\n"
        )
        hits = self.mod.scan_patch_text("kernel/patches/xnu/demo.patch", patch_with_gpl)
        self.assertEqual(len(hits), 2, hits)
        self.assertEqual(hits[0].inner_path, "osfmk/arm64/demo.c")
        self.assertEqual(hits[0].line_no, 8)
        self.assertEqual(hits[1].line_no, 9)

        # Strict quarantine prefixes cannot be bypassed even if named in allowlist.
        for strict_path in (
            "kernel/patches/xnu/demo.patch",
            "boot/patches/demo.patch",
            "firmware/boot-manager/demo.patch",
            "userland/metal/mesa/demo.patch",
        ):
            strict_hits = self.mod.scan_patch_text(strict_path, patch_with_gpl, allowlist={strict_path})
            self.assertEqual(len(strict_hits), 2, strict_path)

        # Clean dual-licensed patch passes.
        clean_patch = (
            "diff --git a/osfmk/arm64/demo.c b/osfmk/arm64/demo.c\n"
            "--- a/osfmk/arm64/demo.c\n"
            "+++ b/osfmk/arm64/demo.c\n"
            "@@ -1,2 +1,4 @@\n"
            f"+// {_SPDX}BSD-2-Clause OR {_GPL2_ONLY}\n"
            "+int ok = 1;\n"
        )
        self.assertEqual(self.mod.scan_patch_text("kernel/patches/xnu/clean.patch", clean_patch), [])

        # Host-side image patch explicitly listed in NOTICE's GPL section is allowed;
        # unlisted image patch is still rejected.
        notice = (
            "BSD-2-Clause-Patent\n"
            "  tools/\n\n"
            "GPL-2.0-only / GPL-2.0-or-later\n"
            "  image/patches/allowed-host.patch\n\n"
            "MIT\n"
            "  drivers/soc/gpu/\n"
        )
        allow = self.mod.parse_notice_gpl_allowlist(notice)
        self.assertIn("image/patches/allowed-host.patch", allow)
        self.assertEqual(self.mod.scan_patch_text("image/patches/allowed-host.patch", patch_with_gpl, allowlist=allow), [])
        self.assertEqual(len(self.mod.scan_patch_text("image/patches/unlisted.patch", patch_with_gpl, allowlist=allow)), 2)

    def test_git_diff_and_staged_quarantine_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "NOTICE").write_text("BSD-2-Clause-Patent\n  drivers/\n", encoding="utf-8")
            (repo / "drivers/demo").mkdir(parents=True)
            (repo / "drivers/demo/clean.cpp").write_text(f"// {_SPDX}BSD-2-Clause-Patent\nint a = 1;\n", encoding="utf-8")
            _init_git_repo(repo)

            # Baseline passes cleanly.
            res_ok = subprocess.run(
                [sys.executable, "-B", str(CHECK_LICENSES), "--root", str(repo), "--diff", "HEAD"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_ok.returncode, 0, res_ok.stdout + res_ok.stderr)

            # Adding an undocumented GPL header in a staged source file fails --staged.
            bad_src = repo / "drivers/demo/bad.cpp"
            bad_src.write_text(f"// {_SPDX}{_GPL2_ONLY}\nint bad = 1;\n", encoding="utf-8")
            subprocess.run(["git", "add", "drivers/demo/bad.cpp"], cwd=repo, check=True)
            res_staged = subprocess.run(
                [sys.executable, "-B", str(CHECK_LICENSES), "--root", str(repo), "--staged"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_staged.returncode, 1)
            self.assertIn("GPL quarantine (diff)", res_staged.stderr)
            self.assertIn("drivers/demo/bad.cpp", res_staged.stderr)

            # Commit bad source and verify --diff HEAD~1 catches it too.
            subprocess.run(["git", "commit", "-q", "-m", "add bad"], cwd=repo, check=True)
            res_diff = subprocess.run(
                [sys.executable, "-B", str(CHECK_LICENSES), "--root", str(repo), "--diff", "HEAD~1"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_diff.returncode, 1)
            self.assertIn("GPL quarantine (diff)", res_diff.stderr)

            # Replace with clean BSD-2-Clause-Patent file, then add a bad .patch file.
            bad_src.write_text(f"// {_SPDX}BSD-2-Clause-Patent\nint good = 1;\n", encoding="utf-8")
            patch_dir = repo / "kernel/patches"
            patch_dir.mkdir(parents=True)
            (patch_dir / "bad.patch").write_text(
                "diff --git a/osfmk/x.c b/osfmk/x.c\n"
                "--- a/osfmk/x.c\n"
                "+++ b/osfmk/x.c\n"
                "@@ -1,1 +1,2 @@\n"
                " int x;\n"
                f"+// {_SPDX}{_GPL3_ONLY}\n",
                encoding="utf-8",
            )
            res_patch = subprocess.run(
                [sys.executable, "-B", str(CHECK_LICENSES), "--root", str(repo)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_patch.returncode, 1)
            self.assertIn("GPL quarantine (patch)", res_patch.stderr)
            self.assertIn("kernel/patches/bad.patch", res_patch.stderr)

    def test_real_repo_passes_license_and_patch_quarantine(self) -> None:
        res = subprocess.run(
            [sys.executable, "-B", str(CHECK_LICENSES)],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("patches scanned", res.stdout)


class GuardrailsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mod = _load_module("check_guardrails_mod", CHECK_GUARDRAILS)

    def test_real_repo_passes_all_guardrails(self) -> None:
        res = subprocess.run(
            [sys.executable, "-B", str(CHECK_GUARDRAILS)],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("guardrails check passed", res.stdout)

    def test_each_guardrail_regression_is_caught(self) -> None:
        cases = (
            (
                "adreno-ring-drop-flush",
                "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.cpp",
                lambda s: s.replace("RingCacheFlush7", "RingNoop"),
                "adreno-ring",
            ),
            (
                "adreno-ring-comment-out-wfi",
                "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.cpp",
                lambda s: s.replace("packet(words, n, RingWaitForIdle, nullptr, 0);", "// packet(words, n, RingWaitForIdle, nullptr, 0);"),
                "adreno-ring",
            ),
            (
                "series-comment-out-pmap-patch",
                "kernel/patches/xnu-12377.121.6/series",
                lambda s: "# " + s,
                "pmap-wimg-flush",
            ),
            (
                "piano-irq-spread-flipped-to-1",
                "drivers/common/irq/PianoIrq.h",
                lambda s: s.replace('bootArg("piano-irq-spread", 0)', 'bootArg("piano-irq-spread", 1)'),
                "piano-irq-spread",
            ),
            (
                "ufs-data-persist-flipped-to-2",
                "drivers/soc/ufs/NativeUfs.cpp",
                lambda s: s.replace("uint32_t(0)", "uint32_t(2)"),
                "data-persist",
            ),
            (
                "kc-data-persist-flipped",
                "tools/boot/boot-build-kc.py",
                lambda s: s.replace("data-persist=0", "data-persist=2"),
                "data-persist",
            ),
            (
                "build-persistent-default-true",
                "tools/build",
                lambda s: s.replace("persistent=False", "persistent=True"),
                "data-persist",
            ),
            (
                "drivers-py-drop-frame-warn",
                "tools/build-support/drivers.py",
                lambda s: "# " + s,
                "frame-warn",
            ),
            (
                "kernel-py-drop-frame-warn",
                "tools/build-support/kernel.py",
                lambda s: s.replace("-Wframe-larger-than=2048", "-Wframe-larger-than=8192"),
                "frame-warn",
            ),
        )
        for label, rel, mutate, expected_tag in cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                self.mod._write_synthetic_valid_tree(root)
                self.assertEqual(self.mod.check_all(root), [])
                target = root / rel
                target.write_text(mutate(target.read_text(encoding="utf-8")), encoding="utf-8")
                errs = self.mod.check_all(root)
                self.assertTrue(errs, f"expected guardrail failure for {label}")
                self.assertTrue(any(expected_tag in e for e in errs), (label, errs))

        # Deleting the pmap patch file itself also fails.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self.mod._write_synthetic_valid_tree(root)
            (root / "kernel/patches/xnu-12377.121.6/local/pmap-batch-wimg-flush.patch").unlink()
            errs = self.mod.check_all(root)
            self.assertTrue(any("pmap-wimg-flush" in e for e in errs), errs)


class BootArgsValidationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.len_mod = _load_module("check_bootargs_len_mod", CHECK_BOOTARGS_LEN)
        cls.args_mod = _load_module("check_boot_args_mod", CHECK_BOOT_ARGS)

    def test_real_repo_boards_muyu_all_configs_pass(self) -> None:
        targets = self.len_mod.discover_board_targets(REPO_ROOT)
        rels = [p.relative_to(REPO_ROOT).as_posix() for p, _ in targets]
        self.assertIn("boards/muyu/profiles/daily-quiet.plist", rels)
        self.assertIn("boards/muyu/Sample.plist", rels)
        self.assertIn("boards/muyu/boot-args-golden.toml", rels)
        self.assertIn("boards/muyu/board.toml", rels)

        res = subprocess.run(
            [sys.executable, "-B", str(CHECK_BOOTARGS_LEN)],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        for rel in rels:
            self.assertIn(rel, res.stdout)

    def test_plist_checks_all_profiles_ascii_duplicates_and_nvram_delete(self) -> None:
        guid = self.len_mod.APPLE_COMMON_GUID
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            # Non-active profile overflow is caught (even when active profile fits).
            p_overflow = root / "overflow.plist"
            p_overflow.write_bytes(plistlib.dumps({
                "Misc": {
                    "Boot": {"Profile": "Performance"},
                    "Profiles": {
                        "Performance": {"BootArgs": "p=1"},
                        "Battery": {"BootArgs": "b=" + ("y" * 20)},
                    },
                },
                "NVRAM": {"Add": {guid: {"boot-args": "a=" + ("x" * 1010)}}},
            }))
            _, _, errs = self.len_mod.check_file(p_overflow)
            self.assertEqual(len(errs), 1, errs)
            self.assertIn("Misc.Profiles.Battery", errs[0])

            # Duplicate key in base or profile BootArgs fails.
            p_dup = root / "dup.plist"
            p_dup.write_bytes(plistlib.dumps({
                "Misc": {
                    "Profiles": {"Balanced": {"BootArgs": "x=1 y=2 x=3"}},
                },
                "NVRAM": {"Add": {guid: {"boot-args": "a=1 b=2 a=4"}}},
            }))
            _, _, errs_dup = self.len_mod.check_file(p_dup)
            self.assertEqual(len(errs_dup), 2, errs_dup)
            self.assertTrue(all("duplicate" in e for e in errs_dup))

            # Non-ASCII in NVRAM.Delete boot-args key fails.
            p_del = root / "del_nonascii.plist"
            p_del.write_bytes(plistlib.dumps({
                "NVRAM": {
                    "Add": {guid: {"boot-args": "a=1"}},
                    "Delete": {guid: ["boot-args:bad-中文"]},
                },
            }))
            _, _, errs_del = self.len_mod.check_file(p_del)
            self.assertEqual(len(errs_del), 1, errs_del)
            self.assertIn("NVRAM.Delete", errs_del[0])
            self.assertIn("ASCII", errs_del[0])

    def test_toml_golden_board_and_unixnu_formats(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Golden recipe TOML: catches non-ASCII and duplicate keys.
            golden = root / "boot-args-golden.toml"
            golden.write_text('[baseline]\ntokens = ["a=1", "b=中文", "a=2"]\n', encoding="utf-8")
            _, _, errs = self.len_mod.check_file(golden, max_bytes=4095)
            self.assertEqual(len(errs), 2, errs)
            self.assertTrue(any("ASCII" in e for e in errs))
            self.assertTrue(any("duplicate" in e for e in errs))

            # Board stage0 TOML: catches control chars.
            board = root / "board.toml"
            board.write_text(
                '[boot.stage0]\ncharger_bootargs = ["androidboot.mode=charger"]\n'
                'recovery_bootargs = ["androidboot.mode=recovery\\tbad"]\n',
                encoding="utf-8",
            )
            _, _, b_errs = self.len_mod.check_file(board)
            self.assertEqual(len(b_errs), 1, b_errs)
            self.assertIn("ASCII", b_errs[0])

            # Auto-discovery picks up new profile plists under boards/muyu/profiles/.
            fake_repo = root / "repo"
            prof_dir = fake_repo / "boards/muyu/profiles"
            prof_dir.mkdir(parents=True)
            (prof_dir / "new-profile.plist").write_bytes(plistlib.dumps({
                "NVRAM": {"Add": {self.len_mod.APPLE_COMMON_GUID: {"boot-args": "z=" + ("q" * 1024)}}},
            }))
            cli = subprocess.run(
                [sys.executable, "-B", str(CHECK_BOOTARGS_LEN), "--root", str(fake_repo)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(cli.returncode, 1)
            self.assertIn("new-profile.plist", cli.stderr)

    def test_check_boot_args_cli_enforces_ascii_and_duplicates(self) -> None:
        ok = subprocess.run(
            [sys.executable, "-B", str(CHECK_BOOT_ARGS), "--boot-args", "-v native-ufs-root=1 data-persist=0"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)

        dup = subprocess.run(
            [sys.executable, "-B", str(CHECK_BOOT_ARGS), "--boot-args", "a=1 b=2 a=3"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(dup.returncode, 1)
        self.assertIn("duplicate", dup.stderr)

        dup_allowed = subprocess.run(
            [sys.executable, "-B", str(CHECK_BOOT_ARGS), "--allow-duplicates", "--boot-args", "a=1 b=2 a=3"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(dup_allowed.returncode, 0, dup_allowed.stdout + dup_allowed.stderr)
        self.assertIn("warning: duplicate", dup_allowed.stderr)

        nonascii = subprocess.run(
            [sys.executable, "-B", str(CHECK_BOOT_ARGS), "--boot-args", "-v foo=中文"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(nonascii.returncode, 1)
        self.assertIn("ASCII", nonascii.stderr)


if __name__ == "__main__":
    unittest.main()
