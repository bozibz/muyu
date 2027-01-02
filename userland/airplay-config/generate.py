#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Ported from UniXNU/scripts/build-boot-runtime.py:355-391
# (UniXNU@484b8a6c688ff05271750ee98a81ebfb4a422453).
"""Generate, verify, or stage the deadlock-free 9-key AirPlay software-encoder plists."""
from __future__ import annotations

import argparse
from pathlib import Path
import plistlib
import sys

ROOT = Path(__file__).resolve().parent


def airplay_sw_encoder_prefs() -> dict[str, dict[str, object]]:
    """Return the 2 system preference plists (9 keys total) for boards without Apple AVE / 4:4:4 HEVC HW decode."""
    return {
        "com.apple.airplay.plist": {
            "AVConfBasedMirroringSenderAllowAllDevices": False,
            "AVConfBasedMirroringReceiverAllowAllDevices": False,
            "receiverSupports444": False,
        },
        "com.apple.coremedia.plist": {
            "wirelessdisplay_enable_hw_acc": False,
            "wirelessdisplay_encoder_codec_type": "avc1",
            "wirelessdisplay_encoder_input_pixel_format": "420f",
            "wirelessdisplay_writeback_pixel_format": "420f",
            "wirelessdisplay_encoderusage": "facetime",
            "wirelessdisplay_encodermaxframes": 8,
        },
    }


def render_plist(body: dict[str, object]) -> bytes:
    header = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        "<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->\n"
        "<!-- Ported from UniXNU/scripts/build-boot-runtime.py "
        "(484b8a6c688ff05271750ee98a81ebfb4a422453). -->\n"
    ).encode("utf-8")
    raw = plistlib.dumps(body, fmt=plistlib.FMT_XML, sort_keys=True)
    # Strip plistlib's own XML declaration & DOCTYPE so SPDX comment sits cleanly at the top.
    idx = raw.find(b"<plist ")
    if idx < 0:
        raise ValueError("plistlib did not emit a <plist> root element")
    return header + raw[idx:]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out",
        type=Path,
        help="Write com.apple.airplay.plist and com.apple.coremedia.plist into this directory",
    )
    parser.add_argument(
        "--stage-root",
        type=Path,
        help="Stage into <root>/Library/Preferences/ with 0644 permissions",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify checked-in plists in userland/airplay-config/ match the 9-key recipe exactly",
    )
    args = parser.parse_args()

    prefs = airplay_sw_encoder_prefs()
    if args.check:
        for name, expected in prefs.items():
            path = ROOT / name
            if not path.is_file():
                print(f"MISSING: {path}", file=sys.stderr)
                return 1
            actual = plistlib.loads(path.read_bytes())
            if actual != expected:
                print(f"MISMATCH: {name}: actual={actual!r} expected={expected!r}", file=sys.stderr)
                return 1
        print(f"airplay-config check passed: {len(prefs)} plists, {sum(len(v) for v in prefs.values())} keys")
        return 0

    if args.out is not None:
        args.out.mkdir(parents=True, exist_ok=True)
        for name, body in prefs.items():
            dst = args.out / name
            dst.write_bytes(render_plist(body))
            dst.chmod(0o644)
        print(f"wrote {len(prefs)} plists to {args.out}")

    if args.stage_root is not None:
        pref_dir = args.stage_root / "Library/Preferences"
        pref_dir.mkdir(parents=True, exist_ok=True)
        for name, body in prefs.items():
            dst = pref_dir / name
            dst.write_bytes(render_plist(body))
            dst.chmod(0o644)
        print(f"staged {len(prefs)} plists to {pref_dir}")

    if args.out is None and args.stage_root is None and not args.check:
        parser.print_help()
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
