#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for ErhaiBootMailbox wiring, boot-switch 16K build, boot-healthy.sh, and LaunchDaemon."""
from __future__ import annotations

import ast
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
DRIVERS_PY = REPO_ROOT / "tools/build-support/drivers.py"
MAILBOX_JSON = REPO_ROOT / "drivers/common/boot-mailbox/ErhaiBootMailbox.json"
BOOT_SWITCH_BUILD = REPO_ROOT / "tools/boot-switch/build.py"
BOOT_HEALTHY_SH = REPO_ROOT / "image/bringup/boot-healthy.sh"
BOOT_HEALTHY_PLIST = REPO_ROOT / "image/bringup/org.muyu.boot-healthy.plist"
PROJECT_LINKS_SH = REPO_ROOT / "image/bringup/project-links.sh"
OVERLAY_PY = REPO_ROOT / "tools/project_overlay.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


OVERLAY = _load_module("project_overlay_boot_healthy", OVERLAY_PY)


def _write_exe(path: Path, body: str) -> Path:
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    path.chmod(0o755)
    return path


class ErhaiBootMailboxRegistrationTests(unittest.TestCase):
    def test_drivers_py_registers_erhai_boot_mailbox_and_filters_cleanly(self) -> None:
        source = DRIVERS_PY.read_text(encoding="utf-8")
        tree = ast.parse(source, filename=str(DRIVERS_PY))
        wanted = [
            node
            for node in tree.body
            if (isinstance(node, ast.FunctionDef) and node.name in ("boot_mailbox_driver", "parse_kext_filter", "mvp_group"))
            or (isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name) and node.targets[0].id == "MVP_KEXTS")
        ]
        compiled: list[tuple] = []
        calls: list[str] = []
        ns = {
            "DRIVERS": REPO_ROOT / "drivers",
            "INCLUDE": Path("/build/native-kexts-16k/include"),
            "compile_driver": lambda *a, **kw: compiled.append((a, kw)),
            "platform_standin": lambda: calls.append("ARMPlatformStandIn"),
            "storage_driver": lambda persistent=False: calls.append(f"NativeUfs:{persistent}"),
            "ramblock_driver": lambda: calls.append("NativeRamBlock"),
            "dpu_driver": lambda: calls.append("PianoDpu"),
            "display_gop": lambda: calls.append("NativeGopDisplay"),
            "null_ethernet": lambda: calls.append("PianoNullEthernet"),
            "software_aes": lambda: calls.append("SoftwareAES"),
            "touch_driver": lambda: calls.append("MuyuTouch"),
            "input_driver": lambda: calls.append("PianoInput"),
            "keyboard_driver": lambda: calls.append("MuyuKeyboard"),
            "sensors_driver": lambda: calls.append("MuyuSensors"),
            "backlight_driver": lambda: calls.append("MuyuBacklight"),
            "policy_driver": lambda: calls.append("Sm8750Policy"),
            "devproxy_driver": lambda: calls.append("MuyuDevProxy"),
            "thermal_driver": lambda: calls.append("MuyuThermal"),
            "gpu_driver": lambda: calls.append("MuyuGpu"),
            "video_driver": lambda persistent: calls.append(f"PianoVideo:{persistent}"),
            "cdsp_driver": lambda: calls.append("MuyuCdsp"),
            "adsp_driver": lambda: calls.append("MuyuAdspCore"),
            "audio_drivers": lambda sel=None: calls.append("audio"),
            "power_driver": lambda: calls.append("MuyuPower"),
            "usb_host_drivers": lambda sel=None: calls.append("usb"),
            "wifi_drivers": lambda sel=None: calls.append("wifi"),
            "bluetooth_driver": lambda: calls.append("Sm8750Bluetooth"),
        }
        exec(compile(ast.Module(body=wanted, type_ignores=[]), str(DRIVERS_PY), "exec"), ns)

        self.assertIn("ErhaiBootMailbox", ns["MVP_KEXTS"])
        self.assertEqual(ns["parse_kext_filter"](["ErhaiBootMailbox"]), ["ErhaiBootMailbox"])

        # Selective build runs only ErhaiBootMailbox with the exact expected sources/includes/descriptor.
        ns["mvp_group"](persistent=True, kexts=["ErhaiBootMailbox"])
        self.assertEqual(calls, [])
        self.assertEqual(len(compiled), 1)
        args, kwargs = compiled[0]
        self.assertEqual(args[0], "ErhaiBootMailbox")
        self.assertEqual(args[1], [REPO_ROOT / "drivers/common/boot-mailbox/ErhaiBootMailbox.cpp"])
        self.assertEqual(args[2], [REPO_ROOT / "drivers/common/boot-mailbox", Path("/build/native-kexts-16k/include")])
        self.assertEqual(kwargs["defines"], ["U:TARGET_OS_OSX", "TARGET_OS_OSX=1"])
        self.assertEqual(kwargs["descriptor"], MAILBOX_JSON)

        # Descriptor sanity: bundle, NativeUfs dependency, IOPlatformExpertDevice personality.
        spec = json.loads(MAILBOX_JSON.read_text(encoding="utf-8"))
        self.assertEqual(spec["bundle"], "com.unixnu.driver.ErhaiBootMailbox")
        self.assertIn("com.unixnu.driver.NativeUfs", spec["libraries"])
        self.assertEqual(spec["personalities"]["ErhaiBootMailbox"]["IOProviderClass"], "IOPlatformExpertDevice")


