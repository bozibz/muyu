#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for the SIP-safe /usr/bin/dscl SecureToken-disable LaunchDaemon and overlay wiring."""
from __future__ import annotations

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
LD_DIR = REPO_ROOT / "userland/launchdaemons"
PLIST_PATH = LD_DIR / "org.unixnu.securetoken-disable.plist"
GEN_PATH = LD_DIR / "generate.py"
OVERLAY_PATH = REPO_ROOT / "tools/project_overlay.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


GEN = _load_module("launchdaemons_generate", GEN_PATH)
OVERLAY = _load_module("project_overlay_securetoken", OVERLAY_PATH)


class SecureTokenLaunchDaemonTests(unittest.TestCase):
    def test_checked_in_plist_matches_generator_and_lints(self) -> None:
        self.assertTrue(PLIST_PATH.is_file(), f"missing {PLIST_PATH}")
        proc = subprocess.run(
            [sys.executable, str(GEN_PATH), "--check"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn("launchdaemons check passed", proc.stdout)

        body = plistlib.loads(PLIST_PATH.read_bytes())
        self.assertEqual(body["Label"], "org.unixnu.securetoken-disable")
        self.assertIs(body["RunAtLoad"], True)
        self.assertNotIn("KeepAlive", body)
        self.assertEqual(body["ProgramArguments"][:2], ["/bin/sh", "-c"])
        self.assertIn("/usr/bin/dscl", body["ProgramArguments"][2])
        self.assertIn(";DisabledTags;SecureToken", body["ProgramArguments"][2])

        plutil = shutil.which("plutil")
        if plutil:
            subprocess.run([plutil, "-lint", str(PLIST_PATH)], check=True)

    def test_dscl_script_retries_filters_and_is_idempotent(self) -> None:
        job = plistlib.loads(PLIST_PATH.read_bytes())
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            state_file = tmp / "dscl_state.json"
            state = {
                "list_fail_count": 2,
                "users": {
                    "root": {"uid": "0", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "daemon": {"uid": "1", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "nobody": {"uid": "65534", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "_spotlight": {"uid": "502", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "lowuid": {"uid": "499", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "unixnu": {"uid": "501", "auth": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]},
                    "alice": {
                        "uid": "503",
                        "auth": [
                            ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
                            ";DisabledTags;SecureToken",
                        ],
                    },
                    "carol": {
                        "uid": "504",
                        "auth": [
                            ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
                            ";DisabledTags;OtherTag;SecureToken",
                        ],
                    },
                    "bob": {
                        "uid": "505",
                        "auth": [
                            ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
                            ";SecureToken;GUID-1234",
                        ],
                    },
                    "dave": {
                        "uid": "506",
                        "auth": [
                            ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
                            ";OTI;TOKEN-5678",
                        ],
                    },
                },
                "appends": [],
            }
            state_file.write_text(json.dumps(state), encoding="utf-8")

            mock_dscl = tmp / "mock-dscl"
            mock_dscl.write_text(
                f"#!{sys.executable}\n"
                "import json, sys\n"
                f"STATE = {str(state_file)!r}\n"
                "data = json.loads(open(STATE, encoding='utf-8').read())\n"
                "args = sys.argv[1:]\n"
                "if args == ['.', '-list', '/Users', 'UniqueID']:\n"
                "    if data['list_fail_count'] > 0:\n"
                "        data['list_fail_count'] -= 1\n"
                "        open(STATE, 'w', encoding='utf-8').write(json.dumps(data))\n"
                "        sys.exit(1)\n"
                "    for name, info in data['users'].items():\n"
                "        print(f\"{name:20s} {info['uid']}\")\n"
                "    sys.exit(0)\n"
                "if len(args) == 4 and args[0] == '.' and args[1] == '-read' and args[3] == 'AuthenticationAuthority':\n"
                "    name = args[2].removeprefix('/Users/')\n"
                "    auth = data['users'].get(name, {}).get('auth', [])\n"
                "    if not auth:\n"
                "        sys.exit(1)\n"
                "    print('AuthenticationAuthority: ' + ' '.join(auth))\n"
                "    sys.exit(0)\n"
                "if len(args) == 5 and args[0] == '.' and args[1] == '-append' and args[3] == 'AuthenticationAuthority':\n"
                "    name = args[2].removeprefix('/Users/')\n"
                "    data['users'][name]['auth'].append(args[4])\n"
                "    data['appends'].append([name, args[4]])\n"
                "    open(STATE, 'w', encoding='utf-8').write(json.dumps(data))\n"
                "    sys.exit(0)\n"
                "sys.exit(2)\n",
                encoding="utf-8",
            )
            mock_dscl.chmod(mock_dscl.stat().st_mode | stat.S_IXUSR)

            mock_sleep = tmp / "mock-sleep"
            mock_sleep.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            mock_sleep.chmod(mock_sleep.stat().st_mode | stat.S_IXUSR)

            env = dict(os.environ, UNIXNU_DSCL=str(mock_dscl), UNIXNU_SLEEP=str(mock_sleep))
            subprocess.run(job["ProgramArguments"], env=env, check=True)

            after = json.loads(state_file.read_text(encoding="utf-8"))
            self.assertEqual(after["list_fail_count"], 0)
            self.assertEqual(after["appends"], [["unixnu", ";DisabledTags;SecureToken"]])
            self.assertIn(";DisabledTags;SecureToken", after["users"]["unixnu"]["auth"])
            self.assertNotIn(";DisabledTags;SecureToken", after["users"]["root"]["auth"])
            self.assertNotIn(";DisabledTags;SecureToken", after["users"]["_spotlight"]["auth"])
            self.assertNotIn(";DisabledTags;SecureToken", after["users"]["bob"]["auth"])
            self.assertNotIn(";DisabledTags;SecureToken", after["users"]["dave"]["auth"])

            # Second run must be an idempotent no-op.
            subprocess.run(job["ProgramArguments"], env=env, check=True)
            after2 = json.loads(state_file.read_text(encoding="utf-8"))
            self.assertEqual(after2["appends"], [["unixnu", ";DisabledTags;SecureToken"]])

    def test_project_overlay_stages_and_verifies_launchdaemon(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            stage = root / "stage"
            subprocess.run(
                [sys.executable, str(GEN_PATH), "--stage-root", str(stage / "securetoken-disable")],
                check=True,
            )
            staged_plist = (
                stage
                / "securetoken-disable/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist"
            )
            self.assertTrue(staged_plist.is_file())
            self.assertEqual(staged_plist.stat().st_mode & 0o777, 0o644)
            self.assertEqual(staged_plist.read_bytes(), PLIST_PATH.read_bytes())

            dd_manifest = OVERLAY.build_daily_driver_overlay_manifest(stage, pagesize=16384)
            self.assertIn("securetoken-disable", dd_manifest["components"])
            target_path = (
                f"{OVERLAY.DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/"
                "org.unixnu.securetoken-disable.plist"
            )
            self.assertEqual(
                dd_manifest["runtime_links"]["/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist"],
                "/" + target_path,
            )
            # Build & verify a standalone deterministic tar overlay containing the staged plist.
            mini_manifest = {
                "schema_version": OVERLAY.SCHEMA_VERSION,
                "volume_uuid": OVERLAY.PROJECT_VOLUME_UUID,
                "build_id": "test-securetoken-overlay",
                "pagesize": 16384,
                "mounts": [OVERLAY.DAILY_DRIVER_SUPPORT_ROOT],
                "entries": [
                    {
                        "path": target_path,
                        "source": str(staged_plist),
                        "mode": "0644",
                    }
                ],
            }
            built = OVERLAY.build_overlay(mini_manifest, base_dir=root, pagesize=16384)
            archive_path = root / "overlay.tar"
            manifest_path = root / "manifest.json"
            archive_path.write_bytes(built.archive_bytes)
            manifest_path.write_bytes(built.manifest_bytes)
            report = OVERLAY.verify_overlay_archive(archive_path, manifest_path, pagesize=16384)
            self.assertEqual(report["status"], "PASS")
            self.assertEqual(report["entries"], 1)


if __name__ == "__main__":
    unittest.main()
