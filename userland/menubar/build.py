#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build MuyuControl menu-bar app (host verification or arm64e cross-build)."""
import argparse
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys

APP_NAME = "MuyuControl"
BUNDLE_ID = "org.muyu.control"
FRAMEWORKS = (
    "AppKit",
    "CoreGraphics",
    "Foundation",
    "CoreFoundation",
    "CoreServices",
    "IOKit",
)


def make_info_plist() -> bytes:
    info = {
        "CFBundleIdentifier": BUNDLE_ID,
        "CFBundleExecutable": APP_NAME,
        "CFBundleName": APP_NAME,
        "CFBundlePackageType": "APPL",
        "CFBundleDevelopmentRegion": "en",
        "LSMinimumSystemVersion": "14.0",
        "LSUIElement": True,
        "NSHighResolutionCapable": True,
        "NSAppleEventsUsageDescription": (
            "Restart into Android or Fastboot through loginwindow."
        ),
    }
    return plistlib.dumps(info)


def build_host(work: Path) -> Path:
    src = Path(__file__).resolve().parent
    work = work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    out = work / APP_NAME
    core_obj = work / "MuyuControlCore.o"
    main_obj = work / "main.o"

    subprocess.run(
        [
            "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
            "-c", str(src / "MuyuControlCore.c"), "-o", str(core_obj),
        ],
        check=True,
    )
    subprocess.run(
        [
            "clang", "-Wall", "-Wextra", "-Werror", "-O2",
            "-fobjc-arc", "-fblocks", "-I", str(src),
            "-c", str(src / "main.m"), "-o", str(main_obj),
        ],
        check=True,
    )
    cmd = ["clang", "-o", str(out), str(core_obj), str(main_obj)]
    for fw in FRAMEWORKS:
        cmd.extend(["-framework", fw])
    cmd.extend(["-lm", "-lobjc"])
    subprocess.run(cmd, check=True)
    return out


CODESIGN_PAGESIZES = (4096, 16384)


def make_signer_command(signer: str, binary: Path, codesign_pagesize: int = 16384) -> list[str]:
    if codesign_pagesize not in CODESIGN_PAGESIZES:
        raise ValueError(f"Unsupported codesign pagesize: {codesign_pagesize}")
    name = Path(signer).name
    if name == "codesign":
        return [
            signer, "--force", "--sign", "-",
            "--pagesize", str(codesign_pagesize),
            "--identifier", BUNDLE_ID, str(binary),
        ]
    return [
        signer, "sign", "--config-file", "/dev/null",
        "--binary-identifier", BUNDLE_ID,
        "--pagesize", str(codesign_pagesize),
        str(binary),
    ]


def build_cross(work: Path, codesign_pagesize: int = 16384) -> Path:
    src = Path(__file__).resolve().parent
    work = work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ("SDK", "CC", "LD", "SIGNER"))

    core_obj = work / "menubar-core.o"
    main_obj = work / "menubar-main.o"
    common = ["-target", "arm64e-apple-macos14.0", "-isysroot", sdk,
              "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(src)]
    subprocess.run(
        [cc, *common, "-std=c11", "-c", str(src / "MuyuControlCore.c"), "-o", str(core_obj)],
        check=True,
    )
    subprocess.run(
        [cc, *common, "-fobjc-arc", "-fblocks", "-c", str(src / "main.m"), "-o", str(main_obj)],
        check=True,
    )

    root = work / "install"
    contents = root / f"Applications/{APP_NAME}.app/Contents"
    macos = contents / "MacOS"
    macos.mkdir(parents=True, exist_ok=True)
    binary = macos / APP_NAME
    (contents / "Info.plist").write_bytes(make_info_plist())

    ld_cmd = [
        ld, "-arch", "arm64e", "-platform_version", "macos", "14.0", "26.1",
        "-syslibroot", sdk, "-o", str(binary), str(core_obj), str(main_obj),
    ]
    for fw in FRAMEWORKS:
        ld_cmd.extend(["-framework", fw])
    ld_cmd.extend(["-lobjc", "-lSystem"])
    subprocess.run(ld_cmd, check=True)
    subprocess.run(
        make_signer_command(signer, binary, codesign_pagesize=codesign_pagesize),
        check=True,
    )
    binary.chmod(0o755)

    launch = root / f"Library/LaunchAgents/{BUNDLE_ID}.plist"
    launch.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src / launch.name, launch)
    launch.chmod(0o644)
    return binary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="build output directory")
    parser.add_argument("--host", action="store_true", help="compile native host binary for offline verification")
    parser.add_argument(
        "--codesign-pagesize",
        type=int,
        choices=CODESIGN_PAGESIZES,
        default=16384,
        help="codesign --pagesize value for cross builds (default: 16384)",
    )
    args = parser.parse_args()

    if args.host or "SDK" not in os.environ:
        if args.codesign_pagesize != 16384 and not args.host:
            parser.error("--codesign-pagesize requires SDK for cross build")
        out = build_host(args.work)
    else:
        out = build_cross(args.work, codesign_pagesize=args.codesign_pagesize)
    print(f"built {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