class BootHealthyDaemonTests(unittest.TestCase):
    def test_script_syntax_hygiene_and_plists_match(self) -> None:
        subprocess.run(["/bin/sh", "-n", str(BOOT_HEALTHY_SH)], check=True)
        text = BOOT_HEALTHY_SH.read_text(encoding="utf-8")
        self.assertIn("BSD-2-Clause-Patent", text)
        self.assertNotIn("/Users/", text)
        code = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        for forbidden in ("python3", "python ", "bootout", "kickstart"):
            self.assertNotIn(forbidden, code)

        # The single canonical org.muyu.boot-healthy.plist must stay valid.
        for plist_path in (BOOT_HEALTHY_PLIST,):
            if shutil.which("plutil"):
                subprocess.run(["plutil", "-lint", str(plist_path)], check=True, capture_output=True)
            data = plistlib.loads(plist_path.read_bytes())
            self.assertEqual(data["Label"], "org.muyu.boot-healthy")
            self.assertEqual(
                data["ProgramArguments"],
                ["/bin/sh", "/Library/Application Support/Muyu/bin/boot-healthy.sh"],
            )
            self.assertIs(data["RunAtLoad"], True)
            self.assertIs(data["LaunchOnlyOnce"], True)
            self.assertNotIn("KeepAlive", data)
            self.assertNotIn("LimitLoadToSessionType", data)
            self.assertNotIn("UserName", data)

    def _run_boot_healthy(
        self,
        root: Path,
        *,
        pgrep_script: str,
        date_script: str,
        boot_switch_script: str | None = None,
        boottime_sec: int = 1000,
        sysctl_script: str | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], Path, Path]:
        bins = root / "bin"
        bins.mkdir(exist_ok=True)
        calls_log = root / "boot-switch.log"
        calls_log.write_text("", encoding="utf-8")
        console_log = root / "console.log"
        console_log.write_text("", encoding="utf-8")

        pgrep = _write_exe(bins / "pgrep", pgrep_script)
        sysctl = _write_exe(
            bins / "sysctl",
            sysctl_script
            if sysctl_script is not None
            else f'printf "{{ sec = {boottime_sec}, usec = 0 }} Fri Dec 25 00:00:00 2026\\n"\n',
        )
        date_bin = _write_exe(bins / "date", date_script)
        sleep_bin = _write_exe(bins / "sleep", "exit 0\n")

        env = dict(os.environ)
        env.update(
            {
                "MUYU_SYS_ROOT": str(root / "sys"),
                "MUYU_DATA_ROOT": str(root / "data"),
                "MUYU_PGREP": str(pgrep),
                "MUYU_SYSCTL": str(sysctl),
                "MUYU_DATE": str(date_bin),
                "MUYU_SLEEP": str(sleep_bin),
                "MUYU_BOOT_HEALTHY_CONSOLE": str(console_log),
                "MUYU_BOOT_HEALTHY_MARKER": str(root / "data/private/var/run/muyu-boot-healthy.cleared"),
                "MUYU_BOOT_HEALTHY_MIN_UPTIME": "30",
                "MUYU_BOOT_HEALTHY_STABLE_WINDOW": "6",
                "MUYU_BOOT_HEALTHY_POLL": "2",
                "MUYU_BOOT_HEALTHY_TIMEOUT": "60",
                "MUYU_BOOT_HEALTHY_MAX_WS_RESTARTS": "3",
                "MUYU_BOOT_HEALTHY_MAX_CLEAR_RETRIES": "3",
                "MUYU_BOOT_HEALTHY_RETRY_DELAY": "1",
            }
        )
        env.pop("MUYU_BOOT_SWITCH", None)
        if boot_switch_script is not None:
            bs = root / "sys/Library/Application Support/Muyu/bin/boot-switch"
            bs.parent.mkdir(parents=True, exist_ok=True)
            _write_exe(bs, boot_switch_script.replace("__LOG__", str(calls_log)))
        if extra_env:
            env.update(extra_env)

        proc = subprocess.run(
            ["/bin/sh", str(BOOT_HEALTHY_SH)],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        return proc, calls_log, console_log

    def test_healthy_boot_waits_for_uptime_and_stability_then_clears_once(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tick_file = root / "tick"
            tick_file.write_text("0", encoding="utf-8")
            # Uptime climbs 10, 15, 20, 25, 30, 35... while WindowServer pid=310 appears at tick >= 2.
            date_script = (
                f't=$(cat "{tick_file}"); t=$((t + 1)); printf "%d" "$t" > "{tick_file}"\n'
                'printf "%d\\n" $((1000 + t * 5))\n'
            )
            pgrep_script = (
                f't=$(cat "{tick_file}")\n'
                'if [ "$t" -ge 2 ]; then printf "310\\n"; exit 0; fi\n'
                "exit 1\n"
            )
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'

            proc, calls_log, console_log = self._run_boot_healthy(
                root, pgrep_script=pgrep_script, date_script=date_script, boot_switch_script=bs_script
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            self.assertIn("cleared macos_nvram boot-guard attempts", proc.stderr)
            self.assertIn("ws_pid=310", console_log.read_text(encoding="utf-8"))
            self.assertTrue((root / "data/private/var/run/muyu-boot-healthy.cleared").is_file())

            # Re-running in the same boot is an idempotent no-op.
            calls_log.write_text("", encoding="utf-8")
            proc2, calls_log2, _ = self._run_boot_healthy(
                root, pgrep_script=pgrep_script, date_script=date_script, boot_switch_script=bs_script
            )
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            self.assertEqual(calls_log2.read_text(encoding="utf-8"), "")

    def test_single_windowserver_restart_resets_window_and_still_succeeds(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tick_file = root / "tick"
            tick_file.write_text("0", encoding="utf-8")
            date_script = (
                f't=$(cat "{tick_file}"); t=$((t + 1)); printf "%d" "$t" > "{tick_file}"\n'
                'printf "%d\\n" $((1000 + 30 + t))\n'
            )
            # PID 310 for ticks 1..2, then restarted to PID 420 (e.g., Step A GPU bundle retire).
            pgrep_script = (
                f't=$(cat "{tick_file}")\n'
                'if [ "$t" -le 2 ]; then printf "310\\n"; else printf "420\\n"; fi\n'
            )
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'

            proc, calls_log, _ = self._run_boot_healthy(
                root, pgrep_script=pgrep_script, date_script=date_script, boot_switch_script=bs_script
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("WindowServer PID changed (310 -> 420", proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            self.assertIn("ws_pid=420", proc.stderr)

    def test_windowserver_crash_loop_refuses_to_clear_attempts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tick_file = root / "tick"
            tick_file.write_text("0", encoding="utf-8")
            date_script = (
                f't=$(cat "{tick_file}"); t=$((t + 1)); printf "%d" "$t" > "{tick_file}"\n'
                'printf "%d\\n" $((1000 + 40 + t))\n'
            )
            # Every poll sees a new WindowServer PID -> crash loop!
            pgrep_script = f't=$(cat "{tick_file}"); printf "%d\\n" $((300 + t))\n'
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'

            proc, calls_log, console_log = self._run_boot_healthy(
                root, pgrep_script=pgrep_script, date_script=date_script, boot_switch_script=bs_script
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertEqual(calls_log.read_text(encoding="utf-8"), "")
            self.assertIn("WindowServer crash-loop detected", proc.stderr)
            self.assertIn("refusing to clear boot-guard attempts", console_log.read_text(encoding="utf-8"))
            self.assertFalse((root / "data/private/var/run/muyu-boot-healthy.cleared").exists())

    def test_missing_windowserver_times_out_without_clearing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            date_script = 'printf "1060\\n"\n'
            pgrep_script = "exit 1\n"
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'

            proc, calls_log, _ = self._run_boot_healthy(
                root,
                pgrep_script=pgrep_script,
                date_script=date_script,
                boot_switch_script=bs_script,
                extra_env={"MUYU_BOOT_HEALTHY_TIMEOUT": "6", "MUYU_BOOT_HEALTHY_POLL": "2"},
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertEqual(calls_log.read_text(encoding="utf-8"), "")
            self.assertIn("timed out", proc.stderr)

    def test_transient_boot_switch_failure_retries_then_succeeds(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fail_count = root / "fails"
            fail_count.write_text("1", encoding="utf-8")
            date_script = 'printf "1060\\n"\n'
            pgrep_script = 'printf "500\\n"\n'
            bs_script = (
                'printf "%s\\n" "$*" >> "__LOG__"\n'
                f'f=$(cat "{fail_count}")\n'
                'if [ "$f" -gt 0 ]; then\n'
                f'    printf "%d" $((f - 1)) > "{fail_count}"\n'
                '    printf "boot-switch: ErhaiBootMailbox kernel service is not loaded\\n" >&2\n'
                "    exit 1\n"
                "fi\n"
                "exit 0\n"
            )

            proc, calls_log, _ = self._run_boot_healthy(
                root, pgrep_script=pgrep_script, date_script=date_script, boot_switch_script=bs_script
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(
                calls_log.read_text(encoding="utf-8").splitlines(),
                ["clear-attempts", "clear-attempts"],
            )

    def test_missing_boot_switch_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            proc, _, _ = self._run_boot_healthy(
                root, pgrep_script='printf "500\\n"\n', date_script='printf "1060\\n"\n', boot_switch_script=None
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("boot-switch executable not found", proc.stderr)

    def test_monotonic_sysctl_ignores_rtc_jump_and_huge_monotonic_base(self) -> None:
        """Primary path: mach_absolute_time (field 2 of kern.monotonicclock_usecs) / hw.tbfrequency.
        Must ignore both the huge persistent field-1 base (~240 days) and a 1970->2026 RTC jump in date."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tick_file = root / "tick"
            tick_file.write_text("0", encoding="utf-8")
            # SM8750 timebase = 19.2 MHz; monotonic uptime starts at 6s and advances 6s/poll -> hits 30s at poll 5.
            # Field 1 is 20790289575225 (~240 days) to verify field 1 is NEVER mistaken for uptime!
            sysctl_script = (
                'if [ "${1:-}" = "-n" ]; then key="${2:-}"; else key="${1:-}"; fi\n'
                'case "$key" in\n'
                "  kern.monotonicclock_usecs)\n"
                f'    t=$(cat "{tick_file}"); t=$((t + 1)); printf "%d" "$t" > "{tick_file}"\n'
                '    sec=$((t * 6))\n'
                '    printf "20790289575225 %d\\n" $((sec * 19200000))\n'
                "    ;;\n"
                "  hw.tbfrequency)\n"
                '    printf "19200000\\n"\n'
                "    ;;\n"
                "  kern.boottime)\n"
                '    printf "{ sec = 0, usec = 0 } Thu Jan  1 00:00:00 1970\\n"\n'
                "    ;;\n"
                "esac\n"
            )
            # Wall clock jumps from 1970 -> 2026 immediately; must be completely ignored.
            date_script = 'printf "1798218199\\n"\n'
            pgrep_script = 'printf "278\\n"\n'
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'

            proc, calls_log, _ = self._run_boot_healthy(
                root,
                pgrep_script=pgrep_script,
                date_script=date_script,
                sysctl_script=sysctl_script,
                boot_switch_script=bs_script,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            # Poll 5 reached 30s (t=5, stable=8s >= 6s). Never cleared at poll 4 (24s < 30s)!
            self.assertEqual(int(tick_file.read_text(encoding="utf-8")), 5)
            marker_text = (root / "data/private/var/run/muyu-boot-healthy.cleared").read_text(encoding="utf-8")
            self.assertIn("uptime=30 ", marker_text)
            self.assertNotIn("1798218199", marker_text)
            self.assertNotIn("20790289", marker_text)

    def test_fallback_mid_loop_rtc_jump_1970_to_2026_does_not_clear_prematurely(self) -> None:
        """Fallback path (no kern.monotonicclock_usecs): wall clock jumps from 1970 (10s) to 2026 (1798218199s)
        on poll 3 while real uptime is only 10s. Must NOT clear early and must NOT log 1798218199s!"""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tick_file = root / "tick"
            tick_file.write_text("0", encoding="utf-8")
            sysctl_script = (
                'if [ "${1:-}" = "-n" ]; then key="${2:-}"; else key="${1:-}"; fi\n'
                'if [ "$key" = "kern.boottime" ]; then\n'
                '  printf "{ sec = 0, usec = 0 } Thu Jan  1 00:00:00 1970\\n"\n'
                "  exit 0\n"
                "fi\n"
                "exit 1\n"
            )
            # Poll 1 -> 6s, Poll 2 -> 8s, Poll 3+ -> 1798218199 (1970->2026 RTC jump!).
            date_script = (
                f't=$(cat "{tick_file}"); t=$((t + 1)); printf "%d" "$t" > "{tick_file}"\n'
                'if [ "$t" -eq 1 ]; then printf "6\\n"\n'
                'elif [ "$t" -eq 2 ]; then printf "8\\n"\n'
                'else printf "1798218199\\n"; fi\n'
            )
            pgrep_script = 'printf "278\\n"\n'
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'
            sleeps_log = root / "sleeps.log"
            sleeps_log.write_text("", encoding="utf-8")

            proc, calls_log, _ = self._run_boot_healthy(
                root,
                pgrep_script=pgrep_script,
                date_script=date_script,
                sysctl_script=sysctl_script,
                boot_switch_script=bs_script,
                extra_env={
                    "MUYU_SLEEP": str(_write_exe(root / "sleep_rec", f'printf "%s\\n" "$1" >> "{sleeps_log}"\nexit 0\n')),
                },
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            # Started at 6s, poll 2 = 8s, poll 3 jumped (clamped to 10s), needs 10 more 2s sleeps to reach 30s -> 12 sleeps total!
            sleep_secs = [int(x) for x in sleeps_log.read_text(encoding="utf-8").splitlines() if x]
            self.assertEqual(sum(sleep_secs), 24)
            marker_text = (root / "data/private/var/run/muyu-boot-healthy.cleared").read_text(encoding="utf-8")
            self.assertIn("uptime=30 ", marker_text)
            self.assertNotIn("1798218199", marker_text)
            self.assertNotIn("1798218199", proc.stderr)
            self.assertIn("detected RTC epoch jump", proc.stderr)

    def test_fallback_prestart_rtc_jump_1970_to_2026_waits_full_min_uptime(self) -> None:
        """Fallback path: RTC already jumped 1970->2026 before boot-healthy.sh started (boottime=0, date=1798218199).
        Must reject bogus 1.8B sec delta, count 30 real seconds monotonically, and write uptime=30."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sysctl_script = (
                'if [ "${1:-}" = "-n" ]; then key="${2:-}"; else key="${1:-}"; fi\n'
                'if [ "$key" = "kern.boottime" ]; then\n'
                '  printf "{ sec = 0, usec = 0 } Thu Jan  1 00:00:00 1970\\n"\n'
                "  exit 0\n"
                "fi\n"
                "exit 1\n"
            )
            date_script = 'printf "1798218199\\n"\n'
            pgrep_script = 'printf "278\\n"\n'
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'
            sleeps_log = root / "sleeps.log"
            sleeps_log.write_text("", encoding="utf-8")

            proc, calls_log, _ = self._run_boot_healthy(
                root,
                pgrep_script=pgrep_script,
                date_script=date_script,
                sysctl_script=sysctl_script,
                boot_switch_script=bs_script,
                extra_env={
                    "MUYU_SLEEP": str(_write_exe(root / "sleep_rec", f'printf "%s\\n" "$1" >> "{sleeps_log}"\nexit 0\n')),
                },
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            sleep_secs = [int(x) for x in sleeps_log.read_text(encoding="utf-8").splitlines() if x]
            self.assertEqual(sum(sleep_secs), 30)  # Full MIN_UPTIME=30s waited monotonically!
            marker_text = (root / "data/private/var/run/muyu-boot-healthy.cleared").read_text(encoding="utf-8")
            self.assertIn("uptime=30 ", marker_text)
            self.assertNotIn("1798218199", marker_text)

    def test_single_field_monotonic_sysctl_falls_back_safely(self) -> None:
        """If kern.monotonicclock_usecs returns only 1 field (persistent non-boot-relative value),
        must reject it and fall back cleanly instead of falsely clearing immediately."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sysctl_script = (
                'if [ "${1:-}" = "-n" ]; then key="${2:-}"; else key="${1:-}"; fi\n'
                'case "$key" in\n'
                '  kern.monotonicclock_usecs) printf "20790289575225\\n" ;;\n'
                '  hw.tbfrequency) printf "19200000\\n" ;;\n'
                '  kern.boottime) printf "{ sec = 0, usec = 0 } Thu Jan  1 00:00:00 1970\\n" ;;\n'
                "esac\n"
            )
            date_script = 'printf "1798218199\\n"\n'
            pgrep_script = 'printf "278\\n"\n'
            bs_script = 'printf "%s\\n" "$*" >> "__LOG__"\nexit 0\n'
            sleeps_log = root / "sleeps.log"
            sleeps_log.write_text("", encoding="utf-8")

            proc, calls_log, _ = self._run_boot_healthy(
                root,
                pgrep_script=pgrep_script,
                date_script=date_script,
                sysctl_script=sysctl_script,
                boot_switch_script=bs_script,
                extra_env={
                    "MUYU_SLEEP": str(_write_exe(root / "sleep_rec", f'printf "%s\\n" "$1" >> "{sleeps_log}"\nexit 0\n')),
                },
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(calls_log.read_text(encoding="utf-8").splitlines(), ["clear-attempts"])
            sleep_secs = [int(x) for x in sleeps_log.read_text(encoding="utf-8").splitlines() if x]
            self.assertEqual(sum(sleep_secs), 30)
            marker_text = (root / "data/private/var/run/muyu-boot-healthy.cleared").read_text(encoding="utf-8")
            self.assertIn("uptime=30 ", marker_text)


class ProjectLinksBootHealthyWiringTests(unittest.TestCase):
    def _run_project_links(self, root: Path, lctl_log: Path, *, loaded: bool = False) -> subprocess.CompletedProcess[str]:
        bins = root / "bin"
        bins.mkdir(exist_ok=True)
        lctl = _write_exe(
            bins / "launchctl",
            f'printf "%s\\n" "$*" >> "{lctl_log}"\n'
            f'if [ "$1" = "print" ] && [ "$2" = "system/org.muyu.boot-healthy" ]; then exit {0 if loaded else 113}; fi\n'
            "exit 0\n",
        )
        killall = _write_exe(bins / "killall", "exit 0\n")
        keygen = _write_exe(bins / "ssh-keygen", "exit 0\n")
        ssh_marker = root / "data/private/var/db/.muyu-ssh-bootstrapped"
        ssh_marker.parent.mkdir(parents=True, exist_ok=True)
        ssh_marker.write_text("", encoding="utf-8")
        empty_jobs = root / "disabled-jobs"
        empty_jobs.write_text("", encoding="utf-8")

        env = dict(os.environ)
        env.update(
            {
                "MUYU_SYS_ROOT": str(root / "sys"),
                "MUYU_DATA_ROOT": str(root / "data"),
                "MUYU_LAUNCHCTL": str(lctl),
                "MUYU_KILLALL": str(killall),
                "MUYU_SSH_KEYGEN": str(keygen),
                "MUYU_SSH_MARKER": str(ssh_marker),
            }
        )
        env.pop("MUYU_DISABLED_JOBS_STATE_DIR", None)
        return subprocess.run(
            ["/bin/sh", str(PROJECT_LINKS_SH), str(empty_jobs)],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_project_links_wires_boot_switch_and_bootstraps_overlay_launchdaemon(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            muyu_root = root / "sys/Library/Application Support/Muyu"
            (muyu_root / "bin").mkdir(parents=True)
            (muyu_root / "LaunchDaemons").mkdir(parents=True)
            (muyu_root / "bin/boot-switch").write_bytes(b"FAKEBIN")
            (muyu_root / "LaunchDaemons/org.muyu.boot-healthy.plist").write_bytes(BOOT_HEALTHY_PLIST.read_bytes())

            lctl_log = root / "launchctl.log"
            lctl_log.write_text("", encoding="utf-8")

            res = self._run_project_links(root, lctl_log, loaded=False)
            self.assertEqual(res.returncode, 0, res.stderr)

            link = root / "data/usr/local/bin/boot-switch"
            self.assertTrue(link.is_symlink())
            self.assertEqual(os.readlink(link), "/Library/Application Support/Muyu/bin/boot-switch")

            installed_plist = root / "data/Library/LaunchDaemons/org.muyu.boot-healthy.plist"
            self.assertTrue(installed_plist.is_file() and not installed_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(installed_plist.stat().st_mode), 0o644)
            self.assertEqual(installed_plist.read_bytes(), BOOT_HEALTHY_PLIST.read_bytes())

            calls = lctl_log.read_text(encoding="utf-8").splitlines()
            self.assertIn("enable system/org.muyu.boot-healthy", calls)
            self.assertIn(f"bootstrap system {installed_plist}", calls)

            # Second run when already loaded: no extra bootstrap call.
            lctl_log.write_text("", encoding="utf-8")
            res2 = self._run_project_links(root, lctl_log, loaded=True)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            calls2 = lctl_log.read_text(encoding="utf-8").splitlines()
            self.assertFalse(any(c.startswith("bootstrap ") for c in calls2))

    def test_project_links_skips_data_plist_when_system_launchdaemon_present(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            muyu_root = root / "sys/Library/Application Support/Muyu"
            (muyu_root / "bin").mkdir(parents=True)
            (muyu_root / "LaunchDaemons").mkdir(parents=True)
            (muyu_root / "bin/boot-switch").write_bytes(b"FAKEBIN")
            (muyu_root / "LaunchDaemons/org.muyu.boot-healthy.plist").write_bytes(BOOT_HEALTHY_PLIST.read_bytes())
            sys_plist = root / "sys/System/Library/LaunchDaemons/org.muyu.boot-healthy.plist"
            sys_plist.parent.mkdir(parents=True)
            sys_plist.write_bytes(BOOT_HEALTHY_PLIST.read_bytes())

            lctl_log = root / "launchctl.log"
            lctl_log.write_text("", encoding="utf-8")

            res = self._run_project_links(root, lctl_log, loaded=False)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((root / "data/usr/local/bin/boot-switch").is_symlink())
            self.assertFalse((root / "data/Library/LaunchDaemons/org.muyu.boot-healthy.plist").exists())
            calls = lctl_log.read_text(encoding="utf-8").splitlines()
            self.assertFalse(any("boot-healthy" in c or c.startswith("bootstrap ") for c in calls), calls)
            self.assertEqual(
                calls,
                [
                    "enable system/com.apple.PerfPowerServices",
                    "enable system/com.apple.PerfPowerServicesExtended",
                    "enable system/com.apple.powerlogHelperd",
                ],
            )


class BootSwitchBuildTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin" and shutil.which("codesign"), "requires macOS codesign")
    def test_build_arm64e_16k_and_overlay_verification(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out16 = root / "boot-switch"
            subprocess.run(
                [sys.executable, "-B", str(BOOT_SWITCH_BUILD), str(out16), "--codesign-pagesize", "16384"],
                check=True,
                capture_output=True,
                text=True,
            )
            bin16 = out16 / "install/usr/local/bin/boot-switch"
            sh16 = out16 / "install/Library/Application Support/Muyu/bin/boot-healthy.sh"
            pl16 = out16 / "install/Library/LaunchDaemons/org.muyu.boot-healthy.plist"
            self.assertTrue(bin16.is_file())
            self.assertTrue(sh16.is_file())
            self.assertTrue(pl16.is_file())
            self.assertEqual(stat.S_IMODE(bin16.stat().st_mode), 0o755)
            self.assertEqual(stat.S_IMODE(sh16.stat().st_mode), 0o755)
            self.assertEqual(stat.S_IMODE(pl16.stat().st_mode), 0o644)

            report = json.loads((out16 / "report.json").read_text(encoding="utf-8"))
            self.assertEqual(report["codesign"]["page_size"], 16384)
            self.assertEqual(report["codesign"]["page_size_log2"], 14)
            self.assertEqual(report["codesign"]["cdhash"], (out16 / "cdhash.txt").read_text(encoding="utf-8").strip())

            # Verify the real signed arm64e Mach-O passes project_overlay.py 16K enforcement & trustcache generation.
            manifest = {
                "schema_version": OVERLAY.SCHEMA_VERSION,
                "volume_uuid": OVERLAY.PROJECT_VOLUME_UUID,
                "build_id": "test-boot-switch-16k",
                "pagesize": 16384,
                "mounts": [OVERLAY.DAILY_DRIVER_SUPPORT_ROOT],
                "entries": [
                    {
                        "path": f"{OVERLAY.DAILY_DRIVER_SUPPORT_ROOT}/bin/boot-switch",
                        "source": str(bin16),
                        "mode": "0755",
                    },
                    {
                        "path": f"{OVERLAY.DAILY_DRIVER_SUPPORT_ROOT}/bin/boot-healthy.sh",
                        "source": str(sh16),
                        "mode": "0755",
                    },
                    {
                        "path": f"{OVERLAY.DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.boot-healthy.plist",
                        "source": str(pl16),
                        "mode": "0644",
                    },
                ],
            }
            built = OVERLAY.build_overlay(manifest, base_dir=root, pagesize=16384)
            self.assertEqual(len(built.slices), 1)
            self.assertEqual(built.slices[0].page_size, 16384)
            self.assertEqual(built.slices[0].cdhash, report["codesign"]["cdhash"])

            # Cross-check: building with --codesign-pagesize 4096 must be rejected by 16K overlay!
            out4 = root / "boot-switch-4k"
            subprocess.run(
                [sys.executable, "-B", str(BOOT_SWITCH_BUILD), str(out4), "--codesign-pagesize", "4096"],
                check=True,
                capture_output=True,
                text=True,
            )
            manifest["entries"][0]["source"] = str(out4 / "install/usr/local/bin/boot-switch")
            with self.assertRaisesRegex(OVERLAY.OverlayError, "page size mismatch"):
                OVERLAY.build_overlay(manifest, base_dir=root, pagesize=16384)

    def test_host_build_compiles_and_prints_usage(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_bin = Path(td) / "boot-switch-host"
            subprocess.run(
                [sys.executable, "-B", str(BOOT_SWITCH_BUILD), "--host", str(out_bin)],
                check=True,
                capture_output=True,
                text=True,
            )
            help_res = subprocess.run([str(out_bin), "--help"], capture_output=True, text=True, check=True)
            self.assertIn("clear-attempts", help_res.stdout)


if __name__ == "__main__":
    unittest.main()
