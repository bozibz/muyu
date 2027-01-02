#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Ported from UniXNU/scripts/power-bridge/build.py (UniXNU@733ec93c4b6e41e9b08eef71c7062a9f4758418f).
"""Build and stage the arm64e event-driven muyu-power-bridge LaunchDaemon."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", choices=("macos27", "host"))
    parser.add_argument("--asan", action="store_true", help="Compile with ASan and UBSan (host testing)")
    parser.add_argument(
        "--codesign-pagesize",
        "--pagesize",
        dest="pagesize",
        type=int,
        choices=(4096, 16384),
        default=int(os.environ.get("MUYU_PAGE_SIZE", "16384")),
        help="Codesign page size in bytes (4096 or 16384)",
    )
    args = parser.parse_args()

    out = args.output.resolve()
    (out / "bin").mkdir(parents=True, exist_ok=True)
    (out / "daemons").mkdir(parents=True, exist_ok=True)

    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    binary = out / "bin/muyu-power-bridge"

    cmd = [
        "xcrun",
        "--sdk",
        "macosx",
        "clang",
        "-isysroot",
        sdk,
        "-fobjc-arc",
        "-fstack-protector-strong",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wl,-fatal_warnings",
    ]
    if args.target == "macos27":
        cmd.extend(["-target", "arm64e-apple-macos27.0", "-Wl,-no_inits"])
    if args.asan:
        cmd.extend(["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
    else:
        cmd.append("-O2")
        if args.target == "host":
            cmd.append("-Wl,-no_inits")

    cmd.extend(
        [
            "-framework",
            "Foundation",
            "-framework",
            "CoreFoundation",
            "-framework",
            "IOKit",
            "-framework",
            "SystemConfiguration",
            str(ROOT / "muyu-power-bridge.m"),
            "-o",
            str(binary),
        ]
    )
    subprocess.run(cmd, check=True)

    archs = subprocess.check_output(["lipo", "-archs", str(binary)], text=True).strip()
    if args.target == "macos27" and archs != "arm64e":
        raise SystemExit(f"expected arm64e binary, got: {archs}")

    if not args.asan:
        otool = subprocess.check_output(["otool", "-l", str(binary)], text=True)
        if "__mod_init_func" in otool:
            raise SystemExit("muyu-power-bridge unexpectedly contains __mod_init_func")

    subprocess.run(
        [
            "codesign",
            "--force",
            "--sign",
            "-",
            "--pagesize",
            str(args.pagesize),
            "--identifier",
            "org.muyu.power-bridge",
            str(binary),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(binary)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit("signed muyu-power-bridge has no CDHash")
    ps_match = re.search(r"^Page size=(\d+)$", detail, re.M)
    if not ps_match or int(ps_match.group(1)) != args.pagesize:
        got = ps_match.group(0) if ps_match else "missing"
        raise SystemExit(
            f"expected codesign Page size={args.pagesize}, got: {got}"
        )

    plist_src = ROOT / "org.muyu.power-bridge.plist"
    plist_dst = out / "daemons/org.muyu.power-bridge.plist"
    plist_data = plistlib.loads(plist_src.read_bytes())
    if plist_data.get("Label") != "org.muyu.power-bridge":
        raise SystemExit(f"unexpected LaunchDaemon label: {plist_data.get('Label')!r}")
    shutil.copy2(plist_src, plist_dst)
    plist_dst.chmod(0o644)

    report = {
        "built": True,
        "target": args.target,
        "arch": archs,
        "asan": args.asan,
        "page_size": args.pagesize,
        "cdhash": match[1],
        "files": {
            "bin/muyu-power-bridge": hashlib.sha256(binary.read_bytes()).hexdigest(),
            "daemons/org.muyu.power-bridge.plist": hashlib.sha256(plist_dst.read_bytes()).hexdigest(),
        },
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
