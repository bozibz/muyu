#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for W4: muyu-lab, record-build-provenance.py, verdict.py, and iterate.sh."""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
MUYU_LAB = REPO_ROOT / "tools" / "lab" / "macos-lab" / "muyu-lab"
INSTALL_SH = REPO_ROOT / "tools" / "lab" / "macos-lab" / "install.sh"
ITERATE_SH = REPO_ROOT / "tools" / "iterate.sh"
VERDICT_PY = REPO_ROOT / "tools" / "lab" / "macos-lab" / "verdict.py"
DELTA_PY = REPO_ROOT / "tools" / "lab" / "macos-lab" / "delta.py"
PROV_PY = REPO_ROOT / "tools" / "record-build-provenance.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


VERDICT = _load_module("muyu_lab_verdict", VERDICT_PY)
DELTA = _load_module("muyu_lab_delta", DELTA_PY)
PROV = _load_module("muyu_record_build_provenance", PROV_PY)


class MuyuLabDeployTests(unittest.TestCase):
    def test_deploy_dry_run_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "BOOT.BIN"
            src.write_bytes(b"new-boot-payload-12345")
            expect_sha = hashlib.sha256(src.read_bytes()).hexdigest()
            esp = root / "esp"
            (esp / "EFI" / "DARWIN").mkdir(parents=True)
            (esp / "EFI" / "DARWIN" / "BOOT.BIN").write_bytes(b"old-boot")

            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--boot-bin", str(src),
                    "--expect-sha256", expect_sha,
                    "--esp-mount", str(esp),
                    "--dry-run",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertTrue(data["dry_run"])
            self.assertEqual(data["boot_bin"]["src_sha256"], expect_sha)
            # Dry-run must leave original BOOT.BIN untouched.
            self.assertEqual((esp / "EFI" / "DARWIN" / "BOOT.BIN").read_bytes(), b"old-boot")
            self.assertFalse((esp / "EFI" / "DARWIN" / "BOOT.PREV.BIN").exists())

    def test_deploy_atomic_replace_and_config_plist(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_bytes = b"previous-boot-bin-contents"
            new_bytes = b"new-boot-bin-contents-verified"
            new_sha = hashlib.sha256(new_bytes).hexdigest()
            old_sha = hashlib.sha256(old_bytes).hexdigest()

            src = root / "BOOT.BIN"
            src.write_bytes(new_bytes)
            cfg = root / "config.plist"
            cfg.write_text(
                '<?xml version="1.0" encoding="UTF-8"?>\n'
                '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
                '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
                '<plist version="1.0"><dict><key>test</key><true/></dict></plist>\n',
                encoding="utf-8",
            )
            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(old_bytes)

            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--legacy-swap",
                    "--boot-bin", str(src),
                    "--expect-sha256", new_sha,
                    "--config-plist", str(cfg),
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertEqual(data["mode"], "legacy-swap")
            self.assertTrue(data["boot_bin"]["verified"])
            self.assertEqual(data["boot_bin"]["readback_sha256"], new_sha)
            self.assertEqual(data["boot_bin"]["prev_sha256"], old_sha)
            self.assertTrue(data["config_plist"]["verified"])
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), new_bytes)
            self.assertEqual((darwin / "BOOT.PREV.BIN").read_bytes(), old_bytes)
            self.assertFalse((darwin / "BOOT.BIN.new").exists())
            self.assertTrue((darwin / "config.plist").is_file())

    def test_deploy_trial_boot_default_and_arm_hook(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_primary = b"known-good-boot-bin"
            next_bytes = b"candidate-trial-boot-next-bin"
            next_sha = hashlib.sha256(next_bytes).hexdigest()

            src = root / "BOOT.BIN"
            src.write_bytes(next_bytes)
            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(old_primary)

            arm_log = root / "arm.log"
            arm_script = root / "arm.sh"
            arm_script.write_text(
                "#!/bin/sh\n"
                f'printf "%s %s %s\\n" "$1" "$2" "$3" > "{arm_log}"\n',
                encoding="utf-8",
            )
            arm_script.chmod(0o755)

            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--boot-bin", str(src),
                    "--expect-sha256", next_sha,
                    "--esp-mount", str(esp),
                    "--trial-arm-cmd", str(arm_script),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertEqual(data["mode"], "trial")
            self.assertTrue(data["boot_bin"]["verified"])
            self.assertEqual(data["trial_boot"]["mode"], "trial")
            self.assertTrue(data["trial_boot"]["armed"])
            self.assertEqual(data["trial_boot"]["sha256_prefix"], next_sha[:16])
            self.assertEqual(data["trial_boot"]["bundle_bytes"], len(next_bytes))
            # Primary BOOT.BIN must remain untouched; candidate written to BOOT.NEXT.BIN.
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), old_primary)
            self.assertEqual((darwin / "BOOT.NEXT.BIN").read_bytes(), next_bytes)
            self.assertFalse((darwin / "BOOT.NEXT.BIN.new").exists())
            recorded = arm_log.read_text(encoding="utf-8").strip().split()
            self.assertEqual(recorded, [next_sha, str(len(next_bytes)), str(esp)])

    def test_deploy_trial_boot_arm_failure_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "BOOT.BIN"
            src.write_bytes(b"trial-payload")
            esp = root / "esp"
            (esp / "EFI" / "DARWIN").mkdir(parents=True)
            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--boot-bin", str(src),
                    "--esp-mount", str(esp),
                    "--trial-arm-cmd", "false",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            data = json.loads(proc.stdout)
            self.assertFalse(data["ok"])
            self.assertFalse(data["trial_boot"]["armed"])

    def test_deploy_matches_native_esp_media_and_rejects_ambiguous(self) -> None:
        import plistlib
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "BOOT.BIN"
            src.write_bytes(b"esp-media-payload")

            # 1. Exact MediaName "Native ESP Media" with whole-disk FAT32.
            list_ok = root / "list_ok.plist"
            list_ok.write_bytes(plistlib.dumps({
                "AllDisksAndPartitions": [{
                    "DeviceIdentifier": "disk4",
                    "MediaName": "Native ESP Media",
                    "Content": "DOS_FAT_32",
                    "Partitions": [],
                }],
            }))
            info_ok = root / "info_ok.plist"
            info_ok.write_bytes(plistlib.dumps({
                "DeviceIdentifier": "disk4",
                "MediaName": "Native ESP Media",
                "Content": "DOS_FAT_32",
                "FilesystemType": "msdos",
                "FilesystemName": "MS-DOS (FAT32)",
            }))
            mounted_target = root / "mounted-esp"
            mock_diskutil = root / "diskutil-mock"
            mock_diskutil.write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "list" ] && [ "$2" = "-plist" ]; then cat "' + str(list_ok) + '"; exit 0; fi\n'
                'if [ "$1" = "info" ] && [ "$2" = "-plist" ] && [ "$3" = "/dev/disk4" ]; then cat "' + str(info_ok) + '"; exit 0; fi\n'
                'if [ "$1" = "mount" ] && [ "$2" = "-mountPoint" ]; then mkdir -p "$3/EFI/DARWIN"; printf "%s" "$4" > "' + str(mounted_target) + '"; exit 0; fi\n'
                'if [ "$1" = "unmount" ]; then exit 0; fi\n'
                "exit 1\n",
                encoding="utf-8",
            )
            mock_diskutil.chmod(0o755)
            env = os.environ.copy()
            env["MUYU_LAB_DISKUTIL_BIN"] = str(mock_diskutil)
            p_ok = subprocess.run(
                [str(MUYU_LAB), "deploy", "--boot-bin", str(src)],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stderr + p_ok.stdout)
            d_ok = json.loads(p_ok.stdout)
            self.assertTrue(d_ok["ok"])
            self.assertEqual(d_ok["esp"]["device"], "/dev/disk4")
            self.assertEqual(d_ok["esp"]["media"], "Native ESP Media")
            self.assertEqual(mounted_target.read_text(encoding="utf-8"), "/dev/disk4")

            # 2. Ambiguous duplicate "Native ESP Media" must fail closed.
            list_dup = root / "list_dup.plist"
            list_dup.write_bytes(plistlib.dumps({
                "AllDisksAndPartitions": [
                    {"DeviceIdentifier": "disk4", "MediaName": "Native ESP Media", "Partitions": []},
                    {"DeviceIdentifier": "disk5", "MediaName": "Native ESP Media", "Partitions": []},
                ],
            }))
            mock_diskutil.write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "list" ] && [ "$2" = "-plist" ]; then cat "' + str(list_dup) + '"; exit 0; fi\n'
                "exit 1\n",
                encoding="utf-8",
            )
            p_dup = subprocess.run(
                [str(MUYU_LAB), "deploy", "--boot-bin", str(src)],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(p_dup.returncode, 0)
            self.assertFalse(json.loads(p_dup.stdout)["ok"])

    def test_deploy_rejects_sha_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "BOOT.BIN"
            src.write_bytes(b"payload")
            esp = root / "esp"
            esp.mkdir()
            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--boot-bin", str(src),
                    "--expect-sha256", "0" * 64,
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            data = json.loads(proc.stdout)
            self.assertFalse(data["ok"])
            self.assertFalse(data["boot_bin"]["ok"])

    def test_deploy_early_return_no_unbound_variable(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "BOOT.BIN"
            src.write_bytes(b"payload")
            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--boot-bin", str(src),
                    "--esp-label", "NONEXISTENT_ESP_XYZ_999",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertNotIn("unbound variable", proc.stderr)
            data = json.loads(proc.stdout)
            self.assertFalse(data["ok"])
            self.assertEqual(data["command"], "deploy")

    def test_deploy_rejects_non_esp_and_substring_label(self) -> None:
        import plistlib
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "BOOT.BIN"
            src.write_bytes(b"payload")
            list_plist = root / "list.plist"
            list_plist.write_bytes(plistlib.dumps({
                "AllDisksAndPartitions": [{
                    "DeviceIdentifier": "disk9",
                    "Partitions": [{
                        "DeviceIdentifier": "disk9s1",
                        "VolumeName": "NOT_MACOS_ESP_DATA",
                        "Content": "Apple_APFS",
                    }],
                }],
            }))
            info_apfs = root / "info.plist"
            info_apfs.write_bytes(plistlib.dumps({
                "DeviceIdentifier": "disk9s1",
                "Content": "Apple_APFS",
                "FilesystemType": "apfs",
                "FilesystemName": "APFS",
            }))
            mock_diskutil = root / "diskutil-mock"
            mock_diskutil.write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "list" ] && [ "$2" = "-plist" ]; then cat "' + str(list_plist) + '"; exit 0; fi\n'
                'if [ "$1" = "info" ] && [ "$2" = "-plist" ]; then cat "' + str(info_apfs) + '"; exit 0; fi\n'
                "exit 1\n",
                encoding="utf-8",
            )
            mock_diskutil.chmod(0o755)
            env = os.environ.copy()
            env["MUYU_LAB_DISKUTIL_BIN"] = str(mock_diskutil)

            # Substring label "MACOS_ESP" must NOT match "NOT_MACOS_ESP_DATA".
            p_lbl = subprocess.run(
                [str(MUYU_LAB), "deploy", "--boot-bin", str(src), "--esp-label", "MACOS_ESP"],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(p_lbl.returncode, 0)
            self.assertNotIn("unbound variable", p_lbl.stderr)
            self.assertFalse(json.loads(p_lbl.stdout)["ok"])

            # Explicit --esp-dev pointing to an APFS partition must be rejected.
            p_dev = subprocess.run(
                [str(MUYU_LAB), "deploy", "--boot-bin", str(src), "--esp-dev", "/dev/disk9s1"],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(p_dev.returncode, 0)
            self.assertNotIn("unbound variable", p_dev.stderr)
            d_dev = json.loads(p_dev.stdout)
            self.assertFalse(d_dev["ok"])
            self.assertIn("EFI/FAT/MS-DOS", d_dev["error"])

    def test_soak_bogus_workload_no_unbound_variable(self) -> None:
        proc = subprocess.run(
            [str(MUYU_LAB), "soak", "--workload", "bogus"],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 2)
        self.assertNotIn("unbound variable", proc.stderr)
        data = json.loads(proc.stdout)
        self.assertFalse(data["ok"])
        self.assertIn("unknown workload", data["error"])


class MuyuLabTelemetryTests(unittest.TestCase):
    def _mock_env(self, soc_deci: int = 485) -> dict[str, str]:
        env = os.environ.copy()
        env["MUYU_LAB_THERMAL_CMD"] = (
            f"echo 'ms=1234 sample_ms=1000 valid=1 soc={soc_deci} cpu=470 gpu=460 "
            "video=430 ddr=410 camera=-2049 modem=-2049 aoss=400 battery=350 pmic=380 "
            "unit=deciC stage=0 band=0 gpuCap=100 critical=0 shutdown=0 fallback=0 "
            "profile=balanced ac=1 percent=82 load_mW=3200 battery_mW=1500 "
            "busy_valid=1 busy_pct=12/34/5 live_MHz=1200/1800/2400 "
            "request_MHz=1200/1800/2400 clamp_episodes=0/0/0 low_live=0/0/0 gov=1'"
        )
        env["MUYU_LAB_POWER_CMD"] = (
            "printf '\"CurrentCapacity\" = 82\\n\"MaxCapacity\" = 100\\n"
            "\"Voltage\" = 4150\\n\"Amperage\" = 750\\n"
            "\"ExternalConnected\" = Yes\\n\"IsCharging\" = Yes\\n'"
        )
        env["MUYU_LAB_CHOSEN_CMD"] = "echo 'cp1-v1'"
        env["MUYU_LAB_PS_CMD"] = "echo '142 01:23:45 12.5 98304'"
        env["MUYU_LAB_WIFI_CMD"] = "echo 'active'"
        return env

    def test_health_json(self) -> None:
        proc = subprocess.run(
            [str(MUYU_LAB), "health"],
            env=self._mock_env(485), capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        data = json.loads(proc.stdout)
        self.assertTrue(data["ok"])
        self.assertEqual(data["command"], "health")
        self.assertEqual(data["thermal"]["soc_c"], 48.5)
        self.assertEqual(data["power"]["load_mW"], 3200)
        self.assertEqual(data["power"]["voltage_mV"], 4150)
        self.assertEqual(data["power"]["amperage_mA"], 750)
        self.assertEqual(data["muyucore_applied"], "cp1-v1")
        self.assertEqual(data["windowserver"]["pid"], 142)
        self.assertIn("ncm", data)
        self.assertEqual(data["ncm"]["mac"], "025049414e02")

    def test_power_sampling_json(self) -> None:
        proc = subprocess.run(
            [str(MUYU_LAB), "power", "--samples", "3", "--interval", "0"],
            env=self._mock_env(512), capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        data = json.loads(proc.stdout)
        self.assertTrue(data["ok"])
        self.assertEqual(data["sample_count"], 3)
        self.assertEqual(len(data["samples"]), 3)
        self.assertEqual(data["summary"]["avg_load_mW"], 3200.0)
        self.assertEqual(data["summary"]["peak_soc_c"], 51.2)

    def test_soak_aborts_at_80c(self) -> None:
        proc = subprocess.run(
            [str(MUYU_LAB), "soak", "--duration", "60", "--interval", "0", "--max-soc-c", "80", "--max-iterations", "5"],
            env=self._mock_env(805), capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(proc.returncode, 0)
        data = json.loads(proc.stdout)
        self.assertFalse(data["ok"])
        self.assertTrue(data["aborted"])
        self.assertIn("thermal_limit_exceeded", data["abort_reason"])
        self.assertEqual(data["iterations"], 1)
        self.assertEqual(data["peak_soc_c"], 80.5)

    def test_soak_passes_below_threshold(self) -> None:
        proc = subprocess.run(
            [str(MUYU_LAB), "soak", "--duration", "10", "--interval", "0", "--max-soc-c", "80", "--max-iterations", "2"],
            env=self._mock_env(550), capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        data = json.loads(proc.stdout)
        self.assertTrue(data["ok"])
        self.assertFalse(data["aborted"])
        self.assertEqual(data["iterations"], 2)

    def test_ui_smoke_json_with_stub_ocr(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            img = root / "screen.png"
            img.write_bytes(b"\x89PNG\r\n\x1a\nfake")
            stub = root / "ocr-stub.sh"
            stub.write_text(
                "#!/bin/sh\n"
                'cat <<\'JSON\'\n'
                '[{"name":"screen.png","width":2880,"height":1800,"ok":true,"lines":["Finder File Edit","Safari Dock 12:30"],'
                '"items":[{"text":"Finder File Edit","top":0.01,"left":0.02,"height":0.02,"width":0.2},'
                '{"text":"Safari Dock","top":0.92,"left":0.4,"height":0.05,"width":0.2}]}]\n'
                "JSON\n",
                encoding="utf-8",
            )
            stub.chmod(0o755)
            env = os.environ.copy()
            env["MUYU_LAB_OCR_BIN"] = str(stub)
            proc = subprocess.run(
                [str(MUYU_LAB), "ui-smoke", "--image", str(img)],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertTrue(data["checks"]["image_valid"])
            self.assertTrue(data["checks"]["menu_bar"])
            self.assertTrue(data["checks"]["dock"])
            self.assertTrue(data["checks"]["desktop"])

    def test_install_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            proc = subprocess.run(
                [
                    str(INSTALL_SH),
                    "--prefix", str(root / "libexec"),
                    "--plist-dir", str(root / "daemons"),
                    "--state-dir", str(root / "state"),
                    "--log-dir", str(root / "log"),
                    "--dry-run",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertIn("dry-run", proc.stdout)
            self.assertFalse((root / "libexec").exists())

    def test_install_uninstall_refuses_unsafe_prefix(self) -> None:
        for bad in ("/", "", "/usr/local"):
            proc = subprocess.run(
                [str(INSTALL_SH), "--uninstall", "--prefix", bad, "--dry-run"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 2, f"expected refusal for {bad!r}")
            self.assertIn("unsafe", proc.stderr)


class ProvenanceTests(unittest.TestCase):
    def test_provenance_generation_and_redaction(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out_dir = root / "out"
            out_dir.mkdir()
            (out_dir / "BOOT.BIN").write_bytes(b"boot-bin-data")
            (out_dir / "bundle-manifest.json").write_text(
                json.dumps({"schema_version": 1, "git_head": "abc123"}),
                encoding="utf-8",
            )
            (out_dir / "air-cache.provenance.json").write_text(
                json.dumps({"compiler_rev": "-nospill2", "entries": 42}),
                encoding="utf-8",
            )
            local_toml = root / "local.toml"
            local_toml.write_text(
                '[build]\nunique_chip_id = "0xDEADBEEFCAFE"\nboard = "muyu"\n',
                encoding="utf-8",
            )
            prov_out = root / "prov.json"
            proc = subprocess.run(
                [
                    sys.executable, str(PROV_PY), "unit-test",
                    "--output", str(out_dir),
                    "--local-config", str(local_toml),
                    "--out-file", str(prov_out),
                    "--no-toolchain",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            raw = prov_out.read_text(encoding="utf-8")
            self.assertNotIn("0xDEADBEEFCAFE", raw)
            data = json.loads(raw)
            self.assertEqual(data["label"], "unit-test")
            self.assertEqual(data["local_settings"]["values"]["build"]["unique_chip_id"], {"present": True})
            self.assertEqual(data["bundle_manifest"]["git_head"], "abc123")
            self.assertEqual(data["air_cache_provenance"]["compiler_rev"], "-nospill2")
            self.assertEqual(
                data["outputs"]["BOOT.BIN"]["sha256"],
                hashlib.sha256(b"boot-bin-data").hexdigest(),
            )

    def test_write_record_refuses_leaked_secret(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            target = Path(td) / "leaked.json"
            with self.assertRaises(ValueError):
                PROV.write_record({"note": "oops 0xCAFEBABE"}, [target], ["0xCAFEBABE"])
            self.assertFalse(target.exists())

    def test_repo_state_handles_git_rename_porcelain_z(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=repo, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
            (repo / "old.txt").write_text("hello\n", encoding="utf-8")
            subprocess.run(["git", "add", "old.txt"], cwd=repo, check=True)
            subprocess.run(["git", "commit", "-qm", "init"], cwd=repo, check=True)
            subprocess.run(["git", "mv", "old.txt", "new.txt"], cwd=repo, check=True)
            state = PROV.repo_state(repo, submodules=False)
            self.assertEqual(len(state["uncommitted"]), 1)
            entry = state["uncommitted"][0]
            self.assertEqual(entry["status"], "R")
            self.assertEqual(entry["path"], "new.txt")
            self.assertEqual(entry["orig_path"], "old.txt")


class IterateVerdictTests(unittest.TestCase):
    def test_boot_mode_resolution(self) -> None:
        self.assertEqual(VERDICT.resolve_boot_mode("fastboot", cp1_ready=True), "fastboot")
        self.assertEqual(VERDICT.resolve_boot_mode("normal", cp1_ready=False), "normal")
        self.assertEqual(VERDICT.resolve_boot_mode("auto"), "fastboot")
        self.assertEqual(VERDICT.resolve_boot_mode("auto", cp1_ready=True), "normal")
        self.assertEqual(VERDICT.resolve_boot_mode("auto", esp_deployed=True, muyucore_applied="cp1"), "normal")
        self.assertEqual(VERDICT.resolve_boot_mode("auto", esp_deployed=True, muyucore_applied=None), "fastboot")

    def test_verdict_pass_and_fail_cases(self) -> None:
        ok_steps = {
            "build": {"status": "pass", "elapsed_ms": 12000, "detail": "ok"},
            "deploy": {"status": "pass", "elapsed_ms": 3000, "detail": "ok"},
            "health": {"status": "pass", "elapsed_ms": 1500, "detail": "ok"},
            "bench": {"status": "pass", "elapsed_ms": 40000, "detail": "ok"},
        }
        health = {"ok": True, "windowserver": {"pid": 123}, "thermal": {"soc_c": 45.0}}
        bench = {"ok": True, "results": [{"avg_fps": 119.5, "long_frame_pct": 0.4, "dpu_work_p50_us": 920.0, "peak_soc_c": 52.0}]}

        res_ok = VERDICT.evaluate_verdict(ok_steps, health=health, bench=bench)
        self.assertEqual(res_ok["verdict"], "PASS")
        self.assertTrue(res_ok["ok"])
        self.assertEqual(res_ok["total_elapsed_ms"], 56500)

        low_fps_bench = {"ok": True, "results": [{"avg_fps": 30.0, "long_frame_pct": 25.0, "peak_soc_c": 81.0}]}
        res_fail = VERDICT.evaluate_verdict(ok_steps, health=health, bench=low_fps_bench, min_fps=55.0, max_long_pct=15.0, max_soc_c=80.0)
        self.assertEqual(res_fail["verdict"], "FAIL")
        self.assertFalse(res_fail["ok"])
        self.assertEqual(len(res_fail["reasons"]), 3)

    def test_iterate_dry_run_fastboot_and_normal(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            report_fb = root / "fb.json"
            p1 = subprocess.run(
                [str(ITERATE_SH), "--dry-run", "--output", str(root), "--tag", "dry-fb", "--json-out", str(report_fb)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p1.returncode, 0, p1.stderr + p1.stdout)
            d1 = json.loads(report_fb.read_text(encoding="utf-8"))
            self.assertEqual(d1["verdict"], "PASS")
            self.assertEqual(d1["steps"]["loader"]["status"], "pass")

            report_norm = root / "norm.json"
            p2 = subprocess.run(
                [
                    str(ITERATE_SH), "--dry-run", "--cp1-ready",
                    "--output", str(root), "--tag", "dry-norm", "--json-out", str(report_norm),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr + p2.stdout)
            d2 = json.loads(report_norm.read_text(encoding="utf-8"))
            self.assertEqual(d2["verdict"], "PASS")
            self.assertEqual(d2["steps"]["loader"]["status"], "skip")
            self.assertIn("normal reboot", d2["steps"]["loader"]["detail"])


class UsbNcmLabTests(unittest.TestCase):
    def test_select_host_prefers_ncm_then_falls_back_to_wifi(self) -> None:
        import socket

        # 1. Reachable TCP listener -> selects NCM endpoint.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as srv:
            srv.bind(("127.0.0.1", 0))
            srv.listen(1)
            port = srv.getsockname()[1]

            p_ncm = subprocess.run(
                [
                    str(MUYU_LAB), "select-host",
                    "--ncm-host", "127.0.0.1",
                    "--wifi-host", "192.0.2.43",
                    "--port", str(port),
                    "--timeout", "1.0",
                    "--json",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_ncm.returncode, 0, p_ncm.stderr + p_ncm.stdout)
            d_ncm = json.loads(p_ncm.stdout)
            self.assertTrue(d_ncm["ok"])
            self.assertEqual(d_ncm["host"], "127.0.0.1")
            self.assertEqual(d_ncm["kind"], "ncm")
            self.assertTrue(d_ncm["ncm_reachable"])

            # Explicit --host always wins without probing.
            p_exp = subprocess.run(
                [
                    str(MUYU_LAB), "select-host",
                    "--host", "192.0.2.99",
                    "--ncm-host", "127.0.0.1",
                    "--wifi-host", "192.0.2.43",
                    "--port", str(port),
                    "--json",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_exp.returncode, 0, p_exp.stderr + p_exp.stdout)
            d_exp = json.loads(p_exp.stdout)
            self.assertEqual(d_exp["host"], "192.0.2.99")
            self.assertEqual(d_exp["kind"], "explicit")

        # 2. Closed port -> falls back cleanly to Wi-Fi host.
        p_wifi = subprocess.run(
            [
                str(MUYU_LAB), "select-host",
                "--ncm-host", "127.0.0.1",
                "--wifi-host", "192.0.2.43",
                "--port", str(port),
                "--timeout", "0.5",
                "--json",
            ],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(p_wifi.returncode, 0, p_wifi.stderr + p_wifi.stdout)
        d_wifi = json.loads(p_wifi.stdout)
        self.assertEqual(d_wifi["host"], "192.0.2.43")
        self.assertEqual(d_wifi["kind"], "wifi")
        self.assertFalse(d_wifi["ncm_reachable"])

    def test_iterate_endpoint_selection_ncm_wifi_and_explicit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env_ncm = os.environ.copy()
            env_ncm["MUYU_LAB_PROBE_CMD"] = "true"
            env_ncm["MUYU_NCM_HOST"] = "169.254.77.2"
            env_ncm["MUYU_HOST"] = "192.0.2.43"
            p1 = subprocess.run(
                [str(ITERATE_SH), "--dry-run", "--output", str(root), "--tag", "ep-ncm", "--json-out", str(root / "1.json")],
                env=env_ncm, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p1.returncode, 0, p1.stderr + p1.stdout)
            self.assertIn("endpoint=169.254.77.2 (kind=ncm", p1.stderr)

            env_wifi = os.environ.copy()
            env_wifi["MUYU_LAB_PROBE_CMD"] = "false"
            env_wifi["MUYU_NCM_HOST"] = "169.254.77.2"
            env_wifi["MUYU_HOST"] = "192.0.2.43"
            p2 = subprocess.run(
                [str(ITERATE_SH), "--dry-run", "--output", str(root), "--tag", "ep-wifi", "--json-out", str(root / "2.json")],
                env=env_wifi, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr + p2.stdout)
            self.assertIn("endpoint=192.0.2.43 (kind=wifi", p2.stderr)

            p3 = subprocess.run(
                [
                    str(ITERATE_SH), "--dry-run", "--host", "192.0.2.7",
                    "--output", str(root), "--tag", "ep-exp", "--json-out", str(root / "3.json"),
                ],
                env=env_ncm, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p3.returncode, 0, p3.stderr + p3.stdout)
            self.assertIn("endpoint=192.0.2.7 (kind=explicit", p3.stderr)

    def test_setup_ncm_host_and_tablet_dry_run_detection(self) -> None:
        setup_host = REPO_ROOT / "tools" / "lab" / "macos-lab" / "setup-ncm-host.sh"
        setup_tablet = REPO_ROOT / "tools" / "lab" / "macos-lab" / "setup-ncm-tablet.sh"

        other_mac = ":".join(("aa", "bb", "cc", "dd", "ee", "ff"))
        host_mac_short = ":".join(("2", "50", "49", "41", "4e", "3"))
        dev_mac = ":".join(("02", "50", "49", "41", "4e", "02"))

        env_host = os.environ.copy()
        env_host["MUYU_NCM_IFCONFIG_CMD"] = (
            f"printf 'en0: flags=8863<UP>\\n\\tether {other_mac}\\n"
            f"en7: flags=8863<UP>\\n\\tether {host_mac_short}\\n'"
        )
        ph = subprocess.run(
            [str(setup_host), "--dry-run", "--json"],
            env=env_host, capture_output=True, text=True, check=False,
        )
        self.assertEqual(ph.returncode, 0, ph.stderr + ph.stdout)
        dh = json.loads(ph.stdout)
        self.assertTrue(dh["ok"])
        self.assertEqual(dh["interface"], "en7")
        self.assertEqual(dh["ip"], "169.254.77.1")
        self.assertEqual(dh["netmask"], "255.255.255.0")

        env_tab = os.environ.copy()
        env_tab["MUYU_NCM_IFCONFIG_CMD"] = (
            f"printf 'en0: flags=8863<UP>\\n\\tether {other_mac}\\n"
            f"en3: flags=8863<UP>\\n\\tether {dev_mac}\\n'"
        )
        env_tab["MUYU_NCM_NETSTAT_CMD"] = "printf 'tcp4 0 0 *.22 *.* LISTEN\\n'"
        pt = subprocess.run(
            [str(setup_tablet), "--dry-run", "--json"],
            env=env_tab, capture_output=True, text=True, check=False,
        )
        self.assertEqual(pt.returncode, 0, pt.stderr + pt.stdout)
        dt = json.loads(pt.stdout)
        self.assertTrue(dt["ok"])
        self.assertEqual(dt["interface"], "en3")
        self.assertEqual(dt["ip"], "169.254.77.2")
        self.assertEqual(dt["sshd"], "listening")

    def test_install_with_ncm_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            proc = subprocess.run(
                [
                    str(INSTALL_SH),
                    "--prefix", str(root / "libexec"),
                    "--plist-dir", str(root / "daemons"),
                    "--state-dir", str(root / "state"),
                    "--log-dir", str(root / "log"),
                    "--with-ncm",
                    "--dry-run",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertIn("setup-ncm-tablet.sh", proc.stdout)
            self.assertIn("com.muyu.ncm", proc.stdout)


class MuyuConfigEspTests(unittest.TestCase):
    def _load_muyu_config(self):
        from importlib.machinery import SourceFileLoader
        from importlib.util import module_from_spec, spec_from_loader
        path = REPO_ROOT / "tools" / "muyu-config"
        loader = SourceFileLoader("muyu_config_mod", str(path))
        spec = spec_from_loader(loader.name, loader)
        assert spec is not None
        mod = module_from_spec(spec)
        loader.exec_module(mod)
        return mod

    def test_find_esp_device_exact_media_and_label_and_rejects_bad(self) -> None:
        import plistlib
        from unittest import mock
        mc = self._load_muyu_config()

        def fake_check_output(responses):
            def _fn(cmd):
                if cmd[:2] == ["diskutil", "list"]:
                    return plistlib.dumps(responses["list"])
                if cmd[:2] == ["diskutil", "info"]:
                    dev = cmd[3]
                    return plistlib.dumps(responses["info"][dev])
                raise AssertionError(f"unexpected cmd: {cmd}")
            return _fn

        # 1. Exact Native ESP Media whole-disk match.
        r_media = {
            "list": {"AllDisksAndPartitions": [
                {"DeviceIdentifier": "disk4", "MediaName": "Native ESP Media", "Partitions": []},
                {"DeviceIdentifier": "disk9", "MediaName": "NOT Native ESP Media", "Partitions": []},
            ]},
            "info": {"/dev/disk4": {"Content": "DOS_FAT_32", "FilesystemType": "msdos", "MountPoint": "/tmp/esp"}},
        }
        with mock.patch.object(mc.subprocess, "check_output", side_effect=fake_check_output(r_media)):
            self.assertEqual(mc._find_esp_device("macos_esp"), ("disk4", "/tmp/esp"))

        # 2. Exact Native ESP Media with child FAT slice.
        r_slice = {
            "list": {"AllDisksAndPartitions": [{
                "DeviceIdentifier": "disk4",
                "MediaName": "Native ESP Media",
                "Partitions": [{"DeviceIdentifier": "disk4s1", "Content": "EFI"}],
            }]},
            "info": {"/dev/disk4s1": {"Content": "EFI", "FilesystemType": "msdos"}},
        }
        with mock.patch.object(mc.subprocess, "check_output", side_effect=fake_check_output(r_slice)):
            self.assertEqual(mc._find_esp_device("macos_esp"), ("disk4s1", None))

        # 3. Substring label must NOT match.
        r_sub = {
            "list": {"AllDisksAndPartitions": [{
                "DeviceIdentifier": "disk9",
                "Partitions": [{"DeviceIdentifier": "disk9s1", "VolumeName": "NOT_MACOS_ESP_DATA", "Content": "DOS_FAT_32"}],
            }]},
            "info": {},
        }
        with mock.patch.object(mc.subprocess, "check_output", side_effect=fake_check_output(r_sub)):
            with self.assertRaises(RuntimeError):
                mc._find_esp_device("macos_esp")

        # 4. Non-FAT filesystem rejected even if MediaName matches.
        r_apfs = {
            "list": {"AllDisksAndPartitions": [
                {"DeviceIdentifier": "disk4", "MediaName": "Native ESP Media", "Partitions": []},
            ]},
            "info": {"/dev/disk4": {"Content": "Apple_APFS", "FilesystemType": "apfs"}},
        }
        with mock.patch.object(mc.subprocess, "check_output", side_effect=fake_check_output(r_apfs)):
            with self.assertRaises(RuntimeError):
                mc._find_esp_device("macos_esp")

    def test_commit_config_preserves_prev_plist(self) -> None:
        import plistlib
        mc = self._load_muyu_config()
        sample = REPO_ROOT / "boards" / "muyu" / "Sample.plist"
        self.assertTrue(sample.is_file(), f"missing {sample}")
        with tempfile.TemporaryDirectory() as td:
            darwin = Path(td) / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            cfg_path = darwin / "config.plist"
            orig_bytes = sample.read_bytes()
            cfg_path.write_bytes(orig_bytes)

            data = plistlib.loads(orig_bytes)
            data.setdefault("Misc", {}).setdefault("Boot", {})["Profile"] = "Balanced"
            mc.commit_config(cfg_path, data)

            prev_path = darwin / "config.prev.plist"
            self.assertTrue(prev_path.is_file())
            self.assertEqual(prev_path.read_bytes(), orig_bytes)
            updated = plistlib.loads(cfg_path.read_bytes())
            self.assertEqual(updated["Misc"]["Boot"]["Profile"], "Balanced")


class MuyuLabDeltaTests(unittest.TestCase):
    def _make_sample_pair(self, size: int = 4096 * 16 + 137) -> tuple[bytes, bytes]:
        # Deterministic pseudo-random-ish base with two changed regions (one aligned, one tail).
        base = bytearray((i * 73 + 19) & 0xFF for i in range(size))
        target = bytearray(base)
        for i in range(4096 * 3, 4096 * 3 + 512):
            target[i] ^= 0x5A
        for i in range(size - 50, size):
            target[i] = (target[i] + 17) & 0xFF
        return bytes(base), bytes(target)

    def _build_no_python_bin(self, bin_dir: Path) -> None:
        import shutil
        bin_dir.mkdir(parents=True, exist_ok=True)
        for tool in (
            "bash", "sh", "gunzip", "perl", "shasum", "cp", "mv", "sync",
            "awk", "tr", "wc", "sed", "rm", "mkdir", "mktemp", "date", "cat",
        ):
            src = shutil.which(tool)
            if src:
                dst = bin_dir / tool
                if not dst.exists():
                    dst.symlink_to(src)

    def _make_raw_patch(
        self,
        *,
        magic: bytes = b"MUYUDLT1",
        version: int = 1,
        block_size: int = 4096,
        base_size: int,
        target_size: int,
        base_sha: bytes,
        target_sha: bytes,
        entries: list[tuple[int, int, bytes]],
        entry_count: int | None = None,
        include_sentinel: bool = True,
        trailing: bytes = b"",
    ) -> bytes:
        import gzip
        import struct
        cnt = len(entries) if entry_count is None else entry_count
        buf = bytearray()
        buf += struct.pack(
            "<8sIIQQ32s32sII",
            magic, version, block_size, base_size, target_size,
            base_sha, target_sha, 0, cnt,
        )
        for off, length, data in entries:
            buf += struct.pack("<II", off, length)
            buf += data
        if include_sentinel:
            buf += struct.pack("<I", 0xFFFFFFFF)
        buf += trailing
        return gzip.compress(bytes(buf), mtime=0)

    def test_delta_generate_inspect_and_roundtrip_cli(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_bytes, target_bytes = self._make_sample_pair()
            base_sha = hashlib.sha256(base_bytes).hexdigest()
            target_sha = hashlib.sha256(target_bytes).hexdigest()

            base = root / "base.BIN"
            target = root / "target.BIN"
            patch = root / "boot.delta.gz"
            out = root / "out.BIN"
            base.write_bytes(base_bytes)
            target.write_bytes(target_bytes)

            p_gen = subprocess.run(
                [str(MUYU_LAB), "delta", "generate", str(base), str(target), str(patch)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_gen.returncode, 0, p_gen.stderr + p_gen.stdout)
            d_gen = json.loads(p_gen.stdout)
            self.assertTrue(d_gen["ok"])
            self.assertEqual(d_gen["changed_blocks"], 2)
            self.assertEqual(d_gen["base_sha256"], base_sha)
            self.assertEqual(d_gen["target_sha256"], target_sha)
            self.assertEqual(d_gen["target_size"], len(target_bytes))
            self.assertLess(d_gen["patch_bytes"], len(target_bytes) // 4)

            p_ins = subprocess.run(
                [str(MUYU_LAB), "delta", "inspect", str(patch)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_ins.returncode, 0, p_ins.stderr + p_ins.stdout)
            d_ins = json.loads(p_ins.stdout)
            self.assertEqual(d_ins["magic"], "MUYUDLT1")
            self.assertEqual(d_ins["version"], 1)
            self.assertEqual(d_ins["block_size"], 4096)
            self.assertEqual(d_ins["entry_count"], 2)

            res = DELTA.apply_delta(patch, base, out, expect_sha256=target_sha)
            self.assertTrue(res["ok"])
            self.assertTrue(res["verified"])
            self.assertEqual(out.read_bytes(), target_bytes)

    def test_delta_deploy_roundtrip_without_python3(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_bytes, target_bytes = self._make_sample_pair()
            base_sha = hashlib.sha256(base_bytes).hexdigest()
            target_sha = hashlib.sha256(target_bytes).hexdigest()

            base = root / "base.BIN"
            target = root / "target.BIN"
            patch = root / "boot.delta.gz"
            base.write_bytes(base_bytes)
            target.write_bytes(target_bytes)
            DELTA.generate_delta(base, target, patch)

            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(base_bytes)

            no_py_bin = root / "no-python-bin"
            self._build_no_python_bin(no_py_bin)
            env = {"PATH": str(no_py_bin), "TMPDIR": str(root)}

            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--delta", str(patch),
                    "--expect-sha256", target_sha.upper(),
                    "--esp-mount", str(esp),
                ],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertEqual(data["mode"], "trial")
            self.assertEqual(data["method"], "delta")
            self.assertFalse(data["fallback_used"])
            self.assertTrue(data["boot_bin"]["verified"])
            self.assertEqual(data["boot_bin"]["base_sha256"], base_sha)
            self.assertEqual(data["boot_bin"]["readback_sha256"], target_sha)
            self.assertEqual(data["boot_bin"]["changed_blocks"], 2)
            # Without --legacy-swap, --delta must write BOOT.NEXT.BIN and preserve BOOT.BIN/BOOT.PREV.BIN.
            self.assertEqual((darwin / "BOOT.NEXT.BIN").read_bytes(), target_bytes)
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), base_bytes)
            self.assertFalse((darwin / "BOOT.PREV.BIN").exists())
            self.assertFalse((darwin / "BOOT.NEXT.BIN.new").exists())

    def test_delta_deploy_zero_change_identical_files(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            payload = b"A" * (4096 * 2 + 11)
            sha = hashlib.sha256(payload).hexdigest()
            base = root / "base.BIN"
            patch = root / "noop.delta.gz"
            base.write_bytes(payload)
            gen = DELTA.generate_delta(base, base, patch)
            self.assertEqual(gen["changed_blocks"], 0)

            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(payload)

            proc = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--delta", str(patch),
                    "--expect-sha256", sha,
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            data = json.loads(proc.stdout)
            self.assertTrue(data["ok"])
            self.assertEqual(data["boot_bin"]["changed_blocks"], 0)
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), payload)

    def test_delta_rejects_corrupt_patches(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_bytes = b"\x11" * 8192
            base_sha = hashlib.sha256(base_bytes).digest()
            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            boot = darwin / "BOOT.BIN"
            boot.write_bytes(base_bytes)

            valid_patch = self._make_raw_patch(
                base_size=8192, target_size=8192,
                base_sha=base_sha, target_sha=base_sha, entries=[],
            )
            bad_crc = bytearray(valid_patch)
            bad_crc[-5] ^= 0xFF

            cases = {
                "not_gzip": b"this is not gzip data",
                "bad_gzip_crc": bytes(bad_crc),
                "bad_magic": self._make_raw_patch(
                    magic=b"BADMAGIC", base_size=8192, target_size=8192,
                    base_sha=base_sha, target_sha=base_sha, entries=[],
                ),
                "truncated_entry": self._make_raw_patch(
                    base_size=8192, target_size=8192,
                    base_sha=base_sha, target_sha=base_sha,
                    entries=[(0, 16, b"short")], include_sentinel=False,
                ),
                "oob_entry": self._make_raw_patch(
                    base_size=8192, target_size=8192,
                    base_sha=base_sha, target_sha=base_sha,
                    entries=[(8180, 32, b"X" * 32)],
                ),
                "trailing_bytes": self._make_raw_patch(
                    base_size=8192, target_size=8192,
                    base_sha=base_sha, target_sha=base_sha,
                    entries=[], trailing=b"\x99",
                ),
                "bad_target_sha": self._make_raw_patch(
                    base_size=8192, target_size=8192,
                    base_sha=base_sha, target_sha=b"\x00" * 32,
                    entries=[],
                ),
            }
            for name, content in cases.items():
                patch = root / f"{name}.gz"
                patch.write_bytes(content)
                proc = subprocess.run(
                    [
                        str(MUYU_LAB), "deploy",
                        "--delta", str(patch),
                        "--esp-mount", str(esp),
                    ],
                    capture_output=True, text=True, check=False,
                )
                self.assertNotEqual(proc.returncode, 0, f"expected failure for {name}")
                data = json.loads(proc.stdout)
                self.assertFalse(data["ok"], f"expected ok=false for {name}")
                self.assertEqual(boot.read_bytes(), base_bytes, f"BOOT.BIN mutated on {name}")
                self.assertFalse((darwin / "BOOT.BIN.new").exists(), f".new leaked on {name}")

    def test_delta_rejects_wrong_base_sha_and_falls_back_to_full(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_bytes, target_bytes = self._make_sample_pair(4096 * 4)
            wrong_bytes = b"\xEE" * len(base_bytes)
            target_sha = hashlib.sha256(target_bytes).hexdigest()

            base = root / "base.BIN"
            target = root / "target.BIN"
            patch = root / "boot.delta.gz"
            base.write_bytes(base_bytes)
            target.write_bytes(target_bytes)
            DELTA.generate_delta(base, target, patch)

            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(wrong_bytes)

            # 1. Pure delta mode fails fast with base_sha256_mismatch.
            p_fail = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--delta", str(patch),
                    "--expect-sha256", target_sha,
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(p_fail.returncode, 0)
            d_fail = json.loads(p_fail.stdout)
            self.assertFalse(d_fail["ok"])
            self.assertEqual(d_fail["boot_bin"]["error_code"], "base_sha256_mismatch")
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), wrong_bytes)

            # 2. Providing --legacy-swap --boot-bin enables explicit legacy-swap fallback to full atomic deploy.
            p_fb = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--legacy-swap",
                    "--delta", str(patch),
                    "--boot-bin", str(target),
                    "--expect-sha256", target_sha,
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_fb.returncode, 0, p_fb.stderr + p_fb.stdout)
            d_fb = json.loads(p_fb.stdout)
            self.assertTrue(d_fb["ok"])
            self.assertEqual(d_fb["method"], "full")
            self.assertTrue(d_fb["fallback_used"])
            self.assertEqual(d_fb["delta_error"]["error_code"], "base_sha256_mismatch")
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), target_bytes)
            self.assertEqual((darwin / "BOOT.PREV.BIN").read_bytes(), wrong_bytes)

    def test_delta_target_size_mismatch_and_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            small = root / "small.BIN"
            large = root / "large.BIN"
            small_bytes = b"\x01" * 4096 + b"\x02" * 512
            large_bytes = b"\x01" * 4096 + b"\x03" * 4096 + b"\x04" * 777
            small.write_bytes(small_bytes)
            large.write_bytes(large_bytes)
            small_sha = hashlib.sha256(small_bytes).hexdigest()
            large_sha = hashlib.sha256(large_bytes).hexdigest()

            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)

            # 1. Grow roundtrip: base_size < target_size via delta.py and muyu-lab deploy --delta.
            grow_patch = root / "grow.delta.gz"
            p_grow = subprocess.run(
                [str(MUYU_LAB), "delta", "generate", str(small), str(large), str(grow_patch)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_grow.returncode, 0, p_grow.stderr + p_grow.stdout)
            d_grow = json.loads(p_grow.stdout)
            self.assertTrue(d_grow["ok"])
            self.assertEqual(d_grow["base_size"], len(small_bytes))
            self.assertEqual(d_grow["target_size"], len(large_bytes))

            grow_out = root / "grow.out.BIN"
            p_grow_app = subprocess.run(
                [str(MUYU_LAB), "delta", "apply", str(grow_patch), str(small), str(grow_out),
                 "--expect-sha256", large_sha],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_grow_app.returncode, 0, p_grow_app.stderr + p_grow_app.stdout)
            d_grow_app = json.loads(p_grow_app.stdout)
            self.assertEqual(d_grow_app["readback_sha256"], large_sha)
            self.assertEqual(grow_out.read_bytes(), large_bytes)

            (darwin / "BOOT.BIN").write_bytes(small_bytes)
            p_dev_grow = subprocess.run(
                [str(MUYU_LAB), "deploy", "--legacy-swap", "--delta", str(grow_patch),
                 "--expect-sha256", large_sha, "--esp-mount", str(esp)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_dev_grow.returncode, 0, p_dev_grow.stderr + p_dev_grow.stdout)
            d_dev_grow = json.loads(p_dev_grow.stdout)
            self.assertTrue(d_dev_grow["ok"])
            self.assertEqual(d_dev_grow["boot_bin"]["readback_sha256"], large_sha)
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), large_bytes)

            # 2. Shrink roundtrip: base_size > target_size via muyu-lab deploy --legacy-swap --delta.
            shrink_patch = root / "shrink.delta.gz"
            p_shrink = subprocess.run(
                [str(MUYU_LAB), "delta", "generate", str(large), str(small), str(shrink_patch)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_shrink.returncode, 0, p_shrink.stderr + p_shrink.stdout)
            p_dev_shrink = subprocess.run(
                [str(MUYU_LAB), "deploy", "--legacy-swap", "--delta", str(shrink_patch),
                 "--expect-sha256", small_sha, "--esp-mount", str(esp)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_dev_shrink.returncode, 0, p_dev_shrink.stderr + p_dev_shrink.stdout)
            d_dev_shrink = json.loads(p_dev_shrink.stdout)
            self.assertTrue(d_dev_shrink["ok"])
            self.assertEqual(d_dev_shrink["boot_bin"]["bytes"], len(small_bytes))
            self.assertEqual(d_dev_shrink["boot_bin"]["readback_sha256"], small_sha)
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), small_bytes)

            # 3. Tampered patch where target_size doesn't match actual content still fails & falls back.
            bad_patch = root / "tampered_size.delta.gz"
            small_sha_raw = hashlib.sha256(small_bytes).digest()
            bad_patch.write_bytes(self._make_raw_patch(
                base_size=len(small_bytes), target_size=len(large_bytes),
                base_sha=small_sha_raw, target_sha=small_sha_raw, entries=[],
            ))
            p_dev = subprocess.run(
                [str(MUYU_LAB), "deploy", "--legacy-swap", "--delta", str(bad_patch), "--esp-mount", str(esp)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(p_dev.returncode, 0)
            d_dev = json.loads(p_dev.stdout)
            self.assertFalse(d_dev["ok"])

            # 4. With --legacy-swap --boot-bin present, corrupt/mismatched delta falls back to full stream.
            p_fb = subprocess.run(
                [
                    str(MUYU_LAB), "deploy",
                    "--legacy-swap",
                    "--delta", str(bad_patch),
                    "--boot-bin", str(large),
                    "--expect-sha256", large_sha,
                    "--esp-mount", str(esp),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(p_fb.returncode, 0, p_fb.stderr + p_fb.stdout)
            d_fb = json.loads(p_fb.stdout)
            self.assertTrue(d_fb["ok"])
            self.assertTrue(d_fb["fallback_used"])
            self.assertEqual(d_fb["method"], "full")
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), large_bytes)

    def test_iterate_prefers_delta_and_falls_back_on_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_bytes, target_bytes = self._make_sample_pair(4096 * 4)
            out_dir = root / "out"
            out_dir.mkdir()
            (out_dir / "BOOT.BIN").write_bytes(target_bytes)
            (out_dir / "BOOT.BIN.last-deployed").write_bytes(base_bytes)

            esp = root / "esp"
            darwin = esp / "EFI" / "DARWIN"
            darwin.mkdir(parents=True)
            (darwin / "BOOT.BIN").write_bytes(base_bytes)

            fake_bin = root / "fakebin"
            fake_bin.mkdir()
            cmd_log = root / "cmds.log"
            # Mock ssh/scp: redirect /Volumes/MACOS_ESP to local test esp and /tmp/ to root/stage.
            stage = root / "stage"
            stage.mkdir()
            (fake_bin / "scp").write_text(
                "#!/bin/bash\n"
                f'echo "scp $*" >> "{cmd_log}"\n'
                'src="${@: -2:1}"\n'
                'dst="${@: -1}"\n'
                'dst="${dst#*:}"\n'
                f'dst="${{dst/#\\/tmp\\//{stage}/}}"\n'
                'cp "$src" "$dst"\n',
                encoding="utf-8",
            )
            (fake_bin / "scp").chmod(0o755)
            (fake_bin / "ssh").write_text(
                "#!/bin/bash\n"
                'cmd="${@: -1}"\n'
                f'echo "ssh $cmd" >> "{cmd_log}"\n'
                f'cmd="${{cmd//\\/Volumes\\/MACOS_ESP/{esp}}}"\n'
                f'cmd="${{cmd//\\/tmp\\//{stage}/}}"\n'
                'cmd="${cmd#sudo }"\n'
                'case "$cmd" in\n'
                '  *" muyu-lab health"*|*"/muyu-lab health"*)\n'
                '    printf \'{"ok":true,"command":"health","windowserver":{"pid":42},"thermal":{"soc_c":40.0}}\\n\'\n'
                '    exit 0 ;;\n'
                '  *"deploy "*)\n'
                f'    eval "$cmd --esp-mount {esp}" ;;\n'
                '  *)\n'
                '    eval "$cmd" ;;\n'
                'esac\n',
                encoding="utf-8",
            )
            (fake_bin / "ssh").chmod(0o755)

            env = os.environ.copy()
            env["PATH"] = f"{fake_bin}:{env.get('PATH', '')}"
            env["MUYU_REMOTE_LAB"] = str(MUYU_LAB)

            # 1. Matching local base -> delta deploy by default.
            rep1 = root / "r1.json"
            p1 = subprocess.run(
                [
                    str(ITERATE_SH), "--host", "127.0.0.1",
                    "--output", str(out_dir), "--tag", "delta-ok",
                    "--skip-build", "--skip-reboot", "--skip-bench",
                    "--json-out", str(rep1),
                ],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p1.returncode, 0, p1.stderr + p1.stdout)
            d1 = json.loads(rep1.read_text(encoding="utf-8"))
            self.assertEqual(d1["verdict"], "PASS")
            self.assertIn("delta ESP deploy verified", d1["steps"]["deploy"]["detail"])
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), target_bytes)
            log1 = cmd_log.read_text(encoding="utf-8")
            self.assertIn("--legacy-swap --delta", log1)

            # 2. Tablet has unknown base SHA -> falls back cleanly to full stream.
            cmd_log.write_text("", encoding="utf-8")
            (darwin / "BOOT.BIN").write_bytes(b"\xCC" * len(base_bytes))
            (out_dir / "BOOT.BIN.last-deployed").write_bytes(base_bytes)
            rep2 = root / "r2.json"
            p2 = subprocess.run(
                [
                    str(ITERATE_SH), "--host", "127.0.0.1",
                    "--output", str(out_dir), "--tag", "delta-fb",
                    "--skip-build", "--skip-reboot", "--skip-bench",
                    "--json-out", str(rep2),
                ],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr + p2.stdout)
            d2 = json.loads(rep2.read_text(encoding="utf-8"))
            self.assertEqual(d2["verdict"], "PASS")
            self.assertIn("full sha256=", d2["steps"]["deploy"]["detail"])
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), target_bytes)
            log2 = cmd_log.read_text(encoding="utf-8")
            self.assertIn("--legacy-swap --boot-bin", log2)

            # 3. Unequal size between matching base and new target -> delta succeeds & cleans up /tmp.
            cmd_log.write_text("", encoding="utf-8")
            bigger_target = target_bytes + b"\x77" * 512
            (out_dir / "BOOT.BIN").write_bytes(bigger_target)
            (out_dir / "BOOT.BIN.last-deployed").write_bytes(base_bytes)
            (darwin / "BOOT.BIN").write_bytes(base_bytes)
            rep3 = root / "r3.json"
            p3 = subprocess.run(
                [
                    str(ITERATE_SH), "--host", "127.0.0.1",
                    "--output", str(out_dir), "--tag", "delta-szgrow",
                    "--skip-build", "--skip-reboot", "--skip-bench",
                    "--json-out", str(rep3),
                ],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p3.returncode, 0, p3.stderr + p3.stdout)
            d3 = json.loads(rep3.read_text(encoding="utf-8"))
            self.assertEqual(d3["verdict"], "PASS")
            self.assertIn("delta ESP deploy verified", d3["steps"]["deploy"]["detail"])
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), bigger_target)
            self.assertIn("rm -f /tmp/BOOT.BIN.delta.gz", cmd_log.read_text(encoding="utf-8"))

            # 4. --no-delta skips delta probe/generation and uses full stream directly.
            cmd_log.write_text("", encoding="utf-8")
            (out_dir / "BOOT.BIN").write_bytes(target_bytes)
            (out_dir / "BOOT.BIN.last-deployed").write_bytes(base_bytes)
            (darwin / "BOOT.BIN").write_bytes(base_bytes)
            rep4 = root / "r4.json"
            p4 = subprocess.run(
                [
                    str(ITERATE_SH), "--host", "127.0.0.1", "--no-delta",
                    "--output", str(out_dir), "--tag", "full-forced",
                    "--skip-build", "--skip-reboot", "--skip-bench",
                    "--json-out", str(rep4),
                ],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(p4.returncode, 0, p4.stderr + p4.stdout)
            d4 = json.loads(rep4.read_text(encoding="utf-8"))
            self.assertEqual(d4["verdict"], "PASS")
            self.assertIn("full sha256=", d4["steps"]["deploy"]["detail"])
            self.assertEqual((darwin / "BOOT.BIN").read_bytes(), target_bytes)
            log4 = cmd_log.read_text(encoding="utf-8")
            self.assertNotIn("--delta", log4)
            self.assertIn("--legacy-swap --boot-bin", log4)


if __name__ == "__main__":
    unittest.main()
