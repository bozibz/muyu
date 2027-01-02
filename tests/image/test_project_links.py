#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for image/bringup/project-links.sh, org.muyu.project-links.plist, and B7 overlay hardening."""
from __future__ import annotations

import hashlib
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
SCRIPT = REPO_ROOT / "image" / "bringup" / "project-links.sh"
PLIST = REPO_ROOT / "image" / "bringup" / "org.muyu.project-links.plist"
SPOTLIGHT_PLIST = REPO_ROOT / "image" / "bringup" / "org.unixnu.spotlight-off.plist"
NVRAM_PERSIST_PLIST = REPO_ROOT / "image" / "bringup" / "org.muyu.nvram-persist.plist"
STATE_WATCH_PLIST = REPO_ROOT / "image" / "bringup" / "org.muyu.state-watch.plist"
NPUD_PLIST = REPO_ROOT / "userland" / "cdsp-npu" / "org.muyu.npud.plist"
WIFI_SUPPLICANT_PLIST = (
    REPO_ROOT / "userland" / "wifi-services" / "piano-wifi-supplicant" / "org.muyu.piano-wifi-supplicant.plist"
)
DISABLED_JOBS = REPO_ROOT / "image" / "disabled-jobs"
ROTATE_PLIST = REPO_ROOT / "userland" / "rotationsync" / "org.muyu.rotate.plist"
LEGACY_REENABLE_SYSTEM_CALLS = [
    "enable system/com.apple.PerfPowerServices",
    "enable system/com.apple.PerfPowerServicesExtended",
    "enable system/com.apple.powerlogHelperd",
]


def _make_fake_launchctl(
    bin_dir: Path,
    log_path: Path,
    *,
    fail_on: str = "",
    gui_session_up: bool = True,
    print_states: dict[str, str] | None = None,
) -> Path:
    exe = bin_dir / "launchctl"
    state_cases = []
    for target, output in (print_states or {}).items():
        escaped = output.replace("'", "'\\''")
        state_cases.append(f"  '{target}') printf '%s\\n' '{escaped}'; exit 0 ;;")
    state_block = "\n".join(state_cases)
    gui_rc = "0" if gui_session_up else "113"
    exe.write_text(
        "#!/bin/sh\n"
        f'printf "%s\\n" "$*" >> "{log_path}"\n'
        'if [ "$1" = "print" ]; then\n'
        '  case "$2" in\n'
        f"{state_block}\n"
        f'    gui/[0-9]*) exit {gui_rc} ;;\n'
        "    *) exit 113 ;;\n"
        "  esac\n"
        "fi\n"
        f'if [ -n "{fail_on}" ] && [ "$2" = "{fail_on}" ]; then exit 42; fi\n'
        "exit 0\n"
    )
    exe.chmod(0o755)
    return exe


