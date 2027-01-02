# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the SSH Fastboot helper with a mock mailbox and mock restart commands."""
from pathlib import Path
import shutil
import subprocess
import tempfile


def test_restart_fastboot():
    source = (Path(__file__).resolve().parents[2] / "tools/lab/bench/restart-fastboot.sh").read_text()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for path, name in (("/usr/local/bin/boot-switch", "switch"),
                           ("/usr/bin/osascript", "applescript"), ("/sbin/shutdown", "shutdown")):
            assert path in source
            source = source.replace(path, "./" + name)
        # No real boot helper or restart utility belongs on the test PATH.
        assert "/sbin/" not in source and "/usr/" not in source
        (root / "grep").symlink_to(shutil.which("grep"))
        commands = {
            "uname": "echo Darwin", "id": "echo $WHO", "stat": "echo $CONSOLE",
            "sysctl": 'test "$SYSCTL" = ok', "sync": "echo sync >>events",
            "switch": '''case "$*" in
                dump)
                    if [ "$DUMP" = legacy ]; then
                        echo '  boot-switch next <macos|linux|android|menu|fastboot> [--no-reboot]' >&2
                        exit 2
                    fi
                    if [ "$DUMP" = error ]; then exit 1; fi
                    echo service=ErhaiBootMailbox; read next <state; echo pending_next=$next ;;
                "next fastboot --no-reboot")
                    echo request >>events
                    if [ "$WRITE" = ok ]; then echo fastboot >state; fi ;;
                *) exit 2 ;;
            esac''',
            "ioreg": '''test "$REG" != missing || exit 2
                        echo '"IOClass" = "ErhaiBootMailbox"'
                        echo '"have-android" = Yes'
                        read next <state
                        if [ "$next" != none ]; then echo '"pending-next" = "'$next'"'; fi''',
            "applescript": '''test "$*" = '-e tell application "System Events" to restart' || exit 2
                              echo user >>events; test "$GUI" = ok''',
            "shutdown": '''test "$*" = '-r now' || exit 2; echo root >>events''',
        }
        for name, code in commands.items():
            cmd = root / name
            cmd.write_text("#!/bin/sh\n" + code + "\n")
            cmd.chmod(0o700)

        def check(success, events, pending="none", **params):
            env = dict(PATH=directory, WHO="501", CONSOLE="501", SYSCTL="ok", WRITE="ok", GUI="ok")
            env.update(params)
            (root / "state").write_text(pending + "\n")
            (root / "events").write_text("")
            run = subprocess.run(["/bin/sh"], cwd=root, env=env, input=source, text=True, capture_output=True)
            assert (run.returncode == 0) == success, run.stderr
            assert (root / "events").read_text().split() == events

        check(True, ["request", "sync", "user"])
        check(True, ["request", "sync", "root"], WHO="0")
        check(False, [], CONSOLE="502")
        check(False, [], SYSCTL="missing")
        check(False, [], pending="android")
        check(False, [], pending="fastboot")
        check(False, ["request"], WRITE="ignored")
        check(False, ["request", "sync", "user"], GUI="denied")
        check(True, ["request", "sync", "user"], DUMP="legacy")
        check(False, [], DUMP="legacy", pending="android")
        check(False, [], DUMP="legacy", REG="missing")
        check(False, ["request"], DUMP="legacy", WRITE="ignored")
        check(False, [], DUMP="error")


if __name__ == "__main__":
    test_restart_fastboot()
