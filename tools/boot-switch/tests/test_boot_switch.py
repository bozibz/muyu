#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline ASan/UBSan host tests for boot-switch CLI (all subcommands) and muyu-boot-update.sh."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

BOOT_SWITCH_DIR = Path(__file__).resolve().parents[1]
REPO_ROOT = BOOT_SWITCH_DIR.parents[1]
BUILD_PY = BOOT_SWITCH_DIR / "build.py"
CONFIG_PY = REPO_ROOT / "boot/menu/config.py"
UPDATE_SH = BOOT_SWITCH_DIR / "muyu-boot-update.sh"

_BOARD_STAGE0 = runpy.run_path(str(REPO_ROOT / "tools/boot/boot-hook.py"))["load_board_config"](
    REPO_ROOT / "boards/muyu/board.toml"
)
SDAM_HEADER_OFFSET = _BOARD_STAGE0["sdam_header_offset"]
SDAM_HEADER_VALUE = _BOARD_STAGE0["sdam_header_value"]
SDAM_OFFSET = _BOARD_STAGE0["sdam_offset"]
SDAM_STAGE_OFFSET = _BOARD_STAGE0["sdam_stage_offset"]
NVRAM_SLOT_BYTES = 4096
NVRAM_SLOTS = 4


def make_mock_sdam(path: Path, *, header_val: int = SDAM_HEADER_VALUE, cur_stage: int = 0xB4, prev_stage: int = 0xB3) -> None:
    buf = bytearray(0x80)
    buf[SDAM_HEADER_OFFSET] = header_val
    buf[SDAM_STAGE_OFFSET] = cur_stage
    buf[SDAM_STAGE_OFFSET + 1] = prev_stage
    path.write_bytes(buf)


def make_mock_nvram(path: Path) -> None:
    path.write_bytes(bytes(NVRAM_SLOT_BYTES * NVRAM_SLOTS))


def make_synthetic_boot_bin(path: Path, *, cmdline: str = "serial=3 debug=0x8", kc_payload: bytes = b"KERN" * 32, adt_payload: bytes = b"ADT!" * 16) -> str:
    cmd_bytes = cmdline.encode("ascii")
    assert len(cmd_bytes) < 256
    cmd_padded = cmd_bytes + b"\x00" * (256 - len(cmd_bytes))
    hdr = struct.pack("<4Q256s", len(kc_payload), len(adt_payload), 0, 0, cmd_padded)
    data = hdr + kc_payload + adt_payload
    path.write_bytes(data)
    return hashlib.sha256(data).hexdigest()


def make_synthetic_elf(path: Path) -> str:
    buf = bytearray(256)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    path.write_bytes(buf)
    return hashlib.sha256(buf).hexdigest()


def make_synthetic_pe(path: Path) -> str:
    buf = bytearray(256)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 0x3C, 0x80)
    buf[0x80:0x84] = b"PE\x00\x00"
    path.write_bytes(buf)
    return hashlib.sha256(buf).hexdigest()


class BootSwitchHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="muyu-boot-switch-test-")
        cls.tmp = Path(cls._tmpdir.name)
        cls.bin_path = cls.tmp / "boot-switch"
        subprocess.run(
            [
                sys.executable, "-B", str(BUILD_PY), "--host", str(cls.bin_path),
                str(REPO_ROOT / "boards/muyu/board.toml"),
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", "-g",
            ],
            check=True,
        )

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _run(self, args: list[str], *, env_extra: dict[str, str] | None = None, check: bool = True) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["BOOT_SWITCH_CONFIG_PY"] = str(CONFIG_PY)
        env["BOOT_SWITCH_PYTHON"] = sys.executable
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(self.bin_path), *args],
            env=env,
            text=True,
            capture_output=True,
            check=check,
        )

    def test_help_lists_all_subcommands(self) -> None:
        res = self._run(["--help"])
        for sub in ("list", "default", "next", "clear-attempts", "dump", "boot-stage"):
            self.assertIn(sub, res.stdout)

    def test_list_and_default_with_mock_config_and_dt_inventory(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            toml = root / "unixnu.toml"
            subprocess.run(
                [sys.executable, "-B", str(CONFIG_PY), "generate", "--layout", "android-linux-macos", "-o", str(toml)],
                check=True,
            )

            res = self._run(["list", "--config", str(toml)])
            self.assertIn("* macos", res.stdout)
            self.assertIn("  linux", res.stdout)
            self.assertIn("  android", res.stdout)

            # Switch default to android, then linux (via alias ubuntu), then back to macos.
            self._run(["default", "android", "--config", str(toml)])
            res = self._run(["list", "--config", str(toml)])
            self.assertIn("* android", res.stdout)

            self._run(["default", "ubuntu", "--config", str(toml)])
            res = self._run(["list", "--config", str(toml)])
            self.assertIn("* linux", res.stdout)

            # Inventory DT bitmap with only macOS + Android (mask = (1<<1)|(1<<2) = 0x06) must reject linux.
            dt_dir = root / "dt"
            (dt_dir / "chosen").mkdir(parents=True)
            (dt_dir / "chosen/erhai,installed-os").write_bytes(struct.pack(">I", (1 << 1) | (1 << 2)))
            bad = self._run(["default", "linux", "--config", str(toml)], env_extra={"BOOT_SWITCH_DT_DIR": str(dt_dir)}, check=False)
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("not installed", bad.stderr)

            # Mounted ESP auto-discovery via BOOT_SWITCH_ESP_MOUNT.
            esp_mnt = root / "esp"
            esp_toml = esp_mnt / "EFI/UniXNU/unixnu.toml"
            esp_toml.parent.mkdir(parents=True)
            esp_toml.write_text(toml.read_text(encoding="utf-8"), encoding="utf-8")
            self._run(["default", "macos"], env_extra={"BOOT_SWITCH_ESP_MOUNT": str(esp_mnt)})
            res_esp = self._run(["list"], env_extra={"BOOT_SWITCH_ESP_MOUNT": str(esp_mnt)})
            self.assertIn("* macos", res_esp.stdout)

    def test_next_dump_boot_stage_and_clear_attempts_offline(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            mailbox = root / "sdam.bin"
            nvram = root / "nvram.bin"
            make_mock_sdam(mailbox, cur_stage=0xB4, prev_stage=0xB3)
            make_mock_nvram(nvram)

            # boot-stage reads current=xnu (0xb4) and previous=darwinboot (0xb3).
            st = self._run(["boot-stage", "--mailbox-file", str(mailbox)])
            self.assertIn("previous=darwinboot (0xb3)", st.stdout)
            self.assertIn("current=xnu (0xb4)", st.stdout)

            # next fastboot --no-reboot writes [0x05, 0xfa] to SDAM offset and clears boot-guard.
            self._run(["next", "fastboot", "--no-reboot", "--mailbox-file", str(mailbox), "--nvram-file", str(nvram)])
            dmp = self._run(["dump", "--mailbox-file", str(mailbox), "--nvram-file", str(nvram)])
            self.assertIn("mailbox=05fa", dmp.stdout)
            self.assertIn("guard=launcher:0 boot_bin:0 macos:0 linux:0", dmp.stdout)

            # next android --no-reboot overwrites pair with [0x01, 0xfe].
            self._run(["next", "android", "--no-reboot", "--mailbox-file", str(mailbox), "--nvram-file", str(nvram)])
            dmp2 = self._run(["dump", "--mailbox-file", str(mailbox)])
            self.assertIn("mailbox=01fe", dmp2.stdout)

            # clear-attempts is idempotent when counters are already zero (preserves flash wear / sequence).
            self._run(["clear-attempts", "--nvram-file", str(nvram)])
            dmp3 = self._run(["dump", "--nvram-file", str(nvram)])
            self.assertIn("guard=launcher:0 boot_bin:0 macos:0 linux:0", dmp3.stdout)
            self.assertIn("sequence:1", dmp3.stdout)

            # Corrupt SDAM header must be rejected.
            bad_mb = root / "bad_sdam.bin"
            make_mock_sdam(bad_mb, header_val=0x00)
            bad = self._run(["dump", "--mailbox-file", str(bad_mb)], check=False)
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("SDAM header check", bad.stderr)

            # Invalid target and unknown subcommand must fail cleanly.
            bad_tgt = self._run(["next", "bogus", "--no-reboot", "--mailbox-file", str(mailbox)], check=False)
            self.assertEqual(bad_tgt.returncode, 2)
            bad_cmd = self._run(["unknown-subcmd"], check=False)
            self.assertEqual(bad_cmd.returncode, 2)


class BootUpdateScriptTests(unittest.TestCase):
    def test_shell_syntax(self) -> None:
        subprocess.run(["/bin/sh", "-n", str(UPDATE_SH)], check=True)

    def test_safe_boot_bin_update_backup_verify_and_rollback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            esp = root / "EFI/DARWIN"
            esp.mkdir(parents=True)

            # Seed existing BOOT.BIN (v1)
            v1_src = root / "v1.bin"
            v1_sha = make_synthetic_boot_bin(v1_src, cmdline="serial=3 v=1", kc_payload=b"V1KC" * 64)
            v2_src = root / "v2.bin"
            v2_sha = make_synthetic_boot_bin(v2_src, cmdline="serial=3 v=2", kc_payload=b"V2KC" * 64)
            sha_file = root / "v2.sha256"
            sha_file.write_text(f"{v2_sha}  v2.bin\n", encoding="utf-8")

            # First install (no existing BOOT.BIN)
            r1 = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(v1_src), "--target-dir", str(esp), "--sha256", v1_sha],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("format=bootbin", r1.stdout)
            self.assertIn("backup=0", r1.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), v1_sha)
            self.assertFalse((esp / "BOOT.PREV.BIN").exists())

            # Dry-run v2 must not modify BOOT.BIN
            rd = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(v2_src), "--target-dir", str(esp), "--sha256-file", str(sha_file), "--dry-run"],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("dry-run:", rd.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), v1_sha)

            # Real update v1 -> v2 must back up v1 -> BOOT.PREV.BIN and write v2 -> BOOT.BIN
            r2 = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(v2_src), "--target-dir", str(esp), "--sha256-file", str(sha_file)],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("backup=1", r2.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), v2_sha)
            self.assertEqual(hashlib.sha256((esp / "BOOT.PREV.BIN").read_bytes()).hexdigest(), v1_sha)

            # Rollback must atomically restore v1 -> BOOT.BIN
            rrb = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), "--rollback", "--target-dir", str(esp)],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("rolled back BOOT.BIN", rrb.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), v1_sha)

    def test_accepts_elf_and_pe_and_rejects_corrupt_or_bad_sha(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            esp = root / "esp"
            esp.mkdir()

            orig = root / "orig.bin"
            orig_sha = make_synthetic_boot_bin(orig)
            subprocess.run(["/bin/sh", str(UPDATE_SH), str(orig), "--target-dir", str(esp)], check=True, capture_output=True)

            # Bad SHA-256 rejected and leaves BOOT.BIN untouched
            bad_sha = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(orig), "--target-dir", str(esp), "--sha256", "0" * 64],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_sha.returncode, 0)
            self.assertIn("SHA-256 mismatch", bad_sha.stderr)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), orig_sha)

            # Random garbage text rejected and leaves BOOT.BIN untouched
            garbage = root / "garbage.bin"
            garbage.write_bytes(b"NOT A VALID BOOT IMAGE OR ELF OR PE!" * 32)
            bad_hdr = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(garbage), "--target-dir", str(esp)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_hdr.returncode, 0)
            self.assertIn("header sanity check failed", bad_hdr.stderr)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), orig_sha)

            # Truncated BOOT.BIN payload rejected
            trunc = root / "trunc.bin"
            trunc.write_bytes(struct.pack("<4Q256s", 4096, 1024, 0, 0, b"serial=3" + b"\x00" * 248))
            bad_trunc = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(trunc), "--target-dir", str(esp), "--format", "bootbin"],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_trunc.returncode, 0)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), orig_sha)

            # Valid ELF and PE accepted
            elf_img = root / "image.elf"
            elf_sha = make_synthetic_elf(elf_img)
            relf = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(elf_img), "--target-dir", str(esp), "--format", "elf"],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("format=elf", relf.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), elf_sha)

            pe_img = root / "image.efi"
            pe_sha = make_synthetic_pe(pe_img)
            rpe = subprocess.run(
                ["/bin/sh", str(UPDATE_SH), str(pe_img), "--target-dir", str(esp), "--format", "pe"],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("format=pe", rpe.stdout)
            self.assertEqual(hashlib.sha256((esp / "BOOT.BIN").read_bytes()).hexdigest(), pe_sha)


if __name__ == "__main__":
    unittest.main()
