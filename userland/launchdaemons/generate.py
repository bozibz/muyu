#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Ported from UniXNU/UniXNU scripts/build-boot-runtime.py
# (commit 68ce043acc774480778e968da1fb05d04cf8dd6b, BSD-2-Clause-Patent).
"""Generate, verify, or stage SIP-safe macOS LaunchDaemon plists."""
from __future__ import annotations

import argparse
from pathlib import Path
import plistlib
import sys

ROOT = Path(__file__).resolve().parent


def securetoken_disable_job() -> dict[str, object]:
    """Disable SecureToken on existing local macOS users (uid >= 500) via opendirectoryd/dscl.

    Software AKS has no SEP-backed APFS volume keybag, so opendirectoryd fails
    APFSVolumeSetUnlockRecord with EILSEQ during password changes unless the user carries
    ;DisabledTags;SecureToken. Direct writes to /private/var/db/dslocal are denied by SIP,
    so this one-shot LaunchDaemon updates local user records through Apple-signed /usr/bin/dscl
    once opendirectoryd is ready.
    """
    command = (
        'DSCL="${UNIXNU_DSCL:-/usr/bin/dscl}"\n'
        'SLEEP="${UNIXNU_SLEEP:-/bin/sleep}"\n'
        'users=""\n'
        'for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do\n'
        '    users=$("$DSCL" . -list /Users UniqueID 2>/dev/null) && [ -n "$users" ] && break\n'
        '    "$SLEEP" 2\n'
        'done\n'
        '[ -n "$users" ] || exit 0\n'
        "printf '%s\\n' \"$users\" | while read -r user uid; do\n"
        '    case "$user" in ""|_*|root|daemon|nobody) continue ;; esac\n'
        '    case "$uid" in ""|*[!0-9]*) continue ;; esac\n'
        '    [ "$uid" -ge 500 ] 2>/dev/null || continue\n'
        '    auth=$("$DSCL" . -read "/Users/$user" AuthenticationAuthority 2>/dev/null) || continue\n'
        '    case "$auth" in\n'
        '        *";SecureToken;"*|*";OTI;"*) continue ;;\n'
        '    esac\n'
        "    if printf '%s\\n' \"$auth\" | /usr/bin/grep -qE ';DisabledTags;([^[:space:]]*;)?SecureToken(;|$|[[:space:]])'; then\n"
        '        continue\n'
        '    fi\n'
        '    "$DSCL" . -append "/Users/$user" AuthenticationAuthority ";DisabledTags;SecureToken" >/dev/null 2>&1 || true\n'
        'done\n'
        'exit 0'
    )
    return {
        "Label": "org.unixnu.securetoken-disable",
        "ProgramArguments": ["/bin/sh", "-c", command],
        "RunAtLoad": True,
    }


def launchdaemon_plists() -> dict[str, dict[str, object]]:
    return {
        "org.unixnu.securetoken-disable.plist": securetoken_disable_job(),
    }


def render_plist(body: dict[str, object]) -> bytes:
    header = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        "<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->\n"
        "<!-- Ported from UniXNU/UniXNU scripts/build-boot-runtime.py "
        "(68ce043acc774480778e968da1fb05d04cf8dd6b). -->\n"
    ).encode("utf-8")
    raw = plistlib.dumps(body, fmt=plistlib.FMT_XML, sort_keys=True)
    idx = raw.find(b"<plist ")
    if idx < 0:
        raise ValueError("plistlib did not emit a <plist> root element")
    return header + raw[idx:]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out",
        type=Path,
        help="Write generated LaunchDaemon plist(s) into this directory",
    )
    parser.add_argument(
        "--stage-root",
        type=Path,
        help="Stage into <root>/Library/LaunchDaemons/ with 0644 permissions",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify checked-in plist(s) in userland/launchdaemons/ match the generator exactly",
    )
    args = parser.parse_args(argv)

    daemons = launchdaemon_plists()
    if args.check:
        for name, expected in daemons.items():
            path = ROOT / name
            if not path.is_file():
                print(f"MISSING: {path}", file=sys.stderr)
                return 1
            actual = plistlib.loads(path.read_bytes())
            if actual != expected:
                print(f"MISMATCH: {name}: actual={actual!r} expected={expected!r}", file=sys.stderr)
                return 1
            if path.read_bytes() != render_plist(expected):
                print(f"DRIFT: {name} XML bytes differ from render_plist()", file=sys.stderr)
                return 1
        print(f"launchdaemons check passed: {len(daemons)} plist(s) verified")
        return 0

    if args.out is not None:
        args.out.mkdir(parents=True, exist_ok=True)
        for name, body in daemons.items():
            dst = args.out / name
            dst.write_bytes(render_plist(body))
            dst.chmod(0o644)
        print(f"wrote {len(daemons)} plist(s) to {args.out}")

    if args.stage_root is not None:
        ld_dir = args.stage_root / "Library/LaunchDaemons"
        ld_dir.mkdir(parents=True, exist_ok=True)
        for name, body in daemons.items():
            dst = ld_dir / name
            dst.write_bytes(render_plist(body))
            dst.chmod(0o644)
        print(f"staged {len(daemons)} plist(s) to {ld_dir}")

    if args.out is None and args.stage_root is None and not args.check:
        parser.print_help()
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
