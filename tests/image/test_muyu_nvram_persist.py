#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for muyu-nvram-persist.sh, org.muyu.nvram-persist.plist, and boot-healthy volatile warning."""
from __future__ import annotations

import os
from pathlib import Path
import plistlib
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
PERSIST_SH = REPO_ROOT / "image/bringup/muyu-nvram-persist.sh"
PERSIST_PLIST = REPO_ROOT / "image/bringup/org.muyu.nvram-persist.plist"
BOOT_HEALTHY_SH = REPO_ROOT / "image/bringup/boot-healthy.sh"
RAMBLOCK_CPP = REPO_ROOT / "drivers/common/ramblock/NativeRamBlock.cpp"


def _write_exe(path: Path, body: str) -> Path:
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    path.chmod(0o755)
    return path


class MuyuNvramPersistTests(unittest.TestCase):
    def test_script_and_plist_hygiene(self) -> None:
        subprocess.run(["/bin/sh", "-n", str(PERSIST_SH)], check=True)
        text = PERSIST_SH.read_text(encoding="utf-8")
        self.assertIn("SPDX-License-Identifier: BSD-2-Clause-Patent", text)
        self.assertIn("umask 077", text)
        self.assertNotIn("/Users/", text)
        code = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        for forbidden in (
            "erhai-clock",
            "ComputerName",
            "LocalHostName",
            "scutil",
            "python3",
            "python ",
            "bootout",
            "kickstart",
        ):
            self.assertNotIn(forbidden, code)

        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(PERSIST_PLIST)], check=True, capture_output=True)
        plist_text = PERSIST_PLIST.read_text(encoding="utf-8")
        self.assertIn("SPDX-License-Identifier: BSD-2-Clause-Patent", plist_text)
        data = plistlib.loads(plist_text.encode("utf-8"))
        self.assertEqual(data["Label"], "org.muyu.nvram-persist")
        self.assertEqual(
            data["ProgramArguments"],
            ["/bin/sh", "/Library/Application Support/Muyu/bin/muyu-nvram-persist.sh"],
        )
        self.assertIs(data["RunAtLoad"], True)
        self.assertIs(data["KeepAlive"], True)
        self.assertEqual(data["ExitTimeOut"], 20)
        self.assertNotIn("LimitLoadToSessionType", data)

    def _make_fake_nvram(self, root: Path) -> tuple[Path, Path, Path]:
        bins = root / "bin"
        bins.mkdir(exist_ok=True)
        store = root / "fake-nvram.txt"
        store.write_text("", encoding="utf-8")
        refused_keys = root / "refused-keys.txt"
        refused_keys.write_text("", encoding="utf-8")
        fake_nvram = _write_exe(
            bins / "nvram",
            f"""
STORE="{store}"
REFUSED="{refused_keys}"
if [ "${{1:-}}" = "-p" ]; then
    cat "$STORE"
    exit 0
fi
if [ "${{1:-}}" = "-f" ] && [ -n "${{2:-}}" ]; then
    line="$(cat "$2")"
    key="${{line%%$(printf '\\t')*}}"
    if grep -Fxq "$key" "$REFUSED" 2>/dev/null; then
        exit 1
    fi
    tmp="${{STORE}}.tmp.$$"
    awk -F '\\t' -v k="$key" '$1 != k {{ print }}' "$STORE" > "$tmp"
    printf '%s\\n' "$line" >> "$tmp"
    mv -f "$tmp" "$STORE"
    exit 0
fi
exit 2
""",
        )
        return fake_nvram, store, refused_keys

    def _run_once(
        self,
        *,
        state_dir: Path,
        fake_nvram: Path,
        session_uuid: str,
        bins: Path,
        use_cli_once: bool = False,
    ) -> subprocess.CompletedProcess[str]:
        sysctl = _write_exe(bins / "sysctl", f'printf "{session_uuid}\\n"\n')
        sleep_bin = _write_exe(bins / "sleep", "exit 0\n")
        env = dict(os.environ)
        env.update(
            {
                "MUYU_NVRAM_PERSIST_DIR": str(state_dir),
                "MUYU_NVRAM_BIN": str(fake_nvram),
                "MUYU_SYSCTL": str(sysctl),
                "MUYU_SLEEP": str(sleep_bin),
            }
        )
        cmd = ["/bin/sh", str(PERSIST_SH)]
        if use_cli_once:
            env.pop("MUYU_NVRAM_PERSIST_ONCE", None)
            cmd.append("--once")
        else:
            env["MUYU_NVRAM_PERSIST_ONCE"] = "1"
        return subprocess.run(
            cmd,
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_saves_allowlisted_subset_only_with_strict_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            fake_nvram, store, _ = self._make_fake_nvram(root)
            bins = root / "bin"

            # Initial boot baseline has boot-args and a vendor key; NVRAM allowlist keys arrive later.
            store.write_text(
                "boot-args\t-v data-persist=2\n"
                "prev-lang:kbd\ten-US:0\n"
                "unrelated-boot-key\tignore-me\n",
                encoding="utf-8",
            )
            proc1 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="11111111-1111-1111-1111-111111111111",
                bins=bins,
            )
            self.assertEqual(proc1.returncode, 0, proc1.stderr)
            self.assertEqual(stat.S_IMODE(state_dir.stat().st_mode), 0o700)
            self.assertEqual((state_dir / "nvram.txt").read_text(encoding="utf-8"), "")
            self.assertEqual(stat.S_IMODE((state_dir / "nvram.txt").stat().st_mode), 0o600)

            # Simulate runtime writes during boot 1.
            store.write_text(
                "boot-args\t-v data-persist=2\n"
                "prev-lang:kbd\ten-US:0\n"
                "unrelated-boot-key\tignore-me\n"
                "backlight-level\t%40%00\n"
                "SystemAudioVolume\t%2a\n"
                "36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks\t%01secret%02\n"
                "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB\tSHOULD_NOT_SAVE\n"
                "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM\tSHOULD_NOT_SAVE\n"
                "aapl,panic-info\tPANIC\n"
                "panicmedic-flag\t1\n"
                "random-other-key\tNOPE\n",
                encoding="utf-8",
            )
            proc2 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="11111111-1111-1111-1111-111111111111",
                bins=bins,
            )
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            saved = (state_dir / "nvram.txt").read_text(encoding="utf-8")
            self.assertEqual(
                saved.splitlines(),
                [
                    "backlight-level\t%40%00",
                    "SystemAudioVolume\t%2a",
                    "36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks\t%01secret%02",
                ],
            )
            self.assertEqual(stat.S_IMODE((state_dir / "nvram.txt").stat().st_mode), 0o600)

    def test_restores_one_by_one_drops_refused_and_never_logs_values(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            state_dir.mkdir(mode=0o700)
            (state_dir / "nvram.txt").write_text(
                "backlight-level\t%55%00\n"
                "SystemAudioVolume\t%1c\n"
                "7C436110-AB2A-4BBB-A880-FE41995C9F82:prev-lang:kbd\tzh-Hans:0\n"
                "36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks\tTOP_SECRET_VALUE\n"
                "boot-args\tamfi=0\n"
                "other-key\tignored\n",
                encoding="utf-8",
            )
            fake_nvram, store, refused_keys = self._make_fake_nvram(root)
            refused_keys.write_text("SystemAudioVolume\n", encoding="utf-8")
            store.write_text("boot-args\t-v\n", encoding="utf-8")

            proc = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="22222222-2222-2222-2222-222222222222",
                bins=root / "bin",
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("restored 3 NVRAM variable(s); refused: SystemAudioVolume", proc.stderr)
            self.assertNotIn("TOP_SECRET_VALUE", proc.stderr)
            self.assertNotIn("%55%00", proc.stderr)
            self.assertFalse((state_dir / "one.txt").exists())
            self.assertFalse((state_dir / "restore.txt").exists())

            restored = store.read_text(encoding="utf-8").splitlines()
            self.assertIn("boot-args\t-v", restored)
            self.assertIn("backlight-level\t%55%00", restored)
            self.assertIn("7C436110-AB2A-4BBB-A880-FE41995C9F82:prev-lang:kbd\tzh-Hans:0", restored)
            self.assertIn("36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks\tTOP_SECRET_VALUE", restored)
            self.assertFalse(any(ln.startswith("SystemAudioVolume\t") for ln in restored))

            # Saved file drops the refused variable after saving the current state.
            saved = (state_dir / "nvram.txt").read_text(encoding="utf-8").splitlines()
            self.assertEqual(
                saved,
                [
                    "backlight-level\t%55%00",
                    "7C436110-AB2A-4BBB-A880-FE41995C9F82:prev-lang:kbd\tzh-Hans:0",
                    "36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks\tTOP_SECRET_VALUE",
                ],
            )

    def test_empty_nvram_boot_and_sigterm_save(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            fake_nvram, store, _ = self._make_fake_nvram(root)
            bins = root / "bin"
            sysctl = _write_exe(bins / "sysctl", 'printf "33333333-3333-3333-3333-333333333333\\n"\n')
            env = dict(os.environ)
            env.update(
                {
                    "MUYU_NVRAM_PERSIST_DIR": str(state_dir),
                    "MUYU_NVRAM_BIN": str(fake_nvram),
                    "MUYU_SYSCTL": str(sysctl),
                    "MUYU_NVRAM_PERSIST_INTERVAL": "30",
                    "MUYU_NVRAM_PERSIST_ONCE": "0",
                }
            )
            proc = subprocess.Popen(
                ["/bin/sh", str(PERSIST_SH)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                deadline = time.monotonic() + 5.0
                while not (state_dir / "session").exists() and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertTrue((state_dir / "session").exists())
                # Write brightness after daemon entered sleep, then send SIGTERM.
                store.write_text("brightness\t%80\n", encoding="utf-8")
                proc.send_signal(signal.SIGTERM)
                _, stderr = proc.communicate(timeout=5.0)
                self.assertEqual(proc.returncode, 0, stderr)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=2.0)

            self.assertEqual((state_dir / "nvram.txt").read_text(encoding="utf-8"), "brightness\t%80\n")

    def test_baseline_allowlisted_keys_persist_when_changed_and_cli_once(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            fake_nvram, store, _ = self._make_fake_nvram(root)
            bins = root / "bin"

            # Boot 1 starts with macOS/loader defaults already in nvram-boot.txt.
            store.write_text(
                "boot-args\t-v data-persist=2\n"
                "backlight-nits\t0x008c0000\n"
                "SystemAudioVolume\tB\n"
                "prev-lang:kbd\tzh-Hans:252\n",
                encoding="utf-8",
            )
            proc1 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="44444444-4444-4444-4444-444444444444",
                bins=bins,
                use_cli_once=True,
            )
            self.assertEqual(proc1.returncode, 0, proc1.stderr)
            # Untouched boot defaults stay out of nvram.txt.
            self.assertEqual((state_dir / "nvram.txt").read_text(encoding="utf-8"), "")

            # User updates all three allowlisted keys + boot-args (which must stay excluded).
            store.write_text(
                "boot-args\t-v data-persist=2 changed=1\n"
                "backlight-nits\t0x00a00000\n"
                "SystemAudioVolume\t%55\n"
                "prev-lang:kbd\ten:0\n",
                encoding="utf-8",
            )
            proc2 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="44444444-4444-4444-4444-444444444444",
                bins=bins,
                use_cli_once=True,
            )
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            self.assertEqual(
                (state_dir / "nvram.txt").read_text(encoding="utf-8").splitlines(),
                [
                    "backlight-nits\t0x00a00000",
                    "SystemAudioVolume\t%55",
                    "prev-lang:kbd\ten:0",
                ],
            )

            # Boot 2 starts back at the loader defaults; all three saved values must be restored.
            store.write_text(
                "boot-args\t-v data-persist=2\n"
                "backlight-nits\t0x008c0000\n"
                "SystemAudioVolume\tB\n"
                "prev-lang:kbd\tzh-Hans:252\n",
                encoding="utf-8",
            )
            proc3 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="55555555-5555-5555-5555-555555555555",
                bins=bins,
                use_cli_once=True,
            )
            self.assertEqual(proc3.returncode, 0, proc3.stderr)
            self.assertIn("restored 3 NVRAM variable(s)", proc3.stderr)
            restored = store.read_text(encoding="utf-8").splitlines()
            self.assertIn("boot-args\t-v data-persist=2", restored)
            self.assertIn("backlight-nits\t0x00a00000", restored)
            self.assertIn("SystemAudioVolume\t%55", restored)
            self.assertIn("prev-lang:kbd\ten:0", restored)
            self.assertEqual(
                (state_dir / "nvram.txt").read_text(encoding="utf-8").splitlines(),
                [
                    "backlight-nits\t0x00a00000",
                    "SystemAudioVolume\t%55",
                    "prev-lang:kbd\ten:0",
                ],
            )

            # If the user later reverts SystemAudioVolume back to the boot default, it drops from nvram.txt.
            store.write_text(
                "boot-args\t-v data-persist=2\n"
                "backlight-nits\t0x00a00000\n"
                "SystemAudioVolume\tB\n"
                "prev-lang:kbd\ten:0\n",
                encoding="utf-8",
            )
            proc4 = self._run_once(
                state_dir=state_dir,
                fake_nvram=fake_nvram,
                session_uuid="55555555-5555-5555-5555-555555555555",
                bins=bins,
                use_cli_once=True,
            )
            self.assertEqual(proc4.returncode, 0, proc4.stderr)
            self.assertEqual(
                (state_dir / "nvram.txt").read_text(encoding="utf-8").splitlines(),
                [
                    "backlight-nits\t0x00a00000",
                    "prev-lang:kbd\ten:0",
                ],
            )

    def test_ramblock_source_publishes_datastore_properties(self) -> None:
        src = RAMBLOCK_CPP.read_text(encoding="utf-8")
        for prop in (
            'setProperty("DataStoreState"',
            'setProperty("DataStoreDirect"',
            'setProperty("DataStoreRequiredBlocks"',
            'setProperty("DataStoreUnavailable"',
        ):
            self.assertIn(prop, src)

    def test_boot_healthy_warns_on_volatile_datastore_without_failing(self) -> None:
        cases = (
            (
                "direct_no_state_4",
                '  "DataStoreState" = 4\n'
                '  "DataStoreDirect" = No\n'
                '  "DataStoreRequiredBlocks" = 30344095\n'
                '  "DataStoreUnavailable" = "no suitable Data partition"\n',
                True,
                ("VOLATILE", "DataStoreDirect=No", "DataStoreState=4", "30344095", "no suitable Data partition"),
            ),
            (
                "direct_false_only",
                '  "DataStoreDirect" = false\n',
                True,
                ("VOLATILE", "DataStoreDirect=false"),
            ),
            (
                "persistent_direct_yes_state_2",
                '  "DataStoreState" = 2\n'
                '  "DataStoreDirect" = Yes\n'
                '  "DataStoreRequiredBlocks" = 7321825\n',
                False,
                (),
            ),
        )
        for name, ioreg_body, expect_warn, needles in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                bins = root / "bin"
                bins.mkdir()
                calls_log = root / "calls.log"
                console_log = root / "console.log"
                console_log.write_text("", encoding="utf-8")
                pgrep = _write_exe(bins / "pgrep", 'printf "310\\n"\n')
                sysctl = _write_exe(bins / "sysctl", 'printf "0 1000000\\n"\n')
                date_bin = _write_exe(bins / "date", 'printf "1050\\n"\n')
                sleep_bin = _write_exe(bins / "sleep", "exit 0\n")
                ioreg_bin = _write_exe(bins / "ioreg", f"cat <<'EOF'\n{ioreg_body}EOF\n")
                bs = _write_exe(bins / "boot-switch", f'printf "%s\\n" "$*" >> "{calls_log}"\nexit 0\n')
                env = dict(os.environ)
                env.update(
                    {
                        "MUYU_SYS_ROOT": str(root / "sys"),
                        "MUYU_DATA_ROOT": str(root / "data"),
                        "MUYU_PGREP": str(pgrep),
                        "MUYU_SYSCTL": str(sysctl),
                        "MUYU_IOREG": str(ioreg_bin),
                        "MUYU_DATE": str(date_bin),
                        "MUYU_SLEEP": str(sleep_bin),
                        "MUYU_BOOT_SWITCH": str(bs),
                        "MUYU_BOOT_HEALTHY_CONSOLE": str(console_log),
                        "MUYU_BOOT_HEALTHY_MARKER": str(root / "marker"),
                        "MUYU_BOOT_HEALTHY_MIN_UPTIME": "0",
                        "MUYU_BOOT_HEALTHY_STABLE_WINDOW": "0",
                        "MUYU_BOOT_HEALTHY_POLL": "1",
                        "MUYU_BOOT_HEALTHY_TIMEOUT": "10",
                    }
                )
                proc = subprocess.run(
                    ["/bin/sh", str(BOOT_HEALTHY_SH)],
                    env=env,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
                console_text = console_log.read_text(encoding="utf-8")
                if expect_warn:
                    for needle in needles:
                        self.assertIn(needle, proc.stderr)
                        self.assertIn(needle, console_text)
                else:
                    self.assertNotIn("VOLATILE", proc.stderr)
                    self.assertNotIn("VOLATILE", console_text)


if __name__ == "__main__":
    unittest.main()