class ProjectLinksTests(unittest.TestCase):
    def test_script_syntax_and_safe_bootout_guards(self) -> None:
        subprocess.run(["/bin/sh", "-n", str(SCRIPT)], check=True)
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertNotIn("/Users/", text)
        code_lines = [
            line for line in text.splitlines()
            if not line.lstrip().startswith("#")
        ]
        code_body = "\n".join(code_lines)
        self.assertNotIn("kickstart", code_body)
        # Safe bootout must explicitly protect watchdogd and running jobs.
        self.assertIn("system/com.apple.watchdogd", code_body)
        self.assertIn('*"state = running"*', code_body)
        self.assertIn("bootout", code_body)

    def test_plists_valid_and_match_overlay_paths(self) -> None:
        for plist_path in (PLIST, SPOTLIGHT_PLIST):
            if shutil.which("plutil"):
                subprocess.run(["plutil", "-lint", str(plist_path)], check=True, capture_output=True)
        data = plistlib.loads(PLIST.read_bytes())
        self.assertEqual(data["Label"], "org.muyu.project-links")
        self.assertEqual(
            data["ProgramArguments"],
            ["/bin/sh", "/Library/Application Support/Muyu/bin/project-links.sh"],
        )
        self.assertTrue(data["RunAtLoad"])
        self.assertTrue(data["LaunchOnlyOnce"])

        sp = plistlib.loads(SPOTLIGHT_PLIST.read_bytes())
        self.assertEqual(sp["Label"], "org.unixnu.spotlight-off")
        self.assertTrue(sp["RunAtLoad"])
        self.assertTrue(sp["LaunchOnlyOnce"])
        self.assertIn(".unixnu-spotlight-enable", sp["ProgramArguments"][2])
        self.assertIn("/usr/bin/mdutil -a -i off", sp["ProgramArguments"][2])

    def test_disabled_jobs_policy_b7(self) -> None:
        entries = [
            line.split("#", 1)[0].strip()
            for line in DISABLED_JOBS.read_text().splitlines()
        ]
        entries = [e for e in entries if e]
        # Must remain enabled:
        for kept in (
            "com.apple.PerfPowerServices",
            "com.apple.PerfPowerServicesExtended",
            "com.apple.powerlogHelperd",
            "gui/com.apple.campo",
        ):
            self.assertNotIn(kept, entries)
        # Must be disabled (erhai parity + Z53 B7 CPU storm suppression + z83c cryptexd crash-loop fix):
        for required in (
            "com.apple.watchdogd",
            "com.apple.mobileactivationd",
            "com.apple.prngseedd",
            "com.apple.security.xprotectd",
            "com.apple.endpointsecurity.endpointsecurityd",
            "com.apple.security.cryptexd",
            "com.apple.modelcatalogd",
            "com.apple.spindump",
            "gui/com.apple.ModelCatalogAgent",
            "gui/com.apple.SoftwareUpdateNotificationManager",
            "gui/com.apple.mediaanalysisd",
            "gui/com.apple.photoanalysisd",
            "gui/com.apple.photolibraryd",
            "gui/com.apple.passd",
            "gui/com.apple.routined",
        ):
            self.assertIn(required, entries)

    def _run(
        self,
        src: Path,
        state_dir: Path,
        launchctl: Path,
        *,
        gui_uids: str = "501",
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        sandbox_root = state_dir.parent / "_sandbox"
        ssh_marker = sandbox_root / ".muyu-ssh-bootstrapped"
        sandbox_root.mkdir(parents=True, exist_ok=True)
        ssh_marker.write_text("")
        env = dict(os.environ)
        env["MUYU_DISABLED_JOBS_STATE_DIR"] = str(state_dir)
        env["MUYU_LAUNCHCTL"] = str(launchctl)
        env["MUYU_GUI_UIDS"] = gui_uids
        env["MUYU_SYS_ROOT"] = str(sandbox_root / "sys")
        env["MUYU_DATA_ROOT"] = str(sandbox_root / "data")
        env["MUYU_SSH_MARKER"] = str(ssh_marker)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            ["/bin/sh", str(SCRIPT), str(src)],
            env=env,
            capture_output=True,
            text=True,
        )

    def test_first_apply_idempotency_comment_edit_and_incremental_sync(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log, gui_session_up=True)

            # 1) First apply on real image/disabled-jobs
            res = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res.returncode, 0, res.stderr)
            calls = [ln for ln in log.read_text().splitlines() if ln]
            disable_calls = [c for c in calls if c.startswith("disable ")]
            for expected in (
                "disable system/com.apple.watchdogd",
                "disable system/com.apple.mobileactivationd",
                "disable system/com.apple.prngseedd",
                "disable system/com.apple.security.xprotectd",
                "disable system/com.apple.endpointsecurity.endpointsecurityd",
                "disable system/com.apple.security.cryptexd",
                "disable system/com.apple.modelcatalogd",
                "disable system/com.apple.spindump",
                "disable gui/501/com.apple.ModelCatalogAgent",
                "disable gui/501/com.apple.SoftwareUpdateNotificationManager",
                "disable gui/501/com.apple.mediaanalysisd",
                "disable gui/501/com.apple.photoanalysisd",
                "disable gui/501/com.apple.photolibraryd",
                "disable gui/501/com.apple.passd",
                "disable gui/501/com.apple.routined",
                "disable system/com.apple.AppSSODaemon",
            ):
                self.assertIn(expected, disable_calls)
            self.assertNotIn("enable system/com.apple.security.cryptexd", calls)
            self.assertEqual(len(disable_calls), 16)
            for c in calls:
                self.assertNotIn("bootout", c)

            # On macOS, disabled.501.plist is populated directly via PlistBuddy.
            if Path("/usr/libexec/PlistBuddy").is_file():
                d501 = root / "_sandbox/data/private/var/db/com.apple.xpc.launchd/disabled.501.plist"
                self.assertTrue(d501.is_file())
                parsed = plistlib.loads(d501.read_bytes())
                self.assertIs(parsed["com.apple.ModelCatalogAgent"], True)
                self.assertIs(parsed["com.apple.mediaanalysisd"], True)
                self.assertIs(parsed["com.apple.photoanalysisd"], True)
                self.assertIs(parsed["com.apple.SoftwareUpdateNotificationManager"], True)

            # Verify recorded hash matches SHA-256 of source.
            expected_hash = hashlib.sha256(DISABLED_JOBS.read_bytes()).hexdigest()
            self.assertEqual(
                (state_dir / "muyu-disabled-jobs.sha256").read_text().strip(),
                expected_hash,
            )

            # 2) Second run with unchanged file -> only unconditional legacy system re-enables, zero disable/incremental calls
            log.write_text("")
            res2 = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)
            self.assertEqual(res2.stderr, "")

            # 3) Comment/blank/CRLF-only edit -> hash updates, only unconditional legacy system re-enables
            custom = root / "disabled-jobs"
            custom.write_bytes(
                b"\r\n# leading comment\r\n"
                + DISABLED_JOBS.read_text().replace("\n", "\r\n").encode()
                + b"\r\n   # trailing comment\r\n\r\n"
            )
            log.write_text("")
            res3 = self._run(custom, state_dir, lctl)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)
            self.assertEqual(
                (state_dir / "muyu-disabled-jobs.sha256").read_text().strip(),
                hashlib.sha256(custom.read_bytes()).hexdigest(),
            )

            # 4) Incremental add + remove + invalid line
            custom.write_text(
                "com.apple.watchdogd  # keep\n"
                "com.apple.mobileactivationd\n"
                "com.apple.prngseedd\n"
                "com.example.newdaemon # newly added\n"
                "bad job;rm -rf /\n"
                "gui/bad;label\n"
                "\n"
            )
            log.write_text("")
            res4 = self._run(custom, state_dir, lctl)
            self.assertEqual(res4.returncode, 0, res4.stderr)
            calls4 = [
                ln for ln in log.read_text().splitlines()
                if ln.startswith(("disable ", "enable "))
            ]
            self.assertEqual(
                calls4,
                LEGACY_REENABLE_SYSTEM_CALLS
                + [
                    "disable system/com.example.newdaemon",
                    "enable system/com.apple.AppSSODaemon",
                    "enable system/com.apple.endpointsecurity.endpointsecurityd",
                    "enable system/com.apple.modelcatalogd",
                    "enable system/com.apple.security.cryptexd",
                    "enable system/com.apple.security.xprotectd",
                    "enable system/com.apple.spindump",
                    "enable gui/501/com.apple.ModelCatalogAgent",
                    "enable gui/501/com.apple.SoftwareUpdateNotificationManager",
                    "enable gui/501/com.apple.mediaanalysisd",
                    "enable gui/501/com.apple.passd",
                    "enable gui/501/com.apple.photoanalysisd",
                    "enable gui/501/com.apple.photolibraryd",
                    "enable gui/501/com.apple.routined",
                ],
            )
            if Path("/usr/libexec/PlistBuddy").is_file():
                d501 = root / "_sandbox/data/private/var/db/com.apple.xpc.launchd/disabled.501.plist"
                parsed = plistlib.loads(d501.read_bytes())
                self.assertIs(parsed["com.apple.ModelCatalogAgent"], False)
                self.assertIs(parsed["com.apple.mediaanalysisd"], False)

    @unittest.skipUnless(Path("/usr/libexec/PlistBuddy").is_file(), "requires macOS PlistBuddy")
    def test_early_boot_gui_session_absent_writes_disabled_plist_and_succeeds(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            # Early boot: gui/501 session does not exist yet (launchctl print gui/501 -> 113).
            lctl = _make_fake_launchctl(root, log, gui_session_up=False)

            res = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue((state_dir / "muyu-disabled-jobs.sha256").is_file())
            applied = (state_dir / "muyu-disabled-jobs").read_text().splitlines()
            self.assertIn("gui/com.apple.mediaanalysisd", applied)
            self.assertIn("gui/com.apple.photolibraryd", applied)
            self.assertIn("gui/com.apple.passd", applied)
            self.assertIn("gui/com.apple.routined", applied)
            self.assertIn("gui/com.apple.ModelCatalogAgent", applied)
            self.assertIn("com.apple.security.cryptexd", applied)
            self.assertEqual(len(applied), 16)

            # Should NOT call `launchctl disable gui/501/...` when session is down;
            # instead disabled.501.plist is updated directly on disk via PlistBuddy.
            calls = log.read_text().splitlines()
            self.assertFalse(any(c.startswith("disable gui/501/") for c in calls), calls)
            d501 = root / "_sandbox/data/private/var/db/com.apple.xpc.launchd/disabled.501.plist"
            self.assertTrue(d501.is_file())
            parsed = plistlib.loads(d501.read_bytes())
            self.assertIs(parsed["com.apple.mediaanalysisd"], True)
            self.assertIs(parsed["com.apple.photoanalysisd"], True)
            self.assertIs(parsed["com.apple.ModelCatalogAgent"], True)
            self.assertIs(parsed["com.apple.SoftwareUpdateNotificationManager"], True)

    def test_bootout_only_non_running_and_never_watchdogd(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(
                root,
                log,
                gui_session_up=True,
                print_states={
                    "system/com.apple.watchdogd": "state = waiting",
                    "system/com.apple.spindump": "state = waiting",
                    "system/com.apple.prngseedd": "state = running",
                    "gui/501/com.apple.mediaanalysisd": "state = waiting",
                    "gui/501/com.apple.photoanalysisd": "state = running",
                },
            )
            src = root / "jobs"
            src.write_text(
                "com.apple.watchdogd\n"
                "com.apple.spindump\n"
                "com.apple.prngseedd\n"
                "gui/com.apple.mediaanalysisd\n"
                "gui/com.apple.photoanalysisd\n"
            )
            res = self._run(src, state_dir, lctl)
            self.assertEqual(res.returncode, 0, res.stderr)
            bootouts = [ln for ln in log.read_text().splitlines() if ln.startswith("bootout ")]
            self.assertIn("bootout system/com.apple.spindump", bootouts)
            self.assertIn("bootout gui/501/com.apple.mediaanalysisd", bootouts)
            self.assertNotIn("bootout system/com.apple.watchdogd", bootouts)
            self.assertNotIn("bootout system/com.apple.prngseedd", bootouts)
            self.assertNotIn("bootout gui/501/com.apple.photoanalysisd", bootouts)

    def test_missing_source_and_launchctl_failure_no_hash_commit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log, fail_on="system/com.apple.prngseedd")

            # Missing source exits cleanly after unconditional legacy system re-enables (zero disables).
            res_missing = self._run(root / "does-not-exist", state_dir, lctl)
            self.assertEqual(res_missing.returncode, 0)
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)

            # Failure commits actually-applied entries to STATE, omits failed entry,
            # and does NOT advance STATE_HASH so next boot retries the failed entry.
            src = root / "jobs"
            src.write_text("com.apple.prngseedd\ncom.apple.mobileactivationd")
            res_fail = self._run(src, state_dir, lctl)
            self.assertNotEqual(res_fail.returncode, 0)
            self.assertFalse((state_dir / "muyu-disabled-jobs.sha256").exists())
            self.assertEqual(
                (state_dir / "muyu-disabled-jobs").read_text().splitlines(),
                ["com.apple.mobileactivationd"],
            )

    def test_gui_failure_without_plistbuddy_preserves_system_state_and_retries(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl_fail = _make_fake_launchctl(
                root, log, fail_on="gui/501/com.apple.ModelCatalogAgent", gui_session_up=False
            )
            no_pb = {"MUYU_PLISTBUDDY": str(root / "no-plistbuddy")}

            # Without PlistBuddy, gui/501 fails, all 7 system/* jobs succeed and are committed to STATE.
            res1 = self._run(DISABLED_JOBS, state_dir, lctl_fail, extra_env=no_pb)
            self.assertNotEqual(res1.returncode, 0)
            self.assertFalse((state_dir / "muyu-disabled-jobs.sha256").exists())
            applied = (state_dir / "muyu-disabled-jobs").read_text().splitlines()
            for sys_job in (
                "com.apple.watchdogd",
                "com.apple.mobileactivationd",
                "com.apple.prngseedd",
                "com.apple.security.xprotectd",
                "com.apple.endpointsecurity.endpointsecurityd",
                "com.apple.modelcatalogd",
                "com.apple.spindump",
            ):
                self.assertIn(sys_job, applied)
            self.assertNotIn("gui/com.apple.ModelCatalogAgent", applied)

            # Retry once gui/501 is available: only the missing gui job is applied, then STATE_HASH commits.
            log.write_text("")
            lctl_ok = _make_fake_launchctl(root, log, gui_session_up=True)
            res2 = self._run(DISABLED_JOBS, state_dir, lctl_ok, extra_env=no_pb)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertIn("disable gui/501/com.apple.ModelCatalogAgent", log.read_text().splitlines())
            self.assertEqual(
                (state_dir / "muyu-disabled-jobs.sha256").read_text().strip(),
                hashlib.sha256(DISABLED_JOBS.read_bytes()).hexdigest(),
            )

    def test_erhai_runtime_defaults_and_spotlight_off_wiring(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sandbox_data = root / "_sandbox/data"
            sandbox_sys = root / "_sandbox/sys"
            (sandbox_data / "private/var/db").mkdir(parents=True)
            (sandbox_data / "private/var/db/.AppleSetupDone").write_text("")

            # Stage org.unixnu.spotlight-off.plist in overlay.
            sp_overlay = sandbox_sys / "Library/Application Support/Muyu/LaunchDaemons/org.unixnu.spotlight-off.plist"
            sp_overlay.parent.mkdir(parents=True)
            sp_overlay.write_bytes(SPOTLIGHT_PLIST.read_bytes())

            lctl_log = root / "lctl.log"
            lctl_log.write_text("")
            chflags_log = root / "chflags.log"
            chflags_log.write_text("")
            dscl_log = root / "dscl.log"
            dscl_log.write_text("")
            defaults_log = root / "defaults.log"
            defaults_log.write_text("")

            lctl = _make_fake_launchctl(root, lctl_log)
            chflags = root / "chflags"
            chflags.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{chflags_log}"\nexit 0\n')
            chflags.chmod(0o755)
            dscl = root / "dscl"
            dscl.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "$*" >> "{dscl_log}"\n'
                'if [ "$2" = "-search" ]; then printf "muyu\\t\\tUniqueID = (\\n\\t501\\n)\\n"; exit 0; fi\n'
                'if [ "$2" = "-read" ]; then printf "AuthenticationAuthority: ;ShadowHash; ;DisabledTags;SecureToken\\n"; exit 0; fi\n'
                "exit 0\n"
            )
            dscl.chmod(0o755)
            defaults = root / "defaults"
            defaults.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "$*" >> "{defaults_log}"\n'
                'if [ "$1" = "read" ]; then exit 1; fi\n'
                "exit 0\n"
            )
            defaults.chmod(0o755)

            empty_jobs = root / "empty"
            empty_jobs.write_text("")
            res = self._run(
                empty_jobs,
                state_dir,
                lctl,
                extra_env={
                    "MUYU_CHFLAGS": str(chflags),
                    "MUYU_DSCL": str(dscl),
                    "MUYU_DEFAULTS": str(defaults),
                },
            )
            self.assertEqual(res.returncode, 0, res.stderr)

            # 1. SkipBluetoothAutomaticFirmwareUpdate created.
            bt_skip = sandbox_data / "private/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate"
            self.assertTrue(bt_skip.is_file())

            # 2. SetupAssistant.managed.plist written (valid plist) + chflags uchg invoked.
            setup_plist = sandbox_data / "Library/Managed Preferences/com.apple.SetupAssistant.managed.plist"
            self.assertTrue(setup_plist.is_file())
            if shutil.which("plutil"):
                subprocess.run(["plutil", "-lint", str(setup_plist)], check=True, capture_output=True)
            self.assertEqual(plistlib.loads(setup_plist.read_bytes()), {"SkipSetupItems": ["All"]})
            self.assertEqual(chflags_log.read_text().splitlines(), [f"uchg {setup_plist}"])

            # 3. SecureToken DisabledTags removed via dscl.
            self.assertTrue(
                any("-delete" in ln and ";DisabledTags;SecureToken" in ln for ln in dscl_log.read_text().splitlines())
            )

            # 4. Defaults written for BT GATT MTU 512, ScreenSharing, AirPlay 4:2:0 / mirroring, AirDrop.
            def_lines = defaults_log.read_text().splitlines()
            self.assertTrue(any("com.apple.MobileBluetooth.debug GATT -dict-add MTU -int 512" in ln for ln in def_lines))
            self.assertTrue(any("preventHighPerformanceConnections -bool true" in ln for ln in def_lines))
            self.assertTrue(any("com.apple.airplay senderSupports4k60444 -int 0" in ln for ln in def_lines))
            self.assertTrue(any("com.apple.airplay AVConferenceBasedScreenMirroring -int 0" in ln for ln in def_lines))
            self.assertTrue(any("com.apple.coremedia wirelessdisplay_encoder_codec_type -string avc1" in ln for ln in def_lines))
            self.assertTrue(any("PINPairingAirDrop -bool false" in ln for ln in def_lines))

            # 5. org.unixnu.spotlight-off.plist installed & bootstrapped.
            sp_data = sandbox_data / "Library/LaunchDaemons/org.unixnu.spotlight-off.plist"
            self.assertTrue(sp_data.is_file())
            self.assertEqual(stat.S_IMODE(sp_data.stat().st_mode), 0o644)
            self.assertEqual(sp_data.read_bytes(), SPOTLIGHT_PLIST.read_bytes())
            lctl_lines = lctl_log.read_text().splitlines()
            self.assertIn("enable system/org.unixnu.spotlight-off", lctl_lines)
            self.assertIn(f"bootstrap system {sp_data}", lctl_lines)

            # 6. Second run is idempotent on SetupAssistant (no second chflags) & BT skip.
            chflags_log.write_text("")
            res2 = self._run(
                empty_jobs,
                state_dir,
                lctl,
                extra_env={"MUYU_CHFLAGS": str(chflags)},
            )
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual(chflags_log.read_text(), "")

    def test_wire_display_override_idempotent(self) -> None:
        override_src = REPO_ROOT / "drivers/soc/display/NativeGopDisplay/overrides/DisplayVendorID-610/DisplayProductID-8635"
        self.assertTrue(override_src.is_file())
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "sys"
            data_root = root / "data"
            staged = sys_root / "Library/Application Support/Muyu/share/Displays/DisplayVendorID-610/DisplayProductID-8635"
            staged.parent.mkdir(parents=True, exist_ok=True)
            staged.write_bytes(override_src.read_bytes())
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_SYS_ROOT": str(sys_root),
                "MUYU_DATA_ROOT": str(data_root),
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            res = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res.returncode, 0, res.stderr)
            dst = data_root / "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8635"
            self.assertTrue(dst.is_file())
            self.assertEqual(stat.S_IMODE(dst.stat().st_mode), 0o644)
            self.assertEqual(dst.read_bytes(), override_src.read_bytes())
            # Second run is idempotent (no re-install message).
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("installed", res2.stderr)

    def test_no_trailing_newline_is_not_dropped(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            src = root / "jobs-no-eol"
            src.write_bytes(b"com.apple.prngseedd\ncom.apple.mobileactivationd")
            res = self._run(src, state_dir, lctl)
            self.assertEqual(res.returncode, 0, res.stderr)
            disable_calls = [ln for ln in log.read_text().splitlines() if ln.startswith("disable ")]
            self.assertEqual(
                disable_calls,
                [
                    "disable system/com.apple.mobileactivationd",
                    "disable system/com.apple.prngseedd",
                ],
            )

    def test_gui_quiet_agent_installed_valid_xml_and_disables_bootouts_gui_jobs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log, gui_session_up=False)

            res = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res.returncode, 0, res.stderr)

            agent_plist = root / "_sandbox/data/Library/LaunchAgents/org.muyu.gui-quiet.plist"
            self.assertTrue(agent_plist.is_file())
            self.assertFalse(agent_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(agent_plist.stat().st_mode), 0o644)
            if shutil.which("plutil"):
                subprocess.run(["plutil", "-lint", str(agent_plist)], check=True, capture_output=True)

            parsed = plistlib.loads(agent_plist.read_bytes())
            self.assertEqual(parsed["Label"], "org.muyu.gui-quiet")
            self.assertTrue(parsed["RunAtLoad"])
            self.assertEqual(parsed["LimitLoadToSessionType"], "Aqua")
            self.assertEqual(parsed["ProgramArguments"][:2], ["/bin/sh", "-c"])

            # Belt-and-suspenders: early-boot disabled.501.plist setup is still preserved.
            if Path("/usr/libexec/PlistBuddy").is_file():
                d501 = root / "_sandbox/data/private/var/db/com.apple.xpc.launchd/disabled.501.plist"
                self.assertTrue(d501.is_file())
                self.assertIs(plistlib.loads(d501.read_bytes())["com.apple.mediaanalysisd"], True)

            # Second run is idempotent (no re-install message).
            res2 = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("org.muyu.gui-quiet.plist", res2.stderr)

            # Execute the generated LaunchAgent's ProgramArguments in a live Aqua uid=501 sandbox
            # against the real image/disabled-jobs file.
            gui_log = root / "gui-agent.log"
            gui_log.write_text("")
            gui_bin = root / "gui_bin"
            gui_bin.mkdir()
            gui_lctl = _make_fake_launchctl(gui_bin, gui_log, gui_session_up=True)
            agent_env = dict(os.environ)
            agent_env["MUYU_LAUNCHCTL"] = str(gui_lctl)
            agent_env["MUYU_GUI_QUIET_UID"] = "501"
            agent_env["MUYU_DISABLED_JOBS_SRC"] = str(DISABLED_JOBS)
            run_agent = subprocess.run(
                parsed["ProgramArguments"],
                env=agent_env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(run_agent.returncode, 0, run_agent.stderr)
            agent_calls = gui_log.read_text().splitlines()
            for label in (
                "com.apple.mediaanalysisd",
                "com.apple.photoanalysisd",
                "com.apple.ModelCatalogAgent",
                "com.apple.SoftwareUpdateNotificationManager",
            ):
                self.assertIn(f"disable gui/501/{label}", agent_calls)
                self.assertIn(f"bootout gui/501/{label}", agent_calls)
            for c in agent_calls:
                self.assertNotIn("system/", c)
                self.assertNotIn("watchdogd", c)
                self.assertNotIn("sshd", c)
                self.assertNotIn("WindowServer", c)

            # Fallback when disabled-jobs source is absent still disables/boots out mediaanalysisd & photoanalysisd.
            gui_log.write_text("")
            agent_env["MUYU_DISABLED_JOBS_SRC"] = str(root / "missing-disabled-jobs")
            run_fallback = subprocess.run(
                parsed["ProgramArguments"],
                env=agent_env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(run_fallback.returncode, 0, run_fallback.stderr)
            fb_calls = gui_log.read_text().splitlines()
            self.assertIn("disable gui/501/com.apple.mediaanalysisd", fb_calls)
            self.assertIn("bootout gui/501/com.apple.mediaanalysisd", fb_calls)
            self.assertIn("disable gui/501/com.apple.photoanalysisd", fb_calls)
            self.assertIn("bootout gui/501/com.apple.photoanalysisd", fb_calls)

            # Safety guard: even if a hostile/misconfigured file listed watchdogd/sshd/WindowServer,
            # the GUI agent must refuse to touch them.
            bad_jobs = root / "bad-gui-jobs"
            bad_jobs.write_text(
                "gui/com.apple.watchdogd\n"
                "gui/com.openssh.sshd\n"
                "gui/com.apple.WindowServer\n"
                "gui/com.apple.mediaanalysisd\n"
            )
            gui_log.write_text("")
            agent_env["MUYU_DISABLED_JOBS_SRC"] = str(bad_jobs)
            run_guard = subprocess.run(
                parsed["ProgramArguments"],
                env=agent_env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(run_guard.returncode, 0, run_guard.stderr)
            guard_calls = gui_log.read_text().splitlines()
            self.assertEqual(
                guard_calls,
                [
                    "disable gui/501/com.apple.mediaanalysisd",
                    "bootout gui/501/com.apple.mediaanalysisd",
                ],
            )

    def test_unconditional_reenable_legacy_system_services_without_previous_state(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log, gui_session_up=False)

            # 1) Fresh state (no $STATE / empty $previous): all 4 legacy system services are
            #    unconditionally re-enabled even though none appear in $previous.
            res1 = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            calls1 = log.read_text().splitlines()
            for expected in LEGACY_REENABLE_SYSTEM_CALLS:
                self.assertIn(expected, calls1)

            # 2) Upgrade boot where STATE_HASH already matches image/disabled-jobs:
            #    all 4 legacy system services MUST STILL be re-enabled before the hash early-exit!
            log.write_text("")
            res2 = self._run(DISABLED_JOBS, state_dir, lctl)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)

        # Cross-check: none of the 4 re-enabled services are in Sample.plist k27-deny-exec.
        sample = plistlib.loads((REPO_ROOT / "boards/muyu/Sample.plist").read_bytes())
        boot_args = sample["NVRAM"]["Add"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"]["boot-args"]
        for svc in ("PerfPowerServices", "PerfPowerServicesExtended", "powerlogHelperd"):
            self.assertNotIn(svc, boot_args)

    def test_wire_rotate_agent_symlinks_and_idempotence(self) -> None:
        self.assertTrue(ROTATE_PLIST.is_file())
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(ROTATE_PLIST)], check=True, capture_output=True)
        rotate_doc = plistlib.loads(ROTATE_PLIST.read_bytes())
        self.assertEqual(rotate_doc["Label"], "org.muyu.rotate")
        self.assertEqual(rotate_doc["ProgramArguments"][0], "/usr/local/libexec/muyu-rotate")

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "sys"
            data_root = root / "data"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_SYS_ROOT": str(sys_root),
                "MUYU_DATA_ROOT": str(data_root),
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }

            # 1) Guard: when overlay does NOT stage rotate files, no symlinks are created.
            res0 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            plist_link = data_root / "Library/LaunchAgents/org.muyu.rotate.plist"
            bin_link = data_root / "usr/local/libexec/muyu-rotate"
            self.assertFalse(plist_link.exists() or plist_link.is_symlink())
            self.assertFalse(bin_link.exists() or bin_link.is_symlink())

            # 2) Stage overlay files -> both symlinks created pointing to overlay targets.
            staged_plist = sys_root / "Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist"
            staged_plist.parent.mkdir(parents=True, exist_ok=True)
            staged_plist.write_bytes(ROTATE_PLIST.read_bytes())
            staged_plist.chmod(0o644)
            staged_bin = sys_root / "Library/Application Support/Muyu/libexec/muyu-rotate"
            staged_bin.parent.mkdir(parents=True, exist_ok=True)
            staged_bin.write_bytes(b"#!/bin/sh\nexit 0\n")
            staged_bin.chmod(0o755)

            res1 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertTrue(plist_link.is_symlink())
            self.assertEqual(
                os.readlink(plist_link),
                "/Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist",
            )
            self.assertTrue(bin_link.is_symlink())
            self.assertEqual(
                os.readlink(bin_link),
                "/Library/Application Support/Muyu/libexec/muyu-rotate",
            )

            # 3) Second run is a clean idempotent no-op (no re-link log).
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("linked", res2.stderr)

            # 4) Broken/wrong symlink target is self-healed on next run.
            plist_link.unlink()
            plist_link.symlink_to("/nonexistent/broken.plist")
            res3 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertEqual(
                os.readlink(plist_link),
                "/Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist",
            )

    def test_wire_video_service_fallback_skip_and_self_heal(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "sys"
            data_root = root / "data"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_SYS_ROOT": str(sys_root),
                "MUYU_DATA_ROOT": str(data_root),
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            link = data_root / "Library/Video/Plug-Ins/PianoVideoService.bundle"

            # 1) Guard: neither overlay location staged -> no symlink created.
            res0 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            self.assertFalse(link.exists() or link.is_symlink())

            # 2) Fallback staged under Library/Application Support/Muyu/Video/Plug-Ins -> link created.
            fallback_plist = (
                sys_root
                / "Library/Application Support/Muyu/Video/Plug-Ins/PianoVideoService.bundle/Contents/Info.plist"
            )
            fallback_plist.parent.mkdir(parents=True, exist_ok=True)
            fallback_plist.write_text("<plist/>", encoding="utf-8")
            res1 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertTrue(link.is_symlink())
            self.assertEqual(
                os.readlink(link),
                "/Library/Application Support/Muyu/Video/Plug-Ins/PianoVideoService.bundle",
            )

            # 3) Second run is idempotent (no re-link log).
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("linked", res2.stderr)

            # 4) Broken/wrong symlink is self-healed.
            link.unlink()
            link.symlink_to("/nonexistent/broken.bundle")
            res3 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertEqual(
                os.readlink(link),
                "/Library/Application Support/Muyu/Video/Plug-Ins/PianoVideoService.bundle",
            )

            # 5) When System/Library/Video/Plug-Ins already union-mounts the bundle,
            #    wire_video_service skips creating a duplicate fallback link.
            link.unlink()
            sys_plist = (
                sys_root / "System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/Info.plist"
            )
            sys_plist.parent.mkdir(parents=True, exist_ok=True)
            sys_plist.write_text("<plist/>", encoding="utf-8")
            res4 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res4.returncode, 0, res4.stderr)
            self.assertFalse(link.exists() or link.is_symlink())

    def test_airplay_420_fallback_writes_and_is_idempotent(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            lctl_log = root / "lctl.log"
            lctl_log.write_text("")
            defaults_log = root / "defaults.log"
            defaults_log.write_text("")
            airplay_state = root / "airplay_val"
            avc_state = root / "avc_val"
            wd_state = root / "wd_val"
            lctl = _make_fake_launchctl(root, lctl_log)
            defaults = root / "defaults"
            defaults.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "$*" >> "{defaults_log}"\n'
                'state=""\n'
                'case "$3" in\n'
                f'  senderSupports4k60444) state="{airplay_state}" ;;\n'
                f'  AVConferenceBasedScreenMirroring) state="{avc_state}" ;;\n'
                f'  wirelessdisplay_encoder_codec_type) state="{wd_state}" ;;\n'
                'esac\n'
                'if [ -n "$state" ] && [ "$1" = "read" ]; then\n'
                '  if [ -f "$state" ]; then cat "$state"; exit 0; fi\n'
                "  exit 1\n"
                "fi\n"
                'if [ -n "$state" ] && [ "$1" = "write" ]; then\n'
                '  printf "%s\\n" "$5" > "$state"\n'
                "  exit 0\n"
                "fi\n"
                'if [ "$1" = "read" ]; then exit 1; fi\n'
                "exit 0\n"
            )
            defaults.chmod(0o755)
            empty_jobs = root / "empty"
            empty_jobs.write_text("")
            env = {
                "MUYU_DEFAULTS": str(defaults),
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }

            def relevant_writes() -> list[str]:
                return [
                    ln for ln in defaults_log.read_text().splitlines()
                    if ln.startswith("write ")
                    and ("com.apple.airplay" in ln or "com.apple.coremedia" in ln)
                ]

            # 1) Missing keys -> writes all three AirPlay / mirroring defaults.
            res1 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            writes1 = relevant_writes()
            self.assertEqual(len(writes1), 3, writes1)
            self.assertTrue(any("com.apple.airplay senderSupports4k60444 -int 0" in w for w in writes1))
            self.assertTrue(any("com.apple.airplay AVConferenceBasedScreenMirroring -int 0" in w for w in writes1))
            self.assertTrue(any("com.apple.coremedia wirelessdisplay_encoder_codec_type -string avc1" in w for w in writes1))

            # 2) Keys already set -> idempotent no-op (zero writes).
            defaults_log.write_text("")
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual(relevant_writes(), [])

            # 3) Wrong values -> corrected back to 0 / 0 / avc1.
            airplay_state.write_text("1\n")
            avc_state.write_text("1\n")
            wd_state.write_text("hvc1\n")
            defaults_log.write_text("")
            res3 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            writes3 = relevant_writes()
            self.assertEqual(len(writes3), 3, writes3)
            self.assertTrue(any("com.apple.airplay senderSupports4k60444 -int 0" in w for w in writes3))
            self.assertTrue(any("com.apple.airplay AVConferenceBasedScreenMirroring -int 0" in w for w in writes3))
            self.assertTrue(any("com.apple.coremedia wirelessdisplay_encoder_codec_type -string avc1" in w for w in writes3))

    def test_daily_quiet_profile_safety_gate_and_cursor_default(self) -> None:
        profile_path = REPO_ROOT / "boards/muyu/profiles/daily-quiet.plist"
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(profile_path)], check=True, capture_output=True)
        doc = plistlib.loads(profile_path.read_bytes())
        guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
        boot_args = doc["NVRAM"]["Add"][guid]["boot-args"]
        perf_args = doc["Misc"]["Profiles"]["Performance"]["BootArgs"]
        delete_args = doc["NVRAM"]["Delete"][guid]
        tokens = boot_args.split()
        # Promoted to 24 h overnight ceiling (never 0, which pd-fix caps to 15 s).
        self.assertIn("piano-sleep-max=86400", tokens)
        self.assertNotIn("piano-sleep-max=45", tokens)
        # Anti-regression & quiet defaults preserved.
        for forbidden in (
            "-v",
            "native-gop-display-status=1",
            "piano-nvram-log=1",
            "piano-irq-spread=1",
            "piano-dpu-cursor=1",
        ):
            self.assertNotIn(forbidden, tokens)
        # muyu-gpu-gl=1 is now the promoted default (by omission; muyu-gpu-gl=0 rolls back).
        self.assertNotIn("muyu-gpu-gl=1", tokens)
        self.assertNotIn("boot-args:muyu-gpu-gl", delete_args)
        merged = f"{boot_args} {perf_args}"
        self.assertLessEqual(len(merged.encode("ascii")), 894)
        self.assertLessEqual(len(f"{merged} muyu-gpu-gl=0".encode("ascii")), 894)

    def test_wire_nvram_persist_installs_bootstraps_and_skips_sys_plist(self) -> None:
        self.assertTrue(NVRAM_PERSIST_PLIST.is_file())
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(NVRAM_PERSIST_PLIST)], check=True, capture_output=True)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "_sandbox/sys"
            data_root = root / "_sandbox/data"
            log = root / "calls.log"
            log.write_text("")
            lctl_unloaded = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            data_plist = data_root / "Library/LaunchDaemons/org.muyu.nvram-persist.plist"

            # 1) Guard: absent from overlay -> no Data plist, no nvram-persist launchctl calls.
            res0 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            self.assertFalse(data_plist.exists() or data_plist.is_symlink())
            self.assertFalse(any("nvram-persist" in ln for ln in log.read_text().splitlines()))

            # 2) Stage overlay plist (no system plist) -> copied 0644, enabled, and bootstrapped.
            overlay_plist = sys_root / "Library/Application Support/Muyu/LaunchDaemons/org.muyu.nvram-persist.plist"
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            overlay_plist.write_bytes(NVRAM_PERSIST_PLIST.read_bytes())
            log.write_text("")
            res1 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            self.assertEqual(data_plist.read_bytes(), NVRAM_PERSIST_PLIST.read_bytes())
            calls1 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.nvram-persist", calls1)
            self.assertIn(f"bootstrap system {data_plist}", calls1)

            # 3) Second run when already loaded & identical -> no reinstall, no bootstrap call.
            loaded_dir = root / "loaded_bin"
            loaded_dir.mkdir()
            lctl_loaded = _make_fake_launchctl(
                loaded_dir,
                log,
                print_states={"system/org.muyu.nvram-persist": "state = running"},
            )
            log.write_text("")
            res2 = self._run(empty_jobs, state_dir, lctl_loaded, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("org.muyu.nvram-persist.plist", res2.stderr)
            calls2 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.nvram-persist", calls2)
            self.assertFalse(any(c.startswith("bootstrap ") for c in calls2), calls2)

            # 4) Stale/symlink Data plist is replaced atomically with 0644 regular file.
            data_plist.unlink()
            data_plist.symlink_to("/nonexistent/nvram-persist.plist")
            log.write_text("")
            res3 = self._run(empty_jobs, state_dir, lctl_loaded, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            self.assertEqual(data_plist.read_bytes(), NVRAM_PERSIST_PLIST.read_bytes())

            # 5) System/Library/LaunchDaemons plist present -> skip Data copy and launchctl calls.
            data_plist.unlink()
            sys_plist = sys_root / "System/Library/LaunchDaemons/org.muyu.nvram-persist.plist"
            sys_plist.parent.mkdir(parents=True, exist_ok=True)
            sys_plist.write_bytes(NVRAM_PERSIST_PLIST.read_bytes())
            log.write_text("")
            res4 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res4.returncode, 0, res4.stderr)
            self.assertFalse(data_plist.exists() or data_plist.is_symlink())
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)

    def test_project_overlay_daily_driver_includes_nvram_persist(self) -> None:
        import importlib.util

        overlay_path = REPO_ROOT / "tools" / "project_overlay.py"
        spec = importlib.util.spec_from_file_location("project_overlay_nvram_persist", overlay_path)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        manifest = mod.build_daily_driver_overlay_manifest(
            Path("/artifacts/daily-driver"),
            pagesize=16384,
            build_id="z61a-nvram-persist",
        )
        self.assertIn("nvram-persist", manifest["components"])
        by_path = {e["path"]: e for e in manifest["entries"]}
        sh_path = "Library/Application Support/Muyu/bin/muyu-nvram-persist.sh"
        pl_path = "Library/Application Support/Muyu/LaunchDaemons/org.muyu.nvram-persist.plist"
        self.assertIn(sh_path, by_path)
        self.assertIn(pl_path, by_path)
        self.assertEqual(by_path[sh_path]["mode"], "0755")
        self.assertNotIn("codesign_pagesize", by_path[sh_path])
        self.assertEqual(by_path[pl_path]["mode"], "0644")
        self.assertNotIn("codesign_pagesize", by_path[pl_path])
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.nvram-persist.plist"],
            f"/{pl_path}",
        )

    def test_wire_state_watch_installs_bootstraps_and_skips_sys_plist(self) -> None:
        self.assertTrue(STATE_WATCH_PLIST.is_file())
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(STATE_WATCH_PLIST)], check=True, capture_output=True)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "_sandbox/sys"
            data_root = root / "_sandbox/data"
            log = root / "calls.log"
            log.write_text("")
            lctl_unloaded = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            data_plist = data_root / "Library/LaunchDaemons/org.muyu.state-watch.plist"

            # 1) Guard: absent from overlay -> no Data plist, no state-watch launchctl calls.
            res0 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            self.assertFalse(data_plist.exists() or data_plist.is_symlink())
            self.assertFalse(any("state-watch" in ln for ln in log.read_text().splitlines()))

            # 2) Stage overlay plist (no system plist) -> copied 0644, enabled, and bootstrapped.
            overlay_plist = sys_root / "Library/Application Support/Muyu/LaunchDaemons/org.muyu.state-watch.plist"
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            overlay_plist.write_bytes(STATE_WATCH_PLIST.read_bytes())
            log.write_text("")
            res1 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            self.assertEqual(data_plist.read_bytes(), STATE_WATCH_PLIST.read_bytes())
            calls1 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.state-watch", calls1)
            self.assertIn(f"bootstrap system {data_plist}", calls1)

            # 3) Second run when already loaded & identical -> no reinstall, no bootstrap call.
            loaded_dir = root / "loaded_bin"
            loaded_dir.mkdir()
            lctl_loaded = _make_fake_launchctl(
                loaded_dir,
                log,
                print_states={"system/org.muyu.state-watch": "state = running"},
            )
            log.write_text("")
            res2 = self._run(empty_jobs, state_dir, lctl_loaded, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("org.muyu.state-watch.plist", res2.stderr)
            calls2 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.state-watch", calls2)
            self.assertFalse(any(c.startswith("bootstrap ") for c in calls2), calls2)

            # 4) Stale/symlink Data plist is replaced atomically with 0644 regular file.
            data_plist.unlink()
            data_plist.symlink_to("/nonexistent/state-watch.plist")
            log.write_text("")
            res3 = self._run(empty_jobs, state_dir, lctl_loaded, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            self.assertEqual(data_plist.read_bytes(), STATE_WATCH_PLIST.read_bytes())

            # 5) System/Library/LaunchDaemons plist present -> skip Data copy and launchctl calls.
            data_plist.unlink()
            sys_plist = sys_root / "System/Library/LaunchDaemons/org.muyu.state-watch.plist"
            sys_plist.parent.mkdir(parents=True, exist_ok=True)
            sys_plist.write_bytes(STATE_WATCH_PLIST.read_bytes())
            log.write_text("")
            res4 = self._run(empty_jobs, state_dir, lctl_unloaded, extra_env=env)
            self.assertEqual(res4.returncode, 0, res4.stderr)
            self.assertFalse(data_plist.exists() or data_plist.is_symlink())
            self.assertEqual(log.read_text().splitlines(), LEGACY_REENABLE_SYSTEM_CALLS)

    def test_wire_npud_installs_and_bootstraps_only_when_binary_and_plist_are_staged(self) -> None:
        self.assertTrue(NPUD_PLIST.is_file())
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "_sandbox/sys"
            data_root = root / "_sandbox/data"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            overlay_plist = sys_root / "Library/Application Support/Muyu/LaunchDaemons/org.muyu.npud.plist"
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            overlay_plist.write_bytes(NPUD_PLIST.read_bytes())
            binary = sys_root / "Library/Application Support/Muyu/bin/muyu-npud"
            binary.parent.mkdir(parents=True, exist_ok=True)
            binary.write_bytes(b"#!/bin/sh\nexit 0\n")
            binary.chmod(0o755)
            data_plist = data_root / "Library/LaunchDaemons/org.muyu.npud.plist"

            res = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            calls = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.npud", calls)
            self.assertIn(f"bootstrap system {data_plist}", calls)

            data_plist.unlink()
            system_plist = sys_root / "System/Library/LaunchDaemons/org.muyu.npud.plist"
            system_plist.parent.mkdir(parents=True, exist_ok=True)
            system_plist.write_bytes(NPUD_PLIST.read_bytes())
            log.write_text("")
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertFalse(data_plist.exists() or data_plist.is_symlink())
            self.assertFalse(any("org.muyu.npud" in ln for ln in log.read_text().splitlines()))

    def test_wire_touch_keyboard_symlink_self_heal_and_broken_prune(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sys_root = root / "_sandbox/sys"
            data_root = root / "_sandbox/data"
            log = root / "calls.log"
            log.write_text("")
            lctl = _make_fake_launchctl(root, log)
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            env = {
                "MUYU_DEFAULTS": "/usr/bin/true",
                "MUYU_DSCL": "/usr/bin/true",
                "MUYU_CHFLAGS": "/usr/bin/true",
            }
            im_dir = data_root / "Library/Input Methods"
            link = im_dir / "MuyuTouchKeyboard.app"
            expected_target = "/Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app"

            # 1) Guard: absent from overlay -> no symlink created.
            res0 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            self.assertFalse(link.exists() or link.is_symlink())

            # 2) Broken Muyu symlink is pruned; non-Muyu broken symlink is preserved.
            im_dir.mkdir(parents=True, exist_ok=True)
            broken_muyu = im_dir / "OldMuyuIM.app"
            broken_muyu.symlink_to("/Library/Application Support/Muyu/Input Methods/OldMuyuIM.app")
            broken_other = im_dir / "ThirdPartyIM.app"
            broken_other.symlink_to("/opt/other/ThirdPartyIM.app")
            res1 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertFalse(broken_muyu.exists() or broken_muyu.is_symlink())
            self.assertTrue(broken_other.is_symlink())

            # 3) Stage MuyuTouchKeyboard.app in overlay -> symlink created.
            staged_info = (
                sys_root / "Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app/Contents/Info.plist"
            )
            staged_info.parent.mkdir(parents=True, exist_ok=True)
            staged_info.write_text("<plist/>", encoding="utf-8")
            res2 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertTrue(link.is_symlink())
            self.assertEqual(os.readlink(link), expected_target)
            self.assertTrue(broken_other.is_symlink())

            # 4) Second run is idempotent (valid Muyu link kept, no re-link log).
            res3 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertTrue(link.is_symlink())
            self.assertNotIn("MuyuTouchKeyboard.app", res3.stderr)

            # 5) Wrong target symlink is self-healed.
            link.unlink()
            link.symlink_to("/nonexistent/wrong.app")
            res4 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res4.returncode, 0, res4.stderr)
            self.assertEqual(os.readlink(link), expected_target)

            # 6) Existing non-symlink directory is left untouched.
            link.unlink()
            link.mkdir()
            res5 = self._run(empty_jobs, state_dir, lctl, extra_env=env)
            self.assertEqual(res5.returncode, 0, res5.stderr)
            self.assertTrue(link.is_dir() and not link.is_symlink())

    def test_project_overlay_daily_driver_includes_state_watch_and_touch_keyboard(self) -> None:
        import importlib.util

        overlay_path = REPO_ROOT / "tools" / "project_overlay.py"
        spec = importlib.util.spec_from_file_location("project_overlay_z61b", overlay_path)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        manifest = mod.build_daily_driver_overlay_manifest(
            Path("/artifacts/daily-driver"),
            pagesize=16384,
            build_id="z61b-wire",
        )
        self.assertIn("state-watch", manifest["components"])
        self.assertNotIn("Library/Input Methods", manifest["mounts"])
        by_path = {e["path"]: e for e in manifest["entries"]}

        sw_sh = "Library/Application Support/Muyu/bin/muyu-state.sh"
        sw_pl = "Library/Application Support/Muyu/LaunchDaemons/org.muyu.state-watch.plist"
        self.assertIn(sw_sh, by_path)
        self.assertIn(sw_pl, by_path)
        self.assertEqual(by_path[sw_sh]["mode"], "0755")
        self.assertNotIn("codesign_pagesize", by_path[sw_sh])
        self.assertEqual(by_path[sw_pl]["mode"], "0644")
        self.assertNotIn("codesign_pagesize", by_path[sw_pl])
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.state-watch.plist"],
            f"/{sw_pl}",
        )

        tk_root = "Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app/Contents"
        tk_bin = f"{tk_root}/MacOS/MuyuTouchKeyboard"
        self.assertEqual(by_path[tk_bin]["mode"], "0755")
        self.assertEqual(by_path[tk_bin]["codesign_pagesize"], 16384)
        for non_exec in (
            f"{tk_root}/Info.plist",
            f"{tk_root}/Resources/en.lproj/InfoPlist.strings",
            f"{tk_root}/Resources/zh-Hans.lproj/InfoPlist.strings",
            f"{tk_root}/Resources/zh-Hant.lproj/InfoPlist.strings",
            f"{tk_root}/_CodeSignature/CodeResources",
        ):
            self.assertEqual(by_path[non_exec]["mode"], "0644")
            self.assertNotIn("codesign_pagesize", by_path[non_exec])
        self.assertEqual(
            manifest["runtime_links"]["/Library/Input Methods/MuyuTouchKeyboard.app"],
            "/Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app",
        )

    def test_wire_wifi_supplicant_links_installs_bootstraps_and_skips_sys_plist(self) -> None:
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(WIFI_SUPPLICANT_PLIST)], check=True, capture_output=True)
        pl = plistlib.loads(WIFI_SUPPLICANT_PLIST.read_bytes())
        self.assertEqual(pl["Label"], "org.muyu.piano-wifi-supplicant")
        self.assertEqual(pl["ProgramArguments"], ["/usr/local/libexec/piano-wifi-supplicant"])
        self.assertTrue(pl["RunAtLoad"])
        self.assertEqual(pl["KeepAlive"], {"SuccessfulExit": False})
        self.assertEqual(pl["ThrottleInterval"], 10)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            sandbox_root = state_dir.parent / "_sandbox"
            sys_root = sandbox_root / "sys"
            data_root = sandbox_root / "data"
            log = root / "calls.log"
            log.write_text("")
            empty_jobs = root / "empty-jobs"
            empty_jobs.write_text("")
            lctl = _make_fake_launchctl(root, log, gui_session_up=True)
            data_plist = data_root / "Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist"
            bin_link = data_root / "usr/local/libexec/piano-wifi-supplicant"

            # 1) Absent from overlay -> no symlink, no Data plist, no launchctl calls.
            res0 = self._run(empty_jobs, state_dir, lctl)
            self.assertEqual(res0.returncode, 0, res0.stderr)
            self.assertFalse(bin_link.exists() or bin_link.is_symlink())
            self.assertFalse(data_plist.exists())
            self.assertFalse(any("piano-wifi-supplicant" in ln for ln in log.read_text().splitlines()))

            # 2) Staged in overlay -> links binary, installs plist, enables & bootstraps.
            overlay_bin = sys_root / "Library/Application Support/Muyu/libexec/piano-wifi-supplicant"
            overlay_bin.parent.mkdir(parents=True, exist_ok=True)
            overlay_bin.write_bytes(b"fake-bin")
            overlay_plist = sys_root / "Library/Application Support/Muyu/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist"
            overlay_plist.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(WIFI_SUPPLICANT_PLIST, overlay_plist)
            log.write_text("")
            res1 = self._run(empty_jobs, state_dir, lctl)
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertTrue(bin_link.is_symlink())
            self.assertEqual(os.readlink(bin_link), "/Library/Application Support/Muyu/libexec/piano-wifi-supplicant")
            self.assertTrue(data_plist.is_file() and not data_plist.is_symlink())
            self.assertEqual(data_plist.read_bytes(), overlay_plist.read_bytes())
            self.assertEqual(stat.S_IMODE(data_plist.stat().st_mode), 0o644)
            calls1 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.piano-wifi-supplicant", calls1)
            self.assertIn(f"bootstrap system {data_plist}", calls1)

            # 3) Second run with job running -> idempotent (no rewrite, no re-bootstrap).
            log.write_text("")
            lctl_running = _make_fake_launchctl(
                root,
                log,
                gui_session_up=True,
                print_states={"system/org.muyu.piano-wifi-supplicant": "state = running"},
            )
            res2 = self._run(empty_jobs, state_dir, lctl_running)
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertNotIn("org.muyu.piano-wifi-supplicant.plist", res2.stderr)
            calls2 = log.read_text().splitlines()
            self.assertIn("enable system/org.muyu.piano-wifi-supplicant", calls2)
            self.assertFalse(any(ln.startswith("bootstrap system ") for ln in calls2))

            # 4) System/Library/LaunchDaemons present -> skip Data plist installation.
            data_plist.unlink()
            sys_plist = sys_root / "System/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist"
            sys_plist.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(WIFI_SUPPLICANT_PLIST, sys_plist)
            log.write_text("")
            res3 = self._run(empty_jobs, state_dir, lctl)
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertFalse(data_plist.exists())
            self.assertFalse(any("piano-wifi-supplicant" in ln for ln in log.read_text().splitlines()))


if __name__ == "__main__":
    unittest.main()
