#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate and verify the macOS DisplayVendorID-610/DisplayProductID-8635 HiDPI override plist.

Matches erhai's desktop.py display_override() format and boards/muyu/board.toml
([display.panel] 3200x2136, [display.hidpi] vendor_id=0x610, product_id=0x8635,
scales_percent=[150, 175, 200, 225, 250]).

Target macOS staging path for image/ integration:
  Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8635
"""
from __future__ import annotations

import argparse
import pathlib
import plistlib
import struct
import tomllib

DEFAULT_WIDTH = 3200
DEFAULT_HEIGHT = 2136
DEFAULT_VENDOR_ID = 0x610
DEFAULT_PRODUCT_ID = 0x8635
DEFAULT_SCALES = (150, 175, 200, 225, 250)


def load_board_display(board_toml: pathlib.Path | None) -> tuple[int, int, int, int, tuple[int, ...]]:
    if board_toml and board_toml.is_file():
        cfg = tomllib.loads(board_toml.read_text())
        display = cfg["display"]
        width, height = display["panel"]["active"]
        hidpi = display["hidpi"]
        return (
            int(width),
            int(height),
            int(hidpi["vendor_id"]),
            int(hidpi["product_id"]),
            tuple(int(p) for p in hidpi["scales_percent"]),
        )
    return DEFAULT_WIDTH, DEFAULT_HEIGHT, DEFAULT_VENDOR_ID, DEFAULT_PRODUCT_ID, DEFAULT_SCALES


def build_override_bytes(
    width: int = DEFAULT_WIDTH,
    height: int = DEFAULT_HEIGHT,
    vendor_id: int = DEFAULT_VENDOR_ID,
    product_id: int = DEFAULT_PRODUCT_ID,
    scales_percent: tuple[int, ...] = DEFAULT_SCALES,
) -> bytes:
    modes = [
        struct.pack(
            ">II",
            2 * ((width * 100 + pct // 2) // pct),
            2 * ((height * 100 + pct // 2) // pct),
        )
        for pct in scales_percent
    ]
    return plistlib.dumps(
        {
            "DisplayVendorID": vendor_id,
            "DisplayProductID": product_id,
            "IOGFlags": 4,
            "scale-resolutions": modes,
        }
    )


def main() -> int:
    here = pathlib.Path(__file__).resolve().parent
    repo_root = here.parents[4]
    board_toml = repo_root / "boards" / "muyu" / "board.toml"

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board-toml", type=pathlib.Path, default=board_toml)
    ap.add_argument("--out-dir", type=pathlib.Path, default=here)
    ap.add_argument("--check", action="store_true", help="Verify checked-in plist matches generator")
    args = ap.parse_args()

    width, height, vendor, product, scales = load_board_display(args.board_toml)
    payload = build_override_bytes(width, height, vendor, product, scales)
    rel = pathlib.Path(f"DisplayVendorID-{vendor:x}") / f"DisplayProductID-{product:x}"
    target = args.out_dir / rel

    if args.check:
        if not target.is_file():
            raise SystemExit(f"missing display override plist: {target}")
        actual = target.read_bytes()
        if actual != payload:
            raise SystemExit(f"display override plist mismatch: {target}")
        parsed = plistlib.loads(actual)
        assert parsed["DisplayVendorID"] == vendor
        assert parsed["DisplayProductID"] == product
        assert parsed["IOGFlags"] == 4
        assert len(parsed["scale-resolutions"]) == len(scales)
        print(f"OK: {target} ({len(actual)} B, {len(scales)} HiDPI scales)")
        return 0

    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(payload)
    print(f"Wrote {target} ({len(payload)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
