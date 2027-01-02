#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for image/bringup/muyu-state.sh and org.muyu.state-watch.plist."""
from __future__ import annotations

import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "image/bringup/muyu-state.sh"
PLIST = REPO / "image/bringup/org.muyu.state-watch.plist"
DISABLED_JOBS = REPO / "image/disabled-jobs"

BOOT_TIME = 1_700_000_000

HEALTHY_PS = """
cat <<'EOF'
  207 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
  194 /System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow
  491 /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock
  500 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
  499 /System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer
EOF
"""


def make_crash_ips(proc_name: str, exc_type: str = "EXC_BAD_ACCESS", signal: str = "SIGSEGV", bug_type: str = "309") -> str:
    header = {
        "app_name": proc_name,
        "bug_type": bug_type,
        "timestamp": "2026-12-27 00:00:00.00 +0000",
    }
    body = {
        "procName": proc_name,
        "faultingThread": 0,
        "exception": {"type": exc_type, "signal": signal, "codes": "KERN_INVALID_ADDRESS"},
        "termination": {"namespace": "SIGNAL", "code": 11, "indicator": "Segmentation fault"},
        "threads": [{"triggered": True, "frames": [{"imageIndex": 0, "imageOffset": 16, "symbol": "main", "symbolLocation": 4}]}],
        "usedImages": [{"name": proc_name}],
    }
    return json.dumps(header) + "\n" + json.dumps(body) + "\n"


