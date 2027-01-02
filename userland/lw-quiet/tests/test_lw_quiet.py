#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for userland/lw-quiet (piano-lw-quiet) and project-links.sh wiring."""
from __future__ import annotations

import os
from pathlib import Path
import plistlib
import shutil
import stat
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
LW_SCRIPT = REPO_ROOT / "userland" / "lw-quiet" / "lw-quiet.sh"
LW_PLIST = REPO_ROOT / "userland" / "lw-quiet" / "com.unixnu.piano-lw-quiet.plist"
PROJECT_LINKS = REPO_ROOT / "image" / "bringup" / "project-links.sh"
DISABLED_JOBS = REPO_ROOT / "image" / "disabled-jobs"


class LwQuietTests(unittest.TestCase):
    def test_script_and_plist_lint_and_contract(self) -> None:
        self.assertTrue(LW_SCRIPT.is_file())
        self.assertTrue(LW_PLIST.is_file())
        mode = LW_SCRIPT.stat().st_mode
        self.assertTrue(bool(mode & stat.S_IXUSR), "lw-quiet.sh must be executable")

        subprocess.run(["/bin/sh", "-n", str(LW_SCRIPT)], check=True)
        subprocess.run(["/bin/bash", "-n", str(LW_SCRIPT)], check=True)
        subprocess.run(["/bin/bash", "-n", str(PROJECT_LINKS)], check=True)
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(LW_PLIST)], check=True, capture_output=True)

        text = LW_SCRIPT.read_text(encoding="utf-8")
        self.assertIn("piano-lw-quiet=0", text)
        self.assertIn("muyu-lw-quiet=0", text)
        self.assertIn("audiomxd", text)
        self.assertIn("-STOP", text)
        self.assertIn("-CONT", text)
        self.assertIn("/dev/console", text)

        plist = plistlib.loads(LW_PLIST.read_bytes())
        self.assertEqual(plist["Label"], "com.unixnu.piano-lw-quiet")
        self.assertEqual(plist["ProgramArguments"], ["/bin/sh", "/usr/local/libexec/piano-lw-quiet"])
        self.assertTrue(plist["RunAtLoad"])
        self.assertEqual(plist["KeepAlive"], {"SuccessfulExit": False})
        self.assertEqual(plist["ProcessType"], "Background")

    def test_project_links_wires_lw_quiet_idempotently(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sys_root = root / "sys"
            data_root = root / "data"
            bin_dir = root / "bin"
            bin_dir.mkdir(parents=True)
            log_path = root / "launchctl.log"

            # Fake launchctl: first print fails (not loaded), bootstrap records load.
            loaded_flag = root / "lw_loaded"
            fake_launchctl = bin_dir / "launchctl"
            fake_launchctl.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "$*" >> "{log_path}"\n'
                'if [ "$1" = "print" ] && [ "$2" = "system/com.unixnu.piano-lw-quiet" ]; then\n'
                f'  [ -f "{loaded_flag}" ] && exit 0 || exit 113\n'
                "fi\n"
                'if [ "$1" = "bootstrap" ] && [ "$2" = "system" ]; then\n'
                f'  case "$3" in *com.unixnu.piano-lw-quiet.plist) : > "{loaded_flag}" ;; esac\n'
                "fi\n"
                "exit 0\n"
            )
            fake_launchctl.chmod(0o755)

            # Stage overlay files under Library/Application Support/Muyu.
            overlay_bin = sys_root / "Library/Application Support/Muyu/libexec/piano-lw-quiet"
            overlay_plist = (
                sys_root / "Library/Application Support/Muyu/LaunchDaemons/com.unixnu.piano-lw-quiet.plist"
            )
            overlay_bin.parent.mkdir(parents=True, exist_ok=True)
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(LW_SCRIPT, overlay_bin)
            shutil.copy2(LW_PLIST, overlay_plist)

            disabled_list = root / "disabled-jobs"
            disabled_list.write_text("# empty for isolated lw-quiet test\n", encoding="utf-8")

            env = {
                **os.environ,
                "MUYU_SYS_ROOT": str(sys_root),
                "MUYU_DATA_ROOT": str(data_root),
                "MUYU_STATE_DIR": str(data_root / "private/var/db"),
                "MUYU_DISABLED_JOBS": str(disabled_list),
                "MUYU_LAUNCHCTL": str(fake_launchctl),
                "MUYU_SSH_MARKER": str(data_root / "private/var/db/.muyu-ssh-bootstrapped"),
                "MUYU_ERHAI_DEFAULTS_MARKER": str(data_root / "private/var/db/.muyu-erhai-defaults-v1"),
            }
            (data_root / "private/var/db").mkdir(parents=True, exist_ok=True)
            (data_root / "private/var/db/.muyu-ssh-bootstrapped").write_text("1\n", encoding="utf-8")
            (data_root / "private/var/db/.muyu-erhai-defaults-v1").write_text("1\n", encoding="utf-8")

            subprocess.run(["/bin/sh", str(PROJECT_LINKS)], env=env, check=True, capture_output=True)

            link_path = data_root / "usr/local/libexec/piano-lw-quiet"
            data_plist = data_root / "Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist"
            self.assertTrue(link_path.is_symlink())
            self.assertEqual(os.readlink(link_path), "/Library/Application Support/Muyu/libexec/piano-lw-quiet")
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(data_plist.read_bytes(), LW_PLIST.read_bytes())

            calls = log_path.read_text(encoding="utf-8").splitlines()
            self.assertIn("enable system/com.unixnu.piano-lw-quiet", calls)
            self.assertIn(f"bootstrap system {data_plist}", calls)

            # Second run must be idempotent and not bootstrap again.
            log_path.write_text("", encoding="utf-8")
            subprocess.run(["/bin/sh", str(PROJECT_LINKS)], env=env, check=True, capture_output=True)
            calls2 = log_path.read_text(encoding="utf-8").splitlines()
            self.assertNotIn(f"bootstrap system {data_plist}", calls2)

    def test_project_links_skips_when_system_plist_present(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sys_root = root / "sys"
            data_root = root / "data"
            bin_dir = root / "bin"
            bin_dir.mkdir(parents=True)
            log_path = root / "launchctl.log"

            fake_launchctl = bin_dir / "launchctl"
            fake_launchctl.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{log_path}"\nexit 0\n')
            fake_launchctl.chmod(0o755)

            sys_plist = sys_root / "System/Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist"
            overlay_plist = (
                sys_root / "Library/Application Support/Muyu/LaunchDaemons/com.unixnu.piano-lw-quiet.plist"
            )
            sys_plist.parent.mkdir(parents=True, exist_ok=True)
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(LW_PLIST, sys_plist)
            shutil.copy2(LW_PLIST, overlay_plist)

            disabled_list = root / "disabled-jobs"
            disabled_list.write_text("# empty\n", encoding="utf-8")
            (data_root / "private/var/db").mkdir(parents=True, exist_ok=True)
            (data_root / "private/var/db/.muyu-ssh-bootstrapped").write_text("1\n", encoding="utf-8")
            (data_root / "private/var/db/.muyu-erhai-defaults-v1").write_text("1\n", encoding="utf-8")

            env = {
                **os.environ,
                "MUYU_SYS_ROOT": str(sys_root),
                "MUYU_DATA_ROOT": str(data_root),
                "MUYU_STATE_DIR": str(data_root / "private/var/db"),
                "MUYU_DISABLED_JOBS": str(disabled_list),
                "MUYU_LAUNCHCTL": str(fake_launchctl),
                "MUYU_SSH_MARKER": str(data_root / "private/var/db/.muyu-ssh-bootstrapped"),
                "MUYU_ERHAI_DEFAULTS_MARKER": str(data_root / "private/var/db/.muyu-erhai-defaults-v1"),
            }
            subprocess.run(["/bin/sh", str(PROJECT_LINKS)], env=env, check=True, capture_output=True)

            data_plist = data_root / "Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist"
            self.assertFalse(data_plist.exists(), "must not duplicate System/Library/LaunchDaemons plist")

    def _run_stubbed_lw_quiet(
        self,
        *,
        console_users: list[str],
        audiomxd_pid: str,
        initial_ps_state: str,
        boot_args: str = "",
    ) -> tuple[list[str], list[str], int]:
        """Run a path-rewritten copy of lw-quiet.sh for len(console_users) iterations."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bin_dir = root / "bin"
            bin_dir.mkdir()
            kill_log = root / "kill.log"
            logger_log = root / "logger.log"
            iter_file = root / "iter"
            state_file = root / "ps_state"
            users_file = root / "users"
            iter_file.write_text("0\n", encoding="utf-8")
            state_file.write_text(initial_ps_state + "\n", encoding="utf-8")
            users_file.write_text("\n".join(console_users) + "\n", encoding="utf-8")

            def make_stub(name: str, body: str) -> Path:
                p = bin_dir / name
                p.write_text("#!/bin/sh\n" + body, encoding="utf-8")
                p.chmod(0o755)
                return p

            make_stub("sysctl", f'printf "%s\\n" "{boot_args}"\n')
            make_stub(
                "stat",
                f'n=$(cat "{iter_file}")\n'
                f'n=$((n + 1))\n'
                f'printf "%s\\n" "$n" > "{iter_file}"\n'
                f'sed -n "${{n}}p" "{users_file}"\n',
            )
            make_stub("pgrep", f'[ -n "{audiomxd_pid}" ] && printf "%s\\n" "{audiomxd_pid}"\n')
            make_stub("ps", f'cat "{state_file}"\n')
            make_stub(
                "kill",
                f'printf "%s\\n" "$*" >> "{kill_log}"\n'
                f'if [ "$1" = "-STOP" ]; then printf "Ts\\n" > "{state_file}"; fi\n'
                f'if [ "$1" = "-CONT" ]; then printf "Ss\\n" > "{state_file}"; fi\n'
                "exit 0\n",
            )
            make_stub("logger", f'printf "%s\\n" "$*" >> "{logger_log}"\n')
            max_iters = len(console_users)
            make_stub(
                "sleep",
                f'n=$(cat "{iter_file}")\n'
                f'if [ "$n" -ge "{max_iters}" ]; then exit 99; fi\n'
                "exit 0\n",
            )

            script_text = LW_SCRIPT.read_text(encoding="utf-8")
            for orig, repl in (
                ("/usr/sbin/sysctl", str(bin_dir / "sysctl")),
                ("/usr/bin/stat", str(bin_dir / "stat")),
                ("/usr/bin/pgrep", str(bin_dir / "pgrep")),
                ("/bin/ps", str(bin_dir / "ps")),
                ("/bin/kill", str(bin_dir / "kill")),
                ("/usr/bin/logger", str(bin_dir / "logger")),
                ("/bin/sleep 2", f'"{bin_dir / "sleep"}" 2 || exit 0'),
            ):
                self.assertIn(orig, script_text)
                script_text = script_text.replace(orig, repl)
            test_script = root / "lw-quiet-test.sh"
            test_script.write_text(script_text, encoding="utf-8")
            test_script.chmod(0o755)

            res = subprocess.run(["/bin/sh", str(test_script)], capture_output=True, text=True)
            kills = kill_log.read_text(encoding="utf-8").splitlines() if kill_log.exists() else []
            logs = logger_log.read_text(encoding="utf-8").splitlines() if logger_log.exists() else []
            return kills, logs, res.returncode

    def test_lw_quiet_restart_recovery_resumes_stopped_audiomxd(self) -> None:
        # Simulate lw-quiet.sh killed/restarted after stopping audiomxd (stopped="" in memory)
        # while a console user is logged in and audiomxd is still in T (stopped) state.
        kills, logs, rc = self._run_stubbed_lw_quiet(
            console_users=["alice", "alice"],
            audiomxd_pid="4242",
            initial_ps_state="Ts",
        )
        self.assertEqual(rc, 0)
        self.assertEqual(kills, ["-CONT 4242"])
        self.assertTrue(any("continued after restart" in ln and "4242" in ln for ln in logs), logs)

        # When audiomxd is already running (Ss) under a logged-in user, do not send spurious SIGCONT.
        kills_s, logs_s, rc_s = self._run_stubbed_lw_quiet(
            console_users=["alice"],
            audiomxd_pid="4242",
            initial_ps_state="Ss",
        )
        self.assertEqual(rc_s, 0)
        self.assertEqual(kills_s, [])
        self.assertEqual(logs_s, [])

        # Normal login-window -> login flow stops then resumes once (no duplicate SIGCONT).
        kills_n, _logs_n, rc_n = self._run_stubbed_lw_quiet(
            console_users=["root", "alice"],
            audiomxd_pid="4242",
            initial_ps_state="Ss",
        )
        self.assertEqual(rc_n, 0)
        self.assertEqual(kills_n, ["-STOP 4242", "-CONT 4242"])


if __name__ == "__main__":
    unittest.main()
