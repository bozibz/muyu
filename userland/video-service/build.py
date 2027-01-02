#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign (16K default for mixed16k), and stage PianoVideoService.bundle.

The bundle exposes CoreMedia .videodecoder and .videoencoder factories that let
sandboxed VTDecoderXPCService and VTEncoderXPCService clients select
PianoVideo's paravirtualized hardware decoders and encoders via:
  - kVTVideoDecoderSpecification_DecoderID = "paravirtualized:<vtId>"
  - kVTVideoEncoderSpecification_EncoderID = "paravirtualized:<vtId>"

Decoder and encoder metadata are parsed directly from
drivers/soc/video/PianoVideo/vt/PianoVideoVTEnc.h so Info.plist generation and
unit verification stay strictly single-source-of-truth without compiling C++.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys

SOURCE = Path(__file__).resolve().parent
PROJECT = SOURCE.parents[1]
VT_ENC_HEADER = PROJECT / "drivers/soc/video/PianoVideo/vt/PianoVideoVTEnc.h"
SERVICE_MAP_HEADER = SOURCE / "PianoVideoServiceMap.h"

NAME = "PianoVideoService"
BUNDLE_REL = f"System/Library/Video/Plug-Ins/{NAME}.bundle"
BUNDLE_ID = "org.muyu.pianovideo.service"
FACTORY = "PianoVideoServiceCreateInstance"
ENCODER_FACTORY = "PianoVideoServiceCreateEncoderInstance"
# Strictly below PianoVideo's host inventory rating (400) so in-process clients
# that can open AppleVideoToolboxParavirtualizationDriver keep using it directly.
RATING = 300
CODESIGN_PAGESIZES = (4096, 16384)

_SPEC_RE = re.compile(
    r'\{\s*"([a-z0-9]{4})"\s*,\s*(nullptr|"([a-z0-9]{4})")\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*([^}]+?)\s*\}'
)
_RATING_RE = re.compile(r"p\.integer\((\d+)\)")
_ID_SUFFIX_RE = re.compile(r"^com\.unixnu\.pianovideo\.decoder\.([a-z0-9]+)$")
_ENC_ID_SUFFIX_RE = re.compile(r"^com\.unixnu\.pianovideo\.encoder\.([a-z0-9]+)$")
_CONST_STR_RE = re.compile(r'constexpr\s+const\s+char\s+\*(k[A-Za-z0-9_]+)\s*=\s*"([^"]+)"\s*;')
_TERNARY_STR_RE = re.compile(r'hevc\s*\?\s*"([^"]+)"\s*:\s*"([^"]+)"')


def parse_host_inventory(header_path: Path = VT_ENC_HEADER) -> list[dict[str, object]]:
    """Parse PianoVideoVTEnc.h::buildDecoderInventory into canonical entries."""
    text = header_path.read_text(encoding="utf-8")
    start = text.find("buildDecoderInventory(")
    if start < 0:
        raise ValueError(f"buildDecoderInventory not found in {header_path}")
    end = text.find("\n}", start)
    if end < 0:
        raise ValueError(f"unterminated buildDecoderInventory in {header_path}")
    body = text[start:end]

    specs_start = body.find("const EntrySpec specs")
    if specs_start < 0:
        raise ValueError(f"EntrySpec specs table not found in {header_path}")
    specs_end = body.find("};", specs_start)
    if specs_end < 0:
        raise ValueError(f"unterminated EntrySpec specs table in {header_path}")
    specs_body = body[specs_start:specs_end]

    rating_match = _RATING_RE.search(body)
    if not rating_match:
        raise ValueError(f"host VTRating not found in {header_path}")
    host_rating = int(rating_match.group(1))

    inventory: list[dict[str, object]] = []
    for match in _SPEC_RE.finditer(specs_body):
        type0, _raw_type1, type1, name, decoder_id, enabled_expr = match.groups()
        suffix_match = _ID_SUFFIX_RE.match(decoder_id)
        if not suffix_match:
            raise ValueError(f"unexpected decoder id format: {decoder_id!r}")
        codec_types = [type0]
        if type1 is not None:
            codec_types.append(type1)
        inventory.append(
            {
                "Codec": suffix_match.group(1),
                "Entry": {
                    "VTCodecType": codec_types,
                    "CMClassImplementationName": name,
                    "IsPreferredInternalPlugin": False,
                    "VTRating": host_rating,
                    "CMClassImplementationID": decoder_id,
                },
                "EnabledExpr": enabled_expr.strip(),
            }
        )

    if not inventory:
        raise ValueError(f"no decoder entries parsed from {header_path}")
    return inventory


