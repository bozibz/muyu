#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and sign (16K default for mixed16k) the muyu-battery-limit CLI."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parent
IDENTIFIER = "org.muyu.battery-limit"
CODESIGN_PAGESIZES = (4096, 16384)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", nargs="?", choices=("macos27", "host"), default="macos27")
    parser.add_argument(
        "--codesign-pagesize",
        "--pagesize",
        dest="pagesize",
        type=int,
        choices=CODESIGN_PAGESIZES,
        default=int(os.environ.get("MUYU_PAGE_SIZE", "16384")),
        help="Codesign page size in bytes (default: 16384 for mixed16k, or $MUYU_PAGE_SIZE)",
    )
    args = parser.parse_args()

    out = args.output.resolve()
    binary = out / "usr/local/bin/muyu-battery-limit"
    binary.parent.mkdir(parents=True, exist_ok=True)

    sdk = os.environ.get("SDK") or subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
    ).strip()
    cc = os.environ.get("CC", "clang")
    ld = os.environ.get("LD")
    signer = os.environ.get("SIGNER")

    if args.target == "macos27" and ld:
        obj = out / "muyu-battery-limit.o"
        subprocess.run(
            [
                cc, "-target", "arm64e-apple-macos14.0", "-isysroot", sdk,
                "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                "-I", str(ROOT), "-c", str(ROOT / "muyu-battery-limit.c"), "-o", str(obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                ld, "-arch", "arm64e", "-platform_version", "macos", "14.0", "26.1",
                "-syslibroot", sdk, "-o", str(binary), str(obj),
                "-framework", "CoreFoundation", "-framework", "IOKit", "-lSystem",
            ],
            check=True,
        )
    else:
        cmd = [
            "xcrun", "--sdk", "macosx", "clang", "-isysroot", sdk,
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
            "-I", str(ROOT),
        ]
        if args.target == "macos27":
            cmd.extend(["-target", "arm64e-apple-macos14.0"])
        cmd.extend(
            [
                str(ROOT / "muyu-battery-limit.c"), "-o", str(binary),
                "-framework", "CoreFoundation", "-framework", "IOKit",
            ]
        )
        subprocess.run(cmd, check=True)

    archs = subprocess.check_output(["lipo", "-archs", str(binary)], text=True).strip()
    if args.target == "macos27" and archs != "arm64e":
        raise SystemExit(f"expected arm64e binary, got: {archs}")

    if signer and Path(signer).name != "codesign":
        subprocess.run(
            [
                signer, "sign", "--config-file", "/dev/null",
                "--binary-identifier", IDENTIFIER,
                "--pagesize", str(args.pagesize),
                str(binary),
            ],
            check=True,
        )
        sign_info = {"signer": signer, "page_size": args.pagesize}
    else:
        codesign = signer or "codesign"
        subprocess.run(
            [
                codesign, "--force", "--sign", "-",
                "--pagesize", str(args.pagesize),
                "--identifier", IDENTIFIER,
                str(binary),
            ],
            check=True,
        )
        subprocess.run([codesign, "--verify", "--strict", str(binary)], check=True)
        detail = subprocess.run(
            [codesign, "--display", "--verbose=4", str(binary)],
            check=True,
            capture_output=True,
            text=True,
        ).stderr
        cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
        ps_match = re.search(r"^Page size=(\d+)$", detail, re.M)
        if not cdhash:
            raise SystemExit("signed muyu-battery-limit has no CDHash")
        if not ps_match or int(ps_match.group(1)) != args.pagesize:
            got = ps_match.group(0) if ps_match else "missing"
            raise SystemExit(f"expected codesign Page size={args.pagesize}, got: {got}")
        sign_info = {"cdhash": cdhash[1], "page_size": int(ps_match[1])}

    binary.chmod(0o755)
    staged_files = {
        "usr/local/bin/muyu-battery-limit": hashlib.sha256(binary.read_bytes()).hexdigest(),
    }
    restore_src = ROOT / "muyu-battery-limit-restore.sh"
    if restore_src.is_file():
        subprocess.run(["/bin/sh", "-n", str(restore_src)], check=True)
        restore_dst = out / "Library/Application Support/Muyu/bin/muyu-battery-limit-restore.sh"
        restore_dst.parent.mkdir(parents=True, exist_ok=True)
        restore_dst.write_bytes(restore_src.read_bytes())
        restore_dst.chmod(0o755)
        staged_files["Library/Application Support/Muyu/bin/muyu-battery-limit-restore.sh"] = (
            hashlib.sha256(restore_dst.read_bytes()).hexdigest()
        )
    plist_src = ROOT / "org.muyu.battery-limit.plist"
    if plist_src.is_file():
        plist_dst = out / "Library/LaunchDaemons/org.muyu.battery-limit.plist"
        plist_dst.parent.mkdir(parents=True, exist_ok=True)
        plist_dst.write_bytes(plist_src.read_bytes())
        plist_dst.chmod(0o644)
        staged_files["Library/LaunchDaemons/org.muyu.battery-limit.plist"] = (
            hashlib.sha256(plist_dst.read_bytes()).hexdigest()
        )
    report = {
        "built": True,
        "target": args.target,
        "arch": archs,
        "codesign": sign_info,
        "files": staged_files,
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
