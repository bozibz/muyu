#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Clean-room offline patcher/signer for macOS 27.3 (26C5035r) Storage.appex.
# Fixup offsets adapted from mccding/UniXNU-xiaomipad6spro
# patches/board/08-board-storage-appex.patch (242116d15b6a59a606b51a2c4f05ef2c7b4d0ddd).
"""Apply verified Storage.appex fixups to a user-supplied binary and re-sign (16K default for mixed16k)."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parent
DEFAULT_FIXUPS = ROOT / "fixups-26C5035r.toml"
CODESIGN_PAGESIZES = (4096, 16384)


def load_fixups(path: Path) -> tuple[dict, list[dict]]:
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    target = data.get("target", {})
    fixups = data.get("fixups", [])
    if not fixups:
        raise ValueError(f"{path}: no [[fixups]] entries")
    seen_offsets: set[int] = set()
    for entry in fixups:
        off = int(entry["offset"])
        if off < 0 or (off % 4) != 0:
            raise ValueError(f"{path}: offset {hex(off)} must be non-negative and 4-byte aligned")
        if off in seen_offsets:
            raise ValueError(f"{path}: duplicate offset {hex(off)}")
        seen_offsets.add(off)
        orig = bytes.fromhex(entry["original"])
        repl = bytes.fromhex(entry["replacement"])
        if len(orig) != 4 or len(repl) != 4:
            raise ValueError(f"{path}: entry at {hex(off)} must use 4-byte instructions")
    return target, fixups


def apply_fixups(buf: bytearray, fixups: list[dict]) -> tuple[list[dict], bool]:
    """Validate all sites before mutating. Returns (actions, already_patched)."""
    already = 0
    to_patch = 0
    for entry in fixups:
        off = int(entry["offset"])
        orig = bytes.fromhex(entry["original"])
        repl = bytes.fromhex(entry["replacement"])
        if off + 4 > len(buf):
            raise ValueError(f"offset {hex(off)} exceeds file size {hex(len(buf))}")
        cur = bytes(buf[off : off + 4])
        if cur == orig:
            to_patch += 1
        elif cur == repl:
            already += 1
        else:
            raise ValueError(
                f"byte mismatch at {hex(off)} ({entry.get('slice', '?')}): "
                f"got {cur.hex()}, expected {orig.hex()} (or already-patched {repl.hex()})"
            )
    if already == len(fixups):
        return [], True
    if already > 0:
        raise ValueError(
            f"partial patch state detected ({already}/{len(fixups)} already patched); refusing to mutate"
        )
    actions = []
    for entry in fixups:
        off = int(entry["offset"])
        repl = bytes.fromhex(entry["replacement"])
        buf[off : off + 4] = repl
        actions.append(
            {
                "slice": entry.get("slice", ""),
                "offset": hex(off),
                "original": entry["original"],
                "replacement": entry["replacement"],
            }
        )
    return actions, False


def resign_macho(binary: Path, pagesize: int, identifier: str, preserve_entitlements: bool) -> dict:
    if pagesize not in CODESIGN_PAGESIZES:
        raise ValueError(f"unsupported pagesize: {pagesize}")
    cmd = [
        "codesign",
        "--force",
        "--sign",
        "-",
        "--pagesize",
        str(pagesize),
        "--identifier",
        identifier,
    ]
    if preserve_entitlements:
        cmd.append("--preserve-metadata=entitlements")
    cmd.append(str(binary))
    subprocess.run(cmd, check=True)
    subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(binary)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    ps_match = re.search(r"^Page size=(\d+)$", detail, re.M)
    if not cdhash:
        raise RuntimeError("signed Storage binary missing CDHash")
    if not ps_match or int(ps_match.group(1)) != pagesize:
        got = ps_match.group(0) if ps_match else "missing"
        raise RuntimeError(f"expected codesign Page size={pagesize}, got: {got}")
    return {"cdhash": cdhash.group(1), "page_size": int(ps_match.group(1))}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, required=True, help="Path to user-extracted Storage Mach-O binary")
    parser.add_argument("--output", type=Path, required=True, help="Destination path for patched Storage binary")
    parser.add_argument("--fixups", type=Path, default=DEFAULT_FIXUPS, help="Fixups TOML manifest")
    parser.add_argument(
        "--codesign-pagesize",
        "--pagesize",
        dest="pagesize",
        type=int,
        choices=CODESIGN_PAGESIZES,
        default=int(os.environ.get("MUYU_PAGE_SIZE", "16384")),
        help="Codesign page size in bytes (default: 16384 for mixed16k, or $MUYU_PAGE_SIZE)",
    )
    parser.add_argument(
        "--identifier",
        default="com.apple.settings.Storage",
        help="Codesign identifier when re-signing",
    )
    parser.add_argument(
        "--preserve-entitlements",
        action="store_true",
        help="Pass --preserve-metadata=entitlements to codesign",
    )
    parser.add_argument("--no-sign", action="store_true", help="Skip codesign (offline/synthetic testing)")
    parser.add_argument("--dry-run", action="store_true", help="Verify all patch sites without writing output")
    parser.add_argument("--report", type=Path, help="Optional JSON report output path")
    args = parser.parse_args()

    target, fixups = load_fixups(args.fixups)
    raw = args.input.read_bytes()
    in_sha256 = hashlib.sha256(raw).hexdigest()
    buf = bytearray(raw)
    actions, already = apply_fixups(buf, fixups)

    report: dict[str, object] = {
        "target": target.get("name", "Storage"),
        "build": target.get("build", ""),
        "input_sha256": in_sha256,
        "fixup_count": len(fixups),
        "already_patched": already,
        "patched_count": len(actions),
        "dry_run": args.dry_run,
        "pagesize": args.pagesize,
    }

    if args.dry_run:
        print(json.dumps(report, indent=2))
        if args.report:
            args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    tmp = args.output.with_suffix(args.output.suffix + ".tmp")
    tmp.write_bytes(buf)
    shutil.copymode(args.input, tmp)
    tmp.replace(args.output)

    if not args.no_sign:
        sign_info = resign_macho(args.output, args.pagesize, args.identifier, args.preserve_entitlements)
        report["codesign"] = sign_info
    report["output_sha256"] = hashlib.sha256(args.output.read_bytes()).hexdigest()

    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
