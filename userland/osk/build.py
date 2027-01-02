#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign (16K default for mixed16k) and stage muyu-osk and MuyuTouchKeyboard.app."""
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
import sys

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))
from project_identity import bundle as stamp_bundle  # noqa: E402

DAEMON_ID = "org.muyu.osk"
TOUCH_ID = "org.muyu.inputmethod.TouchKeyboard"
TOUCH_NAME = "MuyuTouchKeyboard"
TOUCH_APP_REL = f"Library/Input Methods/{TOUCH_NAME}.app"
TOUCH_TITLES = {
    "en": "On-Screen Keyboard",
    "zh-Hans": "屏幕键盘",
    "zh-Hant": "螢幕鍵盤",
}
CODESIGN_PAGESIZES = (4096, 16384)


def make_daemon_entitlements() -> bytes:
    return plistlib.dumps({"com.apple.private.accessibility.visuals": True})


def make_touch_entitlements() -> bytes:
    return plistlib.dumps({"com.apple.developer.hid.virtual.device": True})


def make_touch_info_plist() -> bytes:
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleDisplayName": TOUCH_TITLES["en"],
        "CFBundleExecutable": TOUCH_NAME,
        "CFBundleIdentifier": TOUCH_ID,
        "CFBundleName": TOUCH_TITLES["en"],
        "CFBundlePackageType": "APPL",
        "LSMinimumSystemVersion": "14.0",
        "LSUIElement": True,
        "InputMethodType": "palette",
        "ComponentInvisibleInSystemUI": True,
        "InputMethodConnectionName": f"{TOUCH_ID}_Connection",
        "InputMethodServerControllerClass": "TouchKeyboardController",
        "tsInputMethodCharacterRepertoireKey": ["Latn"],
    }
    stamp_bundle(info, {"copyright": ""})
    return plistlib.dumps(info)


