#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for tools/pr-check using synthetic temporary repositories."""
from __future__ import annotations

import hashlib
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
import io
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from contextlib import redirect_stdout

REPO_ROOT = Path(__file__).resolve().parents[2]
PR_CHECK_PATH = REPO_ROOT / "tools" / "pr-check"

SCRIPT_NAMES = (
    "privacy-scan.py",
    "checks/check-doc-links.py",
    "gen-status.py",
    "checks/check-local-paths.py",
    "checks/check-licenses.py",
    "checks/check-repo-integrity.py",
    "checks/check-porting.py",
    "checks/check-patch-series.py",
    "checks/check-pins.py",
    "checks/check-layers.py",
    "checks/check-no-poll.py",
    "muyu-validate",
    "checks/check-boot-args-golden.py",
    "checks/check-bootargs-len.py",
    "checks/check-memory-map-overlap.py",
    "checks/check-preflash-bundles.py",
    "checks/check-kext-compile.py",
    "host-tests.py",
)


def load_pr_check_module():
    loader = SourceFileLoader("pr_check_mod", str(PR_CHECK_PATH))
    spec = spec_from_loader(loader.name, loader)
    assert spec is not None
    module = module_from_spec(spec)
    sys.modules[loader.name] = module
    loader.exec_module(module)
    return module


def snapshot_tree(root: Path) -> dict[str, str]:
    state: dict[str, str] = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.is_dir():
            state[rel + "/"] = "DIR"
        else:
            state[rel] = hashlib.sha256(path.read_bytes()).hexdigest()
    return state


def make_fake_repo(base: Path, *, log_file: Path, fail_map: dict[str, int] | None = None,
                   omit: set[str] | None = None) -> Path:
    fail_map = fail_map or {}
    omit = omit or set()
    repo = base / "repo"
    tools = repo / "tools"
    tools.mkdir(parents=True)
    shutil.copy2(PR_CHECK_PATH, tools / "pr-check")
    (repo / "helper_mod.py").write_text("VALUE = 1\n", encoding="utf-8")

    for name in SCRIPT_NAMES:
        if name in omit:
            continue
        code = fail_map.get(name, 0)
        parent_idx = 2 if "/" in name else 1
        script = f"""#!/usr/bin/env python3
import os, py_compile, sys
from pathlib import Path
root = Path(__file__).resolve().parents[{parent_idx}]
py_compile.compile(str(root / "helper_mod.py"), doraise=True)
assert os.environ.get("PYTHONDONTWRITEBYTECODE") == "1"
assert os.environ.get("PYTHONPYCACHEPREFIX")
with open({str(log_file)!r}, "a", encoding="utf-8") as fh:
    fh.write({name!r} + " " + " ".join(sys.argv[1:]) + "\\n")
sys.exit({code})
"""
        dest = tools / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(script, encoding="utf-8")

    subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "Test User"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=repo, check=True)
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=repo, check=True)
    return repo