def parse_host_encoder_inventory(header_path: Path = VT_ENC_HEADER) -> list[dict[str, object]]:
    """Parse PianoVideoVTEnc.h::buildEncoderInventoryEntry into canonical entries."""
    text = header_path.read_text(encoding="utf-8")
    consts = dict(_CONST_STR_RE.findall(text))
    for req in ("kAvcEncoderId", "kHevcEncoderId", "kAvcEncoderName", "kHevcEncoderName"):
        if req not in consts:
            raise ValueError(f"{req} not found in {header_path}")

    start = text.find("buildEncoderInventoryEntry(")
    if start < 0:
        raise ValueError(f"buildEncoderInventoryEntry not found in {header_path}")
    end = text.find("\n}", start)
    if end < 0:
        raise ValueError(f"unterminated buildEncoderInventoryEntry in {header_path}")
    body = text[start:end]

    rating_match = _RATING_RE.search(body)
    if not rating_match:
        raise ValueError(f"host encoder VTRating not found in {header_path}")
    host_rating = int(rating_match.group(1))

    ternaries = _TERNARY_STR_RE.findall(body)
    if len(ternaries) < 2:
        raise ValueError(f"encoder codec name/fourcc ternaries not found in {header_path}")
    hevc_codec_name, avc_codec_name = ternaries[0]
    hevc_fourcc, avc_fourcc = ternaries[1]

    raw_entries = [
        (consts["kAvcEncoderId"], consts["kAvcEncoderName"], avc_codec_name, avc_fourcc),
        (consts["kHevcEncoderId"], consts["kHevcEncoderName"], hevc_codec_name, hevc_fourcc),
    ]
    inventory: list[dict[str, object]] = []
    for encoder_id, name, codec_name, fourcc in raw_entries:
        suffix_match = _ENC_ID_SUFFIX_RE.match(encoder_id)
        if not suffix_match:
            raise ValueError(f"unexpected encoder id format: {encoder_id!r}")
        inventory.append(
            {
                "Codec": suffix_match.group(1),
                "Entry": {
                    "VTCodecType": fourcc,
                    "VTCodecName": codec_name,
                    "CMClassImplementationName": name,
                    "VTRating": host_rating,
                    "CMClassImplementationID": encoder_id,
                },
            }
        )

    return inventory


def info_plist(
    inventory: list[dict[str, object]],
    encoder_inventory: list[dict[str, object]] | None = None,
) -> dict[str, object]:
    """Build PianoVideoService.bundle/Contents/Info.plist from host inventory.

    VTAllowSandboxedDecode / VTAllowSandboxedEncode and CMDependencies are
    intentionally omitted so VTDecoderXPCService and VTEncoderXPCService may
    select the plug-in inside sandboxed XPC helpers.
    """
    if encoder_inventory is None:
        encoder_inventory = parse_host_encoder_inventory()

    implementations: list[dict[str, object]] = [
        {
            "CMClassID": "com.apple.videotoolbox.videodecoder",
            "CMClassImplementationID": f"{BUNDLE_ID}.{item['Codec']}",
            "CMClassImplementationName": f"{item['Entry']['CMClassImplementationName']} service",
            "CMClassImplementationVersion": 1,
            "CMExecutableArchitectures": ["arm64e"],
            "CMFactoryFunction": FACTORY,
            "CMMatchingInfo": {
                "VTCodecType": list(item["Entry"]["VTCodecType"]),
                "VTIsHardwareAccelerated": True,
                "VTRating": RATING,
            },
        }
        for item in inventory
    ]

    for item in encoder_inventory:
        entry = item["Entry"]
        matching_info: dict[str, object] = {
            "VTCodecType": entry["VTCodecType"],
            "VTIsHardwareAccelerated": True,
            "VTRating": RATING,
        }
        if item["Codec"] == "hevc":
            # H.265 general_profile_idc: 1 = Main (8-bit), 2 = Main10 (10-bit).
            matching_info["VTSupportedProfileArray"] = [1, 2]
        implementations.append(
            {
                "CMClassID": "com.apple.videotoolbox.videoencoder",
                "CMClassImplementationID": f"{BUNDLE_ID}.encoder.{item['Codec']}",
                "CMClassImplementationName": f"{entry['CMClassImplementationName']} service",
                "CMClassImplementationVersion": 1,
                "CMExecutableArchitectures": ["arm64e"],
                "CMFactoryFunction": ENCODER_FACTORY,
                "CMMatchingInfo": matching_info,
                "VTCodecName": entry["VTCodecName"],
                "VTEncoderName": f"PianoVideo {entry['VTCodecName']} (HW)",
            }
        )

    return {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": NAME,
        "CFBundleIdentifier": BUNDLE_ID,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": NAME,
        "CFBundlePackageType": "BNDL",
        "CFBundleSupportedPlatforms": ["MacOSX"],
        "CMClassImplementations": implementations,
        "LSMinimumSystemVersion": "14.0",
    }