def sign_and_verify(target: Path, identifier: str, pagesize: int, ent: Path, signer: str | None) -> dict:
    if signer and Path(signer).name != "codesign":
        subprocess.run(
            [
                signer,
                "sign",
                "--config-file",
                "/dev/null",
                "--binary-identifier",
                identifier,
                "--pagesize",
                str(pagesize),
                "--entitlements-xml-file",
                str(ent),
                str(target),
            ],
            check=True,
        )
        return {"signer": signer, "identifier": identifier, "page_size": pagesize}

    codesign = signer or "codesign"
    subprocess.run(
        [
            codesign,
            "--force",
            "--sign",
            "-",
            "--pagesize",
            str(pagesize),
            "--identifier",
            identifier,
            "--entitlements",
            str(ent),
            str(target),
        ],
        check=True,
    )
    subprocess.run([codesign, "--verify", "--strict", str(target)], check=True)
    detail = subprocess.run(
        [codesign, "--display", "--verbose=4", str(target)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit(f"signed {target.name} has no CDHash")
    ps_match = re.search(r"^Page size=(\d+)$", detail, re.M)
    if not ps_match or int(ps_match.group(1)) != pagesize:
        got = ps_match.group(0) if ps_match else "missing"
        raise SystemExit(f"expected codesign Page size={pagesize} for {target.name}, got: {got}")
    return {"cdhash": match[1], "identifier": identifier, "page_size": int(ps_match.group(1))}


def compile_objc(
    source: Path,
    binary: Path,
    frameworks: tuple[str, ...],
    *,
    out: Path,
    target: str,
    sdk: str,
    cc: str,
    ld: str | None,
) -> str:
    binary.parent.mkdir(parents=True, exist_ok=True)
    defines = [
        f'-DTOUCH_KEYBOARD_ID="{TOUCH_ID}"',
        f'-DTOUCH_KEYBOARD_PRODUCT="{TOUCH_NAME}"',
        f'-DTOUCH_KEYBOARD_APP="/{TOUCH_APP_REL}"',
    ]
    fw_flags = [arg for fw in frameworks for arg in ("-framework", fw)]

    if target == "macos27" and ld:
        obj = out / f"{source.stem}.o"
        subprocess.run(
            [
                cc, "-target", "arm64e-apple-macos14.0", "-isysroot", sdk,
                "-Wall", "-Wextra", "-Werror", "-O2", "-fobjc-arc", "-fblocks",
                "-I", str(ROOT), *defines,
                "-c", str(source), "-o", str(obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                ld, "-arch", "arm64e", "-platform_version", "macos", "14.0", "26.1",
                "-syslibroot", sdk, "-o", str(binary), str(obj),
                *fw_flags, "-lobjc", "-lSystem",
            ],
            check=True,
        )
    else:
        cmd = [
            "xcrun", "--sdk", "macosx", "clang", "-isysroot", sdk,
            "-Wall", "-Wextra", "-Werror", "-O2", "-fobjc-arc", "-fblocks",
            "-I", str(ROOT), *defines,
        ]
        if target == "macos27":
            cmd.extend(["-target", "arm64e-apple-macos14.0"])
        cmd.extend([str(source), "-o", str(binary), *fw_flags])
        subprocess.run(cmd, check=True)

    archs = subprocess.check_output(["lipo", "-archs", str(binary)], text=True).strip()
    if target == "macos27" and archs != "arm64e":
        raise SystemExit(f"expected arm64e binary for {binary.name}, got: {archs}")
    binary.chmod(0o755)
    return archs


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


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
    out.mkdir(parents=True, exist_ok=True)
    root = out / "install"

    sdk = os.environ.get("SDK") or subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
    ).strip()
    cc = os.environ.get("CC", "clang")
    ld = os.environ.get("LD")
    signer = os.environ.get("SIGNER")

    # 1. Build and sign muyu-osk LaunchAgent daemon.
    daemon_bin = root / "usr/local/libexec/muyu-osk"
    daemon_ent = out / "muyu-osk.entitlements.plist"
    daemon_ent.write_bytes(make_daemon_entitlements())
    daemon_arch = compile_objc(
        ROOT / "muyu-osk.m",
        daemon_bin,
        ("AppKit", "Carbon", "CoreFoundation", "CoreGraphics", "Foundation", "IOKit"),
        out=out,
        target=args.target,
        sdk=sdk,
        cc=cc,
        ld=ld,
    )
    daemon_sign = sign_and_verify(daemon_bin, DAEMON_ID, args.pagesize, daemon_ent, signer)

    launch_src = ROOT / "org.muyu.osk.plist"
    launch_dst = root / "Library/LaunchAgents/org.muyu.osk.plist"
    launch_dst.parent.mkdir(parents=True, exist_ok=True)
    plist_data = plistlib.loads(launch_src.read_bytes())
    if plist_data.get("Label") != DAEMON_ID:
        raise SystemExit(f"unexpected LaunchAgent label: {plist_data.get('Label')!r}")
    shutil.copyfile(launch_src, launch_dst)
    launch_dst.chmod(0o644)

    # 2. Build and sign MuyuTouchKeyboard.app palette Input Method.
    app = root / TOUCH_APP_REL
    shutil.rmtree(app, ignore_errors=True)
    touch_bin = app / "Contents/MacOS" / TOUCH_NAME
    touch_ent = out / f"{TOUCH_NAME}.entitlements.plist"
    touch_ent.write_bytes(make_touch_entitlements())
    touch_arch = compile_objc(
        ROOT / "TouchKeyboard.m",
        touch_bin,
        ("AppKit", "Carbon", "CoreFoundation", "CoreGraphics", "Foundation", "IOKit", "InputMethodKit", "QuartzCore"),
        out=out,
        target=args.target,
        sdk=sdk,
        cc=cc,
        ld=ld,
    )
    (app / "Contents/Info.plist").write_bytes(make_touch_info_plist())
    for language, title in TOUCH_TITLES.items():
        strings = app / f"Contents/Resources/{language}.lproj/InfoPlist.strings"
        strings.parent.mkdir(parents=True, exist_ok=True)
        strings.write_bytes(plistlib.dumps({"CFBundleDisplayName": title, "CFBundleName": title}))
    touch_sign = sign_and_verify(app, TOUCH_ID, args.pagesize, touch_ent, signer)

    files = {
        "usr/local/libexec/muyu-osk": sha256_file(daemon_bin),
        "Library/LaunchAgents/org.muyu.osk.plist": sha256_file(launch_dst),
    }
    for path in sorted(app.rglob("*")):
        if path.is_file():
            files[path.relative_to(root).as_posix()] = sha256_file(path)

    report = {
        "built": True,
        "target": args.target,
        "arch": daemon_arch,
        "touch_arch": touch_arch,
        "codesign": daemon_sign,
        "touch_codesign": touch_sign,
        "files": files,
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