def write_with_mtime(path: Path, text: str, mtime: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    os.utime(path, (mtime, mtime))


def run_watcher(
    root: Path,
    args: list[str],
    ps_script: str,
    *,
    boot_time: int = BOOT_TIME,
    bootargs: str = "",
    max_passes: int = 5,
    budget: int = 6144,
    window_reserve: int = 1792,
) -> tuple[int, str, str]:
    stub = root / "stub"
    stub.mkdir(parents=True, exist_ok=True)
    for sub in ("lib-diag", "db", "users/tester/diag"):
        (root / sub).mkdir(parents=True, exist_ok=True)
    console = root / "console.log"
    console.touch()

    sysctl = stub / "sysctl"
    sysctl.write_text(
        f"""#!/bin/sh
if [ "$1" = "-n" ] && [ "$2" = "kern.bootargs" ]; then
    printf '%s\\n' {bootargs!r}
    exit 0
fi
if [ "$1" = "-n" ] && [ "$2" = "kern.boottime" ]; then
    bt={boot_time}
    [ -f "$STUB_ROOT/boot_time" ] && read -r bt < "$STUB_ROOT/boot_time"
    printf '{{ sec = %s, usec = 0 }} Thu Jan  1 00:00:00 1970\\n' "$bt"
    exit 0
fi
echo "kern.maxvnodes: 1000"
""",
        encoding="utf-8",
    )
    sysctl.chmod(0o755)

    ps = stub / "ps"
    ps.write_text("#!/bin/sh\n" + ps_script + "\n", encoding="utf-8")
    ps.chmod(0o755)

    log = stub / "log"
    log.write_text('#!/bin/sh\necho "stub windowserver exit log"\n', encoding="utf-8")
    log.chmod(0o755)

    sample = stub / "sample"
    sample.write_text('#!/bin/sh\necho "sampled $1" > "$4"\n', encoding="utf-8")
    sample.chmod(0o755)

    env = {
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "LC_ALL": "C",
        "STUB_ROOT": str(root),
        "MUYU_STATE_CONSOLE": str(console),
        "MUYU_STATE_SYSCTL": str(sysctl),
        "MUYU_STATE_PS": str(ps),
        "MUYU_STATE_LOG": str(log),
        "MUYU_STATE_SAMPLE": str(sample),
        "MUYU_STATE_DIAG_ROOT": str(root),
        "MUYU_STATE_POLL_SEC": "0",
        "MUYU_STATE_MAX_PASSES": str(max_passes),
        "MUYU_STATE_FOREGROUND": "1",
        "MUYU_STATE_BUDGET": str(budget),
        "MUYU_STATE_WINDOW_RESERVE": str(window_reserve),
        "MUYU_STATE_CLOCK_BUILD": str(root / "no-build-utc"),
        "MUYU_STATE_CLOCK_LAST": str(root / "no-clock"),
    }
    proc = subprocess.run(["/bin/sh", str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=15)
    return proc.returncode, proc.stderr, console.read_text(encoding="utf-8")


class MuyuStateWatchTests(unittest.TestCase):
    def test_plist_contract_and_disabled_jobs_guardrails(self) -> None:
        data = plistlib.loads(PLIST.read_bytes())
        self.assertEqual(data["Label"], "org.muyu.state-watch")
        self.assertEqual(
            data["ProgramArguments"],
            ["/bin/sh", "/Library/Application Support/Muyu/bin/muyu-state.sh", "--watch"],
        )
        self.assertTrue(data["RunAtLoad"])
        self.assertTrue(data["LaunchOnlyOnce"])
        self.assertFalse(data["KeepAlive"])

        # Guardrail: required system services and UserAccountUpdater must stay enabled.
        disabled_lines = [
            line.split("#", 1)[0].strip()
            for line in DISABLED_JOBS.read_text(encoding="utf-8").splitlines()
        ]
        disabled_jobs = {line for line in disabled_lines if line}
        for forbidden in (
            "WallpaperAerialsExtension",
            "com.apple.PerfPowerServices",
            "com.apple.PerfPowerServicesExtended",
            "com.apple.powerlogHelperd",
            "UserAccountUpdater",
            "com.apple.UserAccountUpdater",
        ):
            self.assertNotIn(forbidden, disabled_jobs)

    def test_account_updater_hang_guard_samples_and_kills_on_21st_pass(self) -> None:
        for passes, hung in ((20, False), (21, True)):
            with self.subTest(passes=passes), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                with subprocess.Popen(["sleep", "60"]) as updater:
                    try:
                        ps = f"echo '  {updater.pid} /System/Library/CoreServices/UserAccountUpdater'"
                        rc, err, out = run_watcher(root, ["--watch"], ps, max_passes=passes)
                        self.assertEqual(rc, 0, err)
                        self.assertEqual(f"account updater {updater.pid} hung" in out, hung)
                        report = root / "lib-diag/UserAccountUpdater-hang.txt"
                        self.assertEqual(report.exists() and report.read_text(encoding="utf-8"), hung and f"sampled {updater.pid}\n")
                        self.assertNotIn("MUYU-STATE settled", out)
                        if hung:
                            self.assertEqual(updater.wait(5), -9)
                        else:
                            self.assertIsNone(updater.poll())
                    finally:
                        updater.kill()

    def test_account_updater_counter_resets_on_exit_and_pid_change(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with subprocess.Popen(["sleep", "60"]) as first, subprocess.Popen(["sleep", "60"]) as second:
                try:
                    # Passes 1..15: first PID. Pass 16: absent. Passes 17..25: second PID (9 passes < 21).
                    ps = f"""
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -le 15 ]; then
    echo '  {first.pid} /System/Library/CoreServices/UserAccountUpdater'
elif [ "$n" -ge 17 ]; then
    echo '  {second.pid} /System/Library/CoreServices/UserAccountUpdater'
fi
"""
                    rc, err, out = run_watcher(root, ["--watch"], ps, max_passes=25)
                    self.assertEqual(rc, 0, err)
                    self.assertNotIn("MUYU-LOGIN account updater", out)
                    self.assertIsNone(first.poll())
                    self.assertIsNone(second.poll())
                finally:
                    first.kill()
                    second.kill()

    def test_deferred_crash_emits_once_windowserver_releases_reserve(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Budget 1892 with 1792 WindowServer reserve leaves 100 bytes: DeferredApp's header
            # exceeds 100 bytes, so pass 1 defers it without marking it reported.
            deferred = root / "lib-diag/DeferredApp-01.ips"
            write_with_mtime(
                deferred,
                make_crash_ips("DeferredApp", exc_type="EXC_CRASH", signal="SIGABRT"),
                BOOT_TIME + 5,
            )
            ws_report = root / "lib-diag/WindowServer-02.ips"
            ws_payload = make_crash_ips("WindowServer", signal="SIGBUS")
            ps_script = f"""
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{ws_report}"
{ws_payload}CRASH
fi
{HEALTHY_PS}
"""
            rc, err, out = run_watcher(
                root,
                ["--watch", "--forever"],
                ps_script,
                max_passes=4,
                budget=1892,
                window_reserve=1792,
            )
            self.assertEqual(rc, 0, err)
            self.assertIn("MUYU-CRASH process=WindowServer", out)
            self.assertIn("MUYU-CRASH process=DeferredApp", out)
            self.assertEqual(out.count("MUYU-CRASH process=DeferredApp"), 1)
            self.assertLess(out.index("MUYU-CRASH process=WindowServer"), out.index("MUYU-CRASH process=DeferredApp"))

    def test_deferred_crash_is_not_reread_on_unrelated_polls(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            deferred = root / "lib-diag/DeferredApp-01.ips"
            write_with_mtime(
                deferred,
                make_crash_ips("DeferredApp", exc_type="EXC_CRASH", signal="SIGABRT"),
                BOOT_TIME + 5,
            )
            # Replace DeferredApp on pass 2 with a different process name. Because pass 1 marked
            # read_file{path}=1 and kept it in %deferred until WindowServer appears, pass 2 must
            # not re-read the file.
            swapped = make_crash_ips("SwappedName", exc_type="EXC_CRASH", signal="SIGABRT")
            ps_script = f"""
count_file="$STUB_ROOT/ps_count"
n=$(cat "$count_file" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" > "$count_file"
if [ "$n" -eq 2 ]; then
    cat <<'CRASH' > "{deferred}"
{swapped}CRASH
fi
{HEALTHY_PS}
"""
            rc, err, out = run_watcher(
                root,
                ["--watch", "--forever"],
                ps_script,
                max_passes=3,
                budget=1892,
                window_reserve=1792,
            )
            self.assertEqual(rc, 0, err)
            self.assertNotIn("SwappedName", out)
            self.assertNotIn("DeferredApp", out)

    def test_settles_after_two_healthy_desktop_checks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rc, err, out = run_watcher(root, ["--watch"], HEALTHY_PS, max_passes=6)
            self.assertEqual(rc, 0, err)
            self.assertIn("MUYU-STATE settled", out)
            self.assertEqual(len(re.findall(r"^MUYU-STATE uptime_s=", out, re.M)), 2)

    def test_forever_bootarg_prevents_early_settle(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rc, err, out = run_watcher(
                root,
                ["--watch"],
                HEALTHY_PS,
                bootargs="muyu-watch-forever=1",
                max_passes=4,
            )
            self.assertEqual(rc, 0, err)
            self.assertNotIn("MUYU-STATE settled", out)
            self.assertEqual(len(re.findall(r"^MUYU-STATE uptime_s=", out, re.M)), 4)

    def test_settles_after_single_boot_crash_and_ignores_pre_boot(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_with_mtime(
                root / "lib-diag/Retired/WindowServer-old.ips",
                make_crash_ips("WindowServer", signal="SIGABRT"),
                BOOT_TIME - 3600,
            )
            write_with_mtime(
                root / "users/tester/diag/SampleApp-01.ips",
                make_crash_ips("SampleApp", exc_type="EXC_CRASH", signal="SIGABRT"),
                BOOT_TIME + 5,
            )
            rc, err, out = run_watcher(root, ["--watch"], HEALTHY_PS, max_passes=8)
            self.assertEqual(rc, 0, err)
            self.assertNotIn("process=WindowServer", out)
            self.assertEqual(out.count("MUYU-CRASH process=SampleApp"), 1)
            self.assertIn("MUYU-STATE settled", out)
            self.assertEqual(len(re.findall(r"^MUYU-STATE uptime_s=", out, re.M)), 3)


if __name__ == "__main__":
    unittest.main()