class PrCheckTests(unittest.TestCase):
    def test_external_directory_precedence_is_shared(self):
        pr = load_pr_check_module()
        with tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, {"HOME": tmp}, clear=True):
            resolve = runpy.run_path(str(REPO_ROOT / "tools/checks/check-preflash-bundles.py"))["resolve_external_dir"]
            base = Path(tmp)
            for key, dest in ((None, "muyu-build/latest"), ("MUYU_BUILD_DIR", "current"),
                              ("MUYU_PREFLASH_DIR", "preflash"), (None, "explicit")):
                if key:
                    os.environ[key] = "~/" + dest
                explicit = base / dest if dest == "explicit" else None
                self.assertEqual(resolve(explicit), base / dest)
                steps = pr.build_steps(REPO_ROOT, preflash=True, preflash_dir=explicit)
                selected = [s for s in steps if s.name in ("boot-args", "verify-bundle")]
                self.assertEqual(len(selected), 2)
                for step in selected:
                    self.assertEqual(step.cmd[step.cmd.index("--external-dir") + 1], str(base / dest))

    def _run_cli(self, repo: Path, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-B", str(repo / "tools" / "pr-check"), *args],
            cwd=repo,
            capture_output=True,
            text=True,
        )

    def test_list_quick_and_full_do_not_execute_anything(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)

            quick = self._run_cli(repo, "--quick", "--list")
            self.assertEqual(quick.returncode, 0, quick.stderr)
            self.assertIn("[RUN ] pins", quick.stdout)
            self.assertIn("[SKIP] host-tests", quick.stdout)
            self.assertIn("host-tests.py --all", quick.stdout)
            self.assertFalse(log.exists())

            full = self._run_cli(repo, "--full", "--list")
            self.assertEqual(full.returncode, 0, full.stderr)
            self.assertIn("[RUN ] host-tests", full.stdout)
            self.assertIn("host-tests.py --all", full.stdout)
            self.assertFalse(log.exists())

    def test_quick_all_pass_skips_host_tests_and_is_readonly(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)
            before = snapshot_tree(repo)

            proc = self._run_cli(repo, "--quick")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS    privacy-scan", proc.stdout)
            self.assertIn("PASS    pins", proc.stdout)
            self.assertIn("PASS    boot-args", proc.stdout)
            self.assertIn("SKIP    host-tests", proc.stdout)
            self.assertIn("Summary: 16 passed, 0 failed, 1 skipped", proc.stdout)

            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(calls), 15)
            self.assertFalse(any(line.startswith("host-tests.py") for line in calls))
            self.assertEqual(snapshot_tree(repo), before)
            self.assertFalse((repo / "__pycache__").exists())

    def test_full_runs_host_tests_with_all_flag(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)
            before = snapshot_tree(repo)

            proc = self._run_cli(repo, "--full")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS    host-tests", proc.stdout)
            self.assertIn("Summary: 17 passed, 0 failed, 0 skipped", proc.stdout)

            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn("host-tests.py --all", calls)
            self.assertEqual(snapshot_tree(repo), before)

    def test_failure_aggregation_continues_remaining_steps(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log, fail_map={"checks/check-doc-links.py": 2})

            proc = self._run_cli(repo, "--full")
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL    doc-links", proc.stdout)
            self.assertIn("exit=2", proc.stdout)
            self.assertIn("PASS    pins", proc.stdout)
            self.assertIn("PASS    host-tests", proc.stdout)
            self.assertIn("Summary: 16 passed, 1 failed, 0 skipped", proc.stdout)

            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn("checks/check-pins.py ", calls)
            self.assertIn("host-tests.py --all", calls)

    def test_missing_script_fails_and_continues(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log, omit={"checks/check-licenses.py"})

            proc = self._run_cli(repo, "--quick")
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL    licenses", proc.stdout)
            self.assertIn("missing script: tools/checks/check-licenses.py", proc.stdout)
            self.assertIn("PASS    pins", proc.stdout)
            self.assertIn("SKIP    host-tests", proc.stdout)
            self.assertIn("Summary: 15 passed, 1 failed, 1 skipped", proc.stdout)

    def test_diff_and_staged_passthrough_and_arg_validation(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)

            diff_run = self._run_cli(repo, "--quick", "--diff", "HEAD")
            self.assertEqual(diff_run.returncode, 0, diff_run.stdout + diff_run.stderr)
            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn("privacy-scan.py --diff HEAD", calls)

            log.unlink()
            staged_run = self._run_cli(repo, "--quick", "--staged")
            self.assertEqual(staged_run.returncode, 0, staged_run.stdout + staged_run.stderr)
            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn("privacy-scan.py --staged", calls)

            bad_cases = (
                ("--quick", "--full"),
                ("--diff", "HEAD", "--staged"),
                ("--diff", "-bad"),
                ("--diff", ""),
            )
            for bad in bad_cases:
                res = self._run_cli(repo, *bad)
                self.assertEqual(res.returncode, 2, f"expected usage error for {bad}")

    def test_keyboard_interrupt_marks_remaining_skipped_and_returns_130(self):
        mod = load_pr_check_module()
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)
            seen: list[str] = []

            def fake_runner(cmd, _cwd, _env):
                seen.append(Path(cmd[-1]).name if cmd[0] == sys.executable else cmd[0])
                if len(seen) == 2:
                    raise KeyboardInterrupt()
                return 0

            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = mod.main(["--full"], root=repo, runner=fake_runner)
            output = buf.getvalue()
            self.assertEqual(rc, 130)
            self.assertIn("PASS    whitespace", output)
            self.assertIn("SKIP    privacy-scan", output)
            self.assertIn("interrupted", output)
            self.assertIn("Summary: 1 passed, 0 failed, 16 skipped", output)

    def test_preflash_plan_and_require_external_no_skip(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)

            plan = self._run_cli(repo, "--preflash", "--list")
            self.assertEqual(plan.returncode, 0, plan.stderr)
            self.assertIn("pr-check plan (preflash mode, read-only):", plan.stdout)
            self.assertIn("[RUN ] boot-args", plan.stdout)
            self.assertIn("--require-external", plan.stdout)
            self.assertIn("[RUN ] verify-bundle", plan.stdout)
            self.assertIn("[SKIP] host-tests", plan.stdout)
            self.assertFalse(log.exists())

            ext_dir = Path(tmp) / "custom-winf"
            proc = self._run_cli(repo, "--preflash", "--preflash-dir", str(ext_dir))
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS    boot-args", proc.stdout)
            self.assertIn("PASS    verify-bundle", proc.stdout)
            self.assertIn("SKIP    host-tests", proc.stdout)
            self.assertIn("Summary: 17 passed, 0 failed, 1 skipped", proc.stdout)
            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn(
                f"checks/check-boot-args-golden.py --require-external --external-dir {ext_dir}",
                calls,
            )
            self.assertIn(
                f"checks/check-preflash-bundles.py --require-external --external-dir {ext_dir}",
                calls,
            )

            # Real script: missing external directory MUST fail (exit != 0), never SKIP.
            missing_dir = Path(tmp) / "does-not-exist"
            real_bundle_chk = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/checks/check-preflash-bundles.py"),
                    "--require-external",
                    "--external-dir",
                    str(missing_dir),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(real_bundle_chk.returncode, 0)
            self.assertIn("FAIL missing required preflash file(s)", real_bundle_chk.stderr)
            self.assertNotIn("SKIP", real_bundle_chk.stdout + real_bundle_chk.stderr)

            real_bootargs_chk = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/checks/check-boot-args-golden.py"),
                    "--require-external",
                    "--external-dir",
                    str(missing_dir),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(real_bootargs_chk.returncode, 0)
            self.assertIn("FAIL missing external BOOT.BIN", real_bootargs_chk.stdout + real_bootargs_chk.stderr)
            self.assertNotIn("SKIP", real_bootargs_chk.stdout + real_bootargs_chk.stderr)

            # In fake repo wired to exit 1 when external files are missing, --preflash fails loudly.
            log2 = Path(tmp) / "calls2.log"
            repo2_base = Path(tmp) / "r2"
            repo2 = make_fake_repo(
                repo2_base,
                log_file=log2,
                fail_map={
                    "checks/check-boot-args-golden.py": 1,
                    "checks/check-preflash-bundles.py": 1,
                },
            )
            fail_run = self._run_cli(repo2, "--preflash")
            self.assertEqual(fail_run.returncode, 1)
            self.assertIn("FAIL    boot-args", fail_run.stdout)
            self.assertIn("FAIL    verify-bundle", fail_run.stdout)
            self.assertNotIn("SKIP    boot-args", fail_run.stdout)
            self.assertNotIn("SKIP    verify-bundle", fail_run.stdout)

    def test_single_bundle_mode_boot_args_and_preflash_bundles(self):
        from unittest.mock import patch

        bag_loader = SourceFileLoader("check_boot_args_golden_mod", str(REPO_ROOT / "tools/checks/check-boot-args-golden.py"))
        bag_spec = spec_from_loader(bag_loader.name, bag_loader)
        assert bag_spec is not None
        bag = module_from_spec(bag_spec)
        bag_loader.exec_module(bag)

        cpb_loader = SourceFileLoader("check_preflash_bundles_mod", str(REPO_ROOT / "tools/checks/check-preflash-bundles.py"))
        cpb_spec = spec_from_loader(cpb_loader.name, cpb_loader)
        assert cpb_spec is not None
        cpb = module_from_spec(cpb_spec)
        cpb_loader.exec_module(cpb)

        with tempfile.TemporaryDirectory() as tmp:
            single_dir = Path(tmp) / "single-bundle"
            (single_dir / "inputs").mkdir(parents=True)
            _, _, _, data = bag.load_golden_baseline()
            bag.build_synthetic_boot_bin(" ".join(data["baseline"]["tokens"]), single_dir / "BOOT.BIN")
            (single_dir / "inputs/muyu-stock-abl.dtb").write_bytes(b"fake-dtb")

            # boot-args single-bundle mode: only BOOT.BIN present -> positive pass
            ok, notes = bag.check_external_boot_args(
                bag.DEFAULT_BASELINE,
                external_dir=single_dir,
                require_external=True,
            )
            self.assertTrue(ok, notes)
            self.assertTrue(any("PASS external BOOT.BIN" in n for n in notes), notes)

            # boot-args with no external_dir/boot_bin: SKIP by default, FAIL with --require-external
            ok_skip, notes_skip = bag.check_external_boot_args(bag.DEFAULT_BASELINE, require_external=False)
            self.assertTrue(ok_skip, notes_skip)
            self.assertTrue(any("SKIP" in n for n in notes_skip), notes_skip)
            ok_fail, notes_fail = bag.check_external_boot_args(bag.DEFAULT_BASELINE, require_external=True)
            self.assertFalse(ok_fail, notes_fail)
            self.assertTrue(any("FAIL" in n for n in notes_fail), notes_fail)

            # check-preflash-bundles single-bundle mode with inputs/muyu-stock-abl.dtb fallback
            class _FakeErr(Exception):
                pass

            def fake_run_path(path_str: str):
                if path_str.endswith("muyu_memory_dynamic.py"):
                    return {
                        "MemoryLayoutError": _FakeErr,
                        "LayoutMismatchError": _FakeErr,
                        "extract_from_fdt": lambda *a, **kw: (None, {"fake": True}, None),
                        "verify_boot_bundle_memory": lambda *a, **kw: {
                            "main_span": "0x100000000..0x27ff00000",
                            "sku_top_reserved": True,
                        },
                    }
                if path_str.endswith("muyu-memory.py"):
                    return {"board_reserved": lambda: []}
                raise AssertionError(f"unexpected run_path: {path_str}")

            with patch.object(cpb.runpy, "run_path", side_effect=fake_run_path):
                ok_cpb, notes_cpb = cpb.check_preflash_bundles(single_dir, require_external=True)
            self.assertTrue(ok_cpb, notes_cpb)
            self.assertTrue(any("mode=single" in n and "PASS external BOOT.BIN" in n for n in notes_cpb), notes_cpb)

            # Missing DTB with --require-external fails loudly
            (single_dir / "inputs/muyu-stock-abl.dtb").unlink()
            ok_nodtb, notes_nodtb = cpb.check_preflash_bundles(single_dir, require_external=True)
            self.assertFalse(ok_nodtb, notes_nodtb)
            self.assertTrue(any("FAIL missing required preflash file(s)" in n for n in notes_nodtb), notes_nodtb)

    def test_manifest_mode_pass_tamper_fail_and_missing_require_external(self):
        import json
        from unittest.mock import patch

        bag_loader = SourceFileLoader("check_boot_args_golden_mod2", str(REPO_ROOT / "tools/checks/check-boot-args-golden.py"))
        bag_spec = spec_from_loader(bag_loader.name, bag_loader)
        assert bag_spec is not None
        bag = module_from_spec(bag_spec)
        bag_loader.exec_module(bag)

        cpb_loader = SourceFileLoader("check_preflash_bundles_mod2", str(REPO_ROOT / "tools/checks/check-preflash-bundles.py"))
        cpb_spec = spec_from_loader(cpb_loader.name, cpb_loader)
        assert cpb_spec is not None
        cpb = module_from_spec(cpb_spec)
        cpb_loader.exec_module(cpb)

        with tempfile.TemporaryDirectory() as tmp:
            bundle_dir = Path(tmp) / "manifest-bundle"
            (bundle_dir / "inputs").mkdir(parents=True)
            _, _, _, data = bag.load_golden_baseline()
            bag.build_synthetic_boot_bin(" ".join(data["baseline"]["tokens"]), bundle_dir / "BOOT.BIN")
            (bundle_dir / "muyu-esp.fd").write_bytes(b"fake-fd")
            (bundle_dir / "boot-esp-persistent.img").write_bytes(b"fake-boot-img")
            (bundle_dir / "esp-c2-test.img").write_bytes(b"fake-esp-img")
            mem_json = bundle_dir / "inputs/muyu-memory.json"
            mem_json.write_text('{"banks": [], "granted": [], "reserved": []}\n', encoding="utf-8")
            stock_dtb = bundle_dir / "inputs/muyu-stock-abl.dtb"
            stock_dtb.write_bytes(b"fake-stock-dtb")

            gen = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/build"),
                    "--write-manifest",
                    "--no-retroactive",
                    "--output",
                    str(bundle_dir),
                    "--memory-map",
                    str(mem_json),
                    "--dtb",
                    str(stock_dtb),
                    "--esp-image",
                    "esp-c2-test.img",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(gen.returncode, 0, gen.stdout + gen.stderr)
            manifest_path = bundle_dir / "bundle-manifest.json"
            self.assertTrue(manifest_path.is_file())
            manifest_data = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertFalse(manifest_data["retroactive"])
            self.assertEqual(
                {item["filename"] for item in manifest_data["artifacts"]},
                {"BOOT.BIN", "muyu-esp.fd", "boot-esp-persistent.img", "esp-c2-test.img"},
            )

            class _FakeErr(Exception):
                pass

            seen_sku_modes: list[str] = []

            def fake_load_json_layout(path, **kw):
                seen_sku_modes.append(kw.get("sku_top_reserve"))
                return {}, {"fake": True}

            def fake_run_path(path_str: str):
                if path_str.endswith("muyu_memory_dynamic.py"):
                    return {
                        "MemoryLayoutError": _FakeErr,
                        "LayoutMismatchError": _FakeErr,
                        "extract_from_fdt": lambda *a, **kw: (_ for _ in ()).throw(
                            AssertionError("manifest mode must not rely on extract_from_fdt")
                        ),
                        "load_json_layout": fake_load_json_layout,
                        "verify_boot_bundle_memory": lambda *a, **kw: {
                            "main_span": "0x27ff00000",
                            "sku_top_reserved": [["0xafff00000", "0xb00000000"]],
                        },
                    }
                if path_str.endswith("muyu-memory.py"):
                    return {"board_reserved": lambda: []}
                raise AssertionError(f"unexpected run_path: {path_str}")

            with patch.object(cpb.runpy, "run_path", side_effect=fake_run_path):
                ok_pass, notes_pass = cpb.check_preflash_bundles(bundle_dir, require_external=True)
            self.assertTrue(ok_pass, notes_pass)
            self.assertEqual(seen_sku_modes, ["auto"])
            self.assertTrue(any("verified via bundle-manifest.json" in n for n in notes_pass), notes_pass)

            # Tamper artifact SHA -> FAIL
            orig_fd = (bundle_dir / "muyu-esp.fd").read_bytes()
            (bundle_dir / "muyu-esp.fd").write_bytes(b"tampered-fd")
            with patch.object(cpb.runpy, "run_path", side_effect=fake_run_path):
                ok_tamper, notes_tamper = cpb.check_preflash_bundles(bundle_dir, require_external=True)
            self.assertFalse(ok_tamper, notes_tamper)
            self.assertTrue(any("SHA-256 mismatch" in n for n in notes_tamper), notes_tamper)
            (bundle_dir / "muyu-esp.fd").write_bytes(orig_fd)

            # Missing listed artifact with --require-external -> FAIL (never SKIP)
            (bundle_dir / "esp-c2-test.img").unlink()
            with patch.object(cpb.runpy, "run_path", side_effect=fake_run_path):
                ok_missing, notes_missing = cpb.check_preflash_bundles(bundle_dir, require_external=True)
            self.assertFalse(ok_missing, notes_missing)
            self.assertTrue(any("FAIL missing required preflash file(s)" in n for n in notes_missing), notes_missing)
            self.assertFalse(any("SKIP" in n for n in notes_missing), notes_missing)

            # Missing critical key in manifest -> FAIL even without missing files
            manifest_data.pop("memory_map")
            manifest_path.write_text(json.dumps(manifest_data), encoding="utf-8")
            ok_bad_manifest, notes_bad_manifest = cpb.check_preflash_bundles(bundle_dir, require_external=True)
            self.assertFalse(ok_bad_manifest, notes_bad_manifest)
            self.assertTrue(any("missing object 'memory_map'" in n for n in notes_bad_manifest), notes_bad_manifest)

    def test_expected_dram_gib_sku_guard_and_manifest_metadata(self):
        import json
        from unittest.mock import patch

        bag_loader = SourceFileLoader("check_boot_args_golden_sku", str(REPO_ROOT / "tools/checks/check-boot-args-golden.py"))
        bag_spec = spec_from_loader(bag_loader.name, bag_loader)
        assert bag_spec is not None
        bag = module_from_spec(bag_spec)
        bag_loader.exec_module(bag)

        cpb_loader = SourceFileLoader("check_preflash_bundles_sku", str(REPO_ROOT / "tools/checks/check-preflash-bundles.py"))
        cpb_spec = spec_from_loader(cpb_loader.name, cpb_loader)
        assert cpb_spec is not None
        cpb = module_from_spec(cpb_spec)
        cpb_loader.exec_module(cpb)

        banks_8g = [[0x80000000, 0x100000000], [0x880000000, 0xA00000000]]
        banks_12g = [[0x80000000, 0x100000000], [0x880000000, 0x980000000], [0x980000000, 0xB00000000]]

        def make_bundle(root: Path, name: str, banks: list[list[int]], extra_args: list[str]) -> tuple[Path, Path]:
            bdir = root / name
            (bdir / "inputs").mkdir(parents=True)
            _, _, _, data = bag.load_golden_baseline()
            bag.build_synthetic_boot_bin(" ".join(data["baseline"]["tokens"]), bdir / "BOOT.BIN")
            (bdir / "muyu-esp.fd").write_bytes(b"fake-fd")
            mem_json = bdir / "inputs/muyu-memory.json"
            mem_json.write_text(json.dumps({"banks": banks, "granted": banks, "reserved": []}) + "\n", encoding="utf-8")
            stock_dtb = bdir / "inputs/muyu-stock-abl.dtb"
            stock_dtb.write_bytes(b"fake-stock-dtb")
            gen = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/build"),
                    "--write-manifest",
                    "--output",
                    str(bdir),
                    "--memory-map",
                    str(mem_json),
                    "--dtb",
                    str(stock_dtb),
                    *extra_args,
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(gen.returncode, 0, gen.stdout + gen.stderr)
            return bdir, bdir / "bundle-manifest.json"

        class _FakeErr(Exception):
            pass

        def make_fake_run_path(dram_size: int):
            def _fake(path_str: str):
                if path_str.endswith("muyu_memory_dynamic.py"):
                    return {
                        "MemoryLayoutError": _FakeErr,
                        "LayoutMismatchError": _FakeErr,
                        "load_json_layout": lambda *a, **kw: ({}, {"dram_size": dram_size}),
                        "verify_boot_bundle_memory": lambda *a, **kw: {
                            "main_span": "0x27ff00000" if dram_size == 12 * (1 << 30) else "0x180000000",
                            "sku_top_reserved": [],
                        },
                    }
                if path_str.endswith("muyu-memory.py"):
                    return {"board_reserved": lambda: []}
                raise AssertionError(f"unexpected run_path: {path_str}")
            return _fake

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. Retroactive 8G manifest defaults to memory_mode="static", dram_gib=8.
            dir_8g_static, man_8g_static = make_bundle(root, "b8-static", banks_8g, [])
            m8s = json.loads(man_8g_static.read_text(encoding="utf-8"))
            self.assertEqual(m8s["memory_mode"], "static")
            self.assertEqual(m8s["dram_size"], 8 * (1 << 30))
            self.assertEqual(m8s["dram_gib"], 8)

            # 2. Fresh 12G manifest defaults to memory_mode="universal-staging", dram_gib=12.
            dir_12g_static, man_12g_static = make_bundle(root, "b12-static", banks_12g, ["--memory-mode", "static"])
            m12s = json.loads(man_12g_static.read_text(encoding="utf-8"))
            self.assertEqual(m12s["memory_mode"], "static")
            self.assertEqual(m12s["dram_gib"], 12)

            # 3. Universal-staging manifest built from 8G JSON passes --expected-dram-gib 12.
            dir_univ, man_univ = make_bundle(root, "b8-univ", banks_8g, ["--no-retroactive"])
            mu = json.loads(man_univ.read_text(encoding="utf-8"))
            self.assertEqual(mu["memory_mode"], "universal-staging")
            self.assertEqual(mu["dram_gib"], 8)

            with patch.object(cpb.runpy, "run_path", side_effect=make_fake_run_path(8 * (1 << 30))):
                ok_rej, notes_rej = cpb.check_preflash_bundles(
                    dir_8g_static, require_external=True, expected_dram_gib=12
                )
                self.assertFalse(ok_rej, notes_rej)
                self.assertTrue(any("dram_gib mismatch" in n for n in notes_rej), notes_rej)

                # Without --expected-dram-gib, 8G static still passes.
                ok_compat, notes_compat = cpb.check_preflash_bundles(dir_8g_static, require_external=True)
                self.assertTrue(ok_compat, notes_compat)

                # Universal staging passes --expected-dram-gib 12 even with 8G dram_gib.
                ok_univ, notes_univ = cpb.check_preflash_bundles(
                    dir_univ, require_external=True, expected_dram_gib=12
                )
                self.assertTrue(ok_univ, notes_univ)
                self.assertTrue(any("memory_mode=universal-staging" in n for n in notes_univ), notes_univ)

                # Legacy manifest lacking memory_mode & dram_gib/dram_size:
                m_legacy = dict(m8s)
                for k in ("memory_mode", "dram_gib", "dram_size"):
                    m_legacy.pop(k, None)
                man_8g_static.write_text(json.dumps(m_legacy), encoding="utf-8")
                ok_leg_no_flag, notes_leg_no_flag = cpb.check_preflash_bundles(dir_8g_static, require_external=True)
                self.assertTrue(ok_leg_no_flag, notes_leg_no_flag)
                ok_leg_flag, notes_leg_flag = cpb.check_preflash_bundles(
                    dir_8g_static, require_external=True, expected_dram_gib=12
                )
                self.assertFalse(ok_leg_flag, notes_leg_flag)
                self.assertTrue(any("legacy manifest memory_map DRAM mismatch" in n for n in notes_leg_flag), notes_leg_flag)

            with patch.object(cpb.runpy, "run_path", side_effect=make_fake_run_path(12 * (1 << 30))):
                ok_12, notes_12 = cpb.check_preflash_bundles(
                    dir_12g_static, require_external=True, expected_dram_gib=12
                )
                self.assertTrue(ok_12, notes_12)
                self.assertTrue(any("dram_gib=12" in n for n in notes_12), notes_12)

            # 4. tools/build warns loudly when --memory-map is omitted on dry-run.
            fake_inputs = root / "inputs-default"
            fake_inputs.mkdir()
            (fake_inputs / "muyu-memory.json").write_text(
                json.dumps({"banks": banks_8g, "granted": banks_8g, "reserved": []}) + "\n", encoding="utf-8"
            )
            dry = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/build"),
                    "boot",
                    "--dry-run",
                    "--output",
                    str(root / "dry-out"),
                    "--inputs",
                    str(fake_inputs),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
            self.assertIn("WARNING: --memory-map not supplied", dry.stderr)
            self.assertIn("8 GiB", dry.stderr)
            self.assertIn("dram-gib=8", dry.stdout)
            self.assertIn("memory-mode=universal-staging", dry.stdout)

    def test_kext_compile_mapping_and_cli_passthrough(self):
        ckc_loader = SourceFileLoader("check_kext_compile_mod", str(REPO_ROOT / "tools/checks/check-kext-compile.py"))
        ckc_spec = spec_from_loader(ckc_loader.name, ckc_loader)
        assert ckc_spec is not None
        ckc = module_from_spec(ckc_spec)
        sys.modules[ckc_loader.name] = ckc
        ckc_loader.exec_module(ckc)

        # Single .cpp maps to that file only; host test and docs are ignored.
        m_cpp = ckc.map_paths_to_kexts([
            "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoPublish.cpp",
            "drivers/soc/gpu/macos/tests/muyu_mailbox_backoff_host.cpp",
            "docs/BUILDING.md",
            "tools/pr-check",
        ])
        self.assertEqual(m_cpp, {"MuyuGpu": {"drivers/soc/gpu/drivers/Adreno740/NativeAdrenoPublish.cpp"}})

        # Header change escalates to full kext compile (None).
        self.assertEqual(
            ckc.map_paths_to_kexts(["drivers/soc/gpu/drivers/Adreno740/NativeAdrenoMailbox.h"]),
            {"MuyuGpu": None},
        )
        self.assertEqual(
            ckc.map_paths_to_kexts(["drivers/soc/display/PianoDpu/DpuFlip.h"]),
            {"PianoDpu": None},
        )

        # Longest prefix beats broader parent prefix.
        self.assertEqual(
            ckc.map_paths_to_kexts(["drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp"]),
            {"PianoWifiEthernet": {"drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp"}},
        )
        self.assertEqual(
            ckc.map_paths_to_kexts(["drivers/soc/wifi/PianoWifi/PianoWifi.cpp"]),
            {"PianoWifi": {"drivers/soc/wifi/PianoWifi/PianoWifi.cpp"}},
        )

        # Shared source triggers all consumer kexts.
        shared = ckc.map_paths_to_kexts(["drivers/soc/adsp/FatVolume.c"])
        self.assertEqual(set(shared), {"MuyuAdspCore", "MuyuCdsp", "PianoVideo", "PianoWifi", "Sm8750Bluetooth"})
        self.assertTrue(all(v is None for v in shared.values()))

        # Non-driver paths return empty mapping.
        self.assertEqual(ckc.map_paths_to_kexts(["README.md", "tools/check-pins.py"]), {})

        # CLI name parsing deduplicates and rejects unknown kexts.
        self.assertEqual(ckc.parse_kext_names(["MuyuGpu,PianoDpu", "MuyuGpu"]), ["MuyuGpu", "PianoDpu"])
        with self.assertRaises(ValueError):
            ckc.parse_kext_names(["NoSuchKext"])

        # pr-check --kext-compile plan, passthrough, mutual exclusion, and real SKIP path.
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "calls.log"
            repo = make_fake_repo(Path(tmp), log_file=log)

            plan = self._run_cli(repo, "--kext-compile", "--list", "--kext-base", "HEAD~1", "--kext-name", "MuyuGpu")
            self.assertEqual(plan.returncode, 0, plan.stderr)
            self.assertIn("pr-check plan (kext-compile mode, read-only):", plan.stdout)
            self.assertIn("[RUN ] kext-compile", plan.stdout)
            self.assertIn("--kext-base HEAD~1", plan.stdout)
            self.assertIn("--kext-name MuyuGpu", plan.stdout)
            self.assertFalse(log.exists())

            ext_build = Path(tmp) / "fake-build"
            proc = self._run_cli(
                repo, "--kext-compile",
                "--kext-ref", "HEAD",
                "--kext-name", "MuyuGpu",
                "--kext-build-dir", str(ext_build),
                "--kext-full-sources",
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS    kext-compile", proc.stdout)
            self.assertIn("Summary: 1 passed, 0 failed, 0 skipped", proc.stdout)
            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(calls), 1)
            self.assertIn("checks/check-kext-compile.py --repo", calls[0])
            self.assertIn("--kext-ref HEAD", calls[0])
            self.assertIn("--kext-name MuyuGpu", calls[0])
            self.assertIn(f"--build-dir {ext_build}", calls[0])
            self.assertIn("--full-sources", calls[0])

            # --diff acts as fallback base for --kext-compile.
            log.unlink()
            diff_proc = self._run_cli(repo, "--kext-compile", "--diff", "HEAD")
            self.assertEqual(diff_proc.returncode, 0, diff_proc.stdout + diff_proc.stderr)
            calls = log.read_text(encoding="utf-8").splitlines()
            self.assertIn("--kext-base HEAD", calls[0])

            # Mutual exclusion with other modes.
            for bad in (("--kext-compile", "--quick"), ("--kext-compile", "--full"), ("--kext-compile", "--preflash")):
                res = self._run_cli(repo, *bad)
                self.assertEqual(res.returncode, 2, f"expected usage error for {bad}")

            # Real script exits 0 with SKIP when repo has no driver source changes.
            skip_proc = subprocess.run(
                [sys.executable, "-B", str(REPO_ROOT / "tools/checks/check-kext-compile.py"), "--repo", str(repo)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(skip_proc.returncode, 0, skip_proc.stdout + skip_proc.stderr)
            self.assertIn("SKIP kext-compile: 0 kexts affected", skip_proc.stdout)


if __name__ == "__main__":
    unittest.main()