def _sign_bundle(bundle: Path, pagesize: int, signer: str | None) -> None:
    if signer and Path(signer).name != "codesign":
        subprocess.run(
            [
                signer,
                "sign",
                "--config-file",
                "/dev/null",
                "--binary-identifier",
                BUNDLE_ID,
                "--pagesize",
                str(pagesize),
                str(bundle),
            ],
            check=True,
        )
        return

    codesign = signer or "codesign"
    subprocess.run(
        [
            codesign,
            "--force",
            "--sign",
            "-",
            "--timestamp=none",
            "--pagesize",
            str(pagesize),
            "--identifier",
            BUNDLE_ID,
            str(bundle),
        ],
        check=True,
    )
    subprocess.run([codesign, "--verify", "--strict", str(bundle)], check=True)
    detail = subprocess.run(
        [codesign, "--display", "--verbose=4", str(bundle)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    ps_match = re.search(r"^Page size=(\d+)$", detail, re.M)
    if not ps_match or int(ps_match.group(1)) != pagesize:
        got = ps_match.group(0) if ps_match else "missing"
        raise SystemExit(f"expected codesign Page size={pagesize}, got: {got}")


def build(work: Path, pagesize: int) -> Path:
    sdk = os.environ.get("SDK") or subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
    ).strip()
    cc = os.environ.get("CC", "clang")
    ld = os.environ.get("LD")
    signer = os.environ.get("SIGNER")

    bundle = work / "install" / BUNDLE_REL
    macos_dir = bundle / "Contents/MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    plist_path = bundle / "Contents/Info.plist"
    plist_path.write_bytes(
        plistlib.dumps(info_plist(parse_host_inventory(), parse_host_encoder_inventory()))
    )

    binary = macos_dir / NAME
    exported_syms = (f"_{FACTORY}", f"_{ENCODER_FACTORY}")
    if ld:
        obj = work / f"{NAME}.o"
        subprocess.run(
            [
                cc,
                "-target",
                "arm64e-apple-macos14.0",
                "-isysroot",
                sdk,
                "-std=c++17",
                "-fno-exceptions",
                "-fno-rtti",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-O2",
                "-I",
                str(SOURCE),
                "-c",
                str(SOURCE / f"{NAME}.cpp"),
                "-o",
                str(obj),
            ],
            check=True,
        )
        ld_cmd = [
            ld,
            "-arch",
            "arm64e",
            "-platform_version",
            "macos",
            "14.0",
            "26.1",
            "-syslibroot",
            sdk,
            "-bundle",
        ]
        for sym in exported_syms:
            ld_cmd.extend(["-exported_symbol", sym])
        ld_cmd.extend(
            [
                "-o",
                str(binary),
                str(obj),
                "-framework",
                "VideoToolbox",
                "-framework",
                "CoreFoundation",
                "-lSystem",
            ]
        )
        subprocess.run(ld_cmd, check=True)
    else:
        cc_cmd = [
            cc,
            "-target",
            "arm64e-apple-macos14.0",
            "-isysroot",
            sdk,
            "-std=c++17",
            "-fno-exceptions",
            "-fno-rtti",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-bundle",
        ]
        for sym in exported_syms:
            cc_cmd.append(f"-Wl,-exported_symbol,{sym}")
        cc_cmd.extend(
            [
                "-I",
                str(SOURCE),
                str(SOURCE / f"{NAME}.cpp"),
                "-framework",
                "VideoToolbox",
                "-framework",
                "CoreFoundation",
                "-o",
                str(binary),
            ]
        )
        subprocess.run(cc_cmd, check=True)

    _sign_bundle(bundle, pagesize, signer)
    binary.chmod(0o755)
    return bundle


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, nargs="?", help="Build output directory")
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
        "--emit-info-plist",
        type=Path,
        help="Write generated Info.plist XML to this path without compiling",
    )
    args = parser.parse_args(argv)

    if args.emit_info_plist is not None:
        args.emit_info_plist.parent.mkdir(parents=True, exist_ok=True)
        args.emit_info_plist.write_bytes(
            plistlib.dumps(info_plist(parse_host_inventory(), parse_host_encoder_inventory()))
        )
        return 0

    if args.output is None:
        parser.error("output directory is required unless --emit-info-plist is given")

    build(args.output.resolve(), args.pagesize)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
