#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validation tests for the 9-key AirPlay deadlock-free preference plists."""
from __future__ import annotations

from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import generate  # noqa: E402


EXPECTED_AIRPLAY = {
    "AVConfBasedMirroringSenderAllowAllDevices": False,
    "AVConfBasedMirroringReceiverAllowAllDevices": False,
    "receiverSupports444": False,
}

EXPECTED_COREMEDIA = {
    "wirelessdisplay_enable_hw_acc": False,
    "wirelessdisplay_encoder_codec_type": "avc1",
    "wirelessdisplay_encoder_input_pixel_format": "420f",
    "wirelessdisplay_writeback_pixel_format": "420f",
    "wirelessdisplay_encoderusage": "facetime",
    "wirelessdisplay_encodermaxframes": 8,
}


def check_types_and_values(data: dict, expected: dict, label: str) -> None:
    assert set(data.keys()) == set(expected.keys()), f"{label} keys mismatch: {data.keys()}"
    for key, exp_val in expected.items():
        val = data[key]
        assert type(val) is type(exp_val), f"{label}[{key}] type {type(val)} != {type(exp_val)}"
        assert val == exp_val, f"{label}[{key}] value {val!r} != {exp_val!r}"


def main() -> int:
    airplay_path = ROOT / "com.apple.airplay.plist"
    coremedia_path = ROOT / "com.apple.coremedia.plist"
    airplay = plistlib.loads(airplay_path.read_bytes())
    coremedia = plistlib.loads(coremedia_path.read_bytes())
    check_types_and_values(airplay, EXPECTED_AIRPLAY, "com.apple.airplay.plist")
    check_types_and_values(coremedia, EXPECTED_COREMEDIA, "com.apple.coremedia.plist")
    assert len(airplay) + len(coremedia) == 9

    plutil = shutil.which("plutil")
    if plutil:
        for p in (airplay_path, coremedia_path):
            subprocess.run([plutil, "-lint", str(p)], check=True)

    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "out"
        stage = Path(td) / "root"
        subprocess.run([sys.executable, str(ROOT / "generate.py"), "--out", str(out)], check=True)
        subprocess.run([sys.executable, str(ROOT / "generate.py"), "--stage-root", str(stage)], check=True)
        subprocess.run([sys.executable, str(ROOT / "generate.py"), "--check"], check=True)
        for name in ("com.apple.airplay.plist", "com.apple.coremedia.plist"):
            assert (out / name).read_bytes() == (ROOT / name).read_bytes(), f"drift in {name}"
            assert (stage / "Library/Preferences" / name).read_bytes() == (ROOT / name).read_bytes()
            if plutil:
                subprocess.run([plutil, "-lint", str(out / name)], check=True)

    print("airplay-config tests passed: 2 plists, 9 keys verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
