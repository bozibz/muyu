#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python contract tests for userland/video-service (no C/C++ compile)."""
from __future__ import annotations

from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
REPO_ROOT = SOURCE.parents[1]
BUILD = runpy.run_path(str(SOURCE / "build.py"))
VT_HOST_CPP = REPO_ROOT / "drivers/soc/video/PianoVideo/vt/PianoVideoVTHost.cpp"
VT_ENC_H = REPO_ROOT / "drivers/soc/video/PianoVideo/vt/PianoVideoVTEnc.h"
SERVICE_CPP = SOURCE / "PianoVideoService.cpp"
SERVICE_MAP_H = SOURCE / "PianoVideoServiceMap.h"


class PianoVideoServiceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.inventory = BUILD["parse_host_inventory"](VT_ENC_H)
        cls.encoder_inventory = BUILD["parse_host_encoder_inventory"](VT_ENC_H)
        cls.plist = BUILD["info_plist"](cls.inventory, cls.encoder_inventory)
        cls.entries = cls.plist["CMClassImplementations"]
        cls.decoder_entries = [
            e for e in cls.entries if e["CMClassID"] == "com.apple.videotoolbox.videodecoder"
        ]
        cls.encoder_entries = [
            e for e in cls.entries if e["CMClassID"] == "com.apple.videotoolbox.videoencoder"
        ]

    def test_one_entry_per_host_decoder_and_matches_vthost(self) -> None:
        self.assertEqual(len(self.inventory), 4)
        self.assertEqual(len(self.decoder_entries), 4)
        self.assertEqual(
            [e["CMClassImplementationID"] for e in self.decoder_entries],
            [f"org.muyu.pianovideo.service.{c}" for c in ("avc", "hevc", "av1", "vp9")],
        )
        expected_fourccs = {
            "avc": ["avc1"],
            "hevc": ["hvc1", "hev1"],
            "av1": ["av01"],
            "vp9": ["vp09"],
        }
        host_src = VT_HOST_CPP.read_text(encoding="utf-8")
        for entry, host in zip(self.decoder_entries, self.inventory):
            codec = host["Codec"]
            self.assertEqual(entry["CMMatchingInfo"]["VTCodecType"], expected_fourccs[codec])
            self.assertEqual(entry["CMMatchingInfo"]["VTCodecType"], host["Entry"]["VTCodecType"])
            decoder_id = host["Entry"]["CMClassImplementationID"]
            self.assertIn(f'"{decoder_id}"', host_src)

    def test_one_entry_per_host_encoder_and_matches_vtenc(self) -> None:
        self.assertEqual(len(self.encoder_inventory), 2)
        self.assertEqual(len(self.encoder_entries), 2)
        self.assertEqual(len(self.entries), 6)
        self.assertEqual(
            [e["CMClassImplementationID"] for e in self.encoder_entries],
            [f"org.muyu.pianovideo.service.encoder.{c}" for c in ("avc", "hevc")],
        )
        expected_fourccs = {"avc": "avc1", "hevc": "hvc1"}
        expected_names = {"avc": "H.264", "hevc": "HEVC"}
        enc_src = VT_ENC_H.read_text(encoding="utf-8")
        for entry, host in zip(self.encoder_entries, self.encoder_inventory):
            codec = host["Codec"]
            self.assertEqual(entry["CMMatchingInfo"]["VTCodecType"], expected_fourccs[codec])
            self.assertEqual(entry["CMMatchingInfo"]["VTCodecType"], host["Entry"]["VTCodecType"])
            self.assertEqual(entry["VTCodecName"], expected_names[codec])
            self.assertEqual(entry["VTEncoderName"], f"PianoVideo {expected_names[codec]} (HW)")
            if codec == "hevc":
                self.assertEqual(entry["CMMatchingInfo"]["VTSupportedProfileArray"], [1, 2])
            else:
                self.assertNotIn("VTSupportedProfileArray", entry["CMMatchingInfo"])
            encoder_id = host["Entry"]["CMClassImplementationID"]
            self.assertIn(f'"{encoder_id}"', enc_src)

    def test_in_process_clients_keep_host_decoder_and_encoder(self) -> None:
        for entry, host in zip(self.decoder_entries, self.inventory):
            self.assertLess(entry["CMMatchingInfo"]["VTRating"], host["Entry"]["VTRating"])
            self.assertEqual(entry["CMMatchingInfo"]["VTRating"], 300)
            self.assertEqual(host["Entry"]["VTRating"], 400)
        for entry, host in zip(self.encoder_entries, self.encoder_inventory):
            self.assertLess(entry["CMMatchingInfo"]["VTRating"], host["Entry"]["VTRating"])
            self.assertEqual(entry["CMMatchingInfo"]["VTRating"], 300)
            self.assertEqual(host["Entry"]["VTRating"], 400)

    def test_decode_and_encode_services_may_select_it(self) -> None:
        self.assertEqual(self.plist["CFBundleIdentifier"], "org.muyu.pianovideo.service")
        self.assertEqual(self.plist["CFBundleExecutable"], "PianoVideoService")
        self.assertEqual(self.plist["CFBundlePackageType"], "BNDL")
        for entry in self.decoder_entries:
            self.assertEqual(entry["CMClassID"], "com.apple.videotoolbox.videodecoder")
            self.assertEqual(entry["CMExecutableArchitectures"], ["arm64e"])
            self.assertNotIn("VTAllowSandboxedDecode", entry["CMMatchingInfo"])
            self.assertNotIn("CMDependencies", entry)
            self.assertIs(entry["CMMatchingInfo"]["VTIsHardwareAccelerated"], True)
        for entry in self.encoder_entries:
            self.assertEqual(entry["CMClassID"], "com.apple.videotoolbox.videoencoder")
            self.assertEqual(entry["CMExecutableArchitectures"], ["arm64e"])
            self.assertNotIn("VTAllowSandboxedEncode", entry["CMMatchingInfo"])
            self.assertNotIn("CMDependencies", entry)
            self.assertIs(entry["CMMatchingInfo"]["VTIsHardwareAccelerated"], True)

    def test_factory_symbols_and_fail_closed_contract(self) -> None:
        source = SERVICE_CPP.read_text(encoding="utf-8")
        self.assertIn('SPDX-License-Identifier: BSD-2-Clause-Patent', source)
        body = source[source.index('extern "C" {'):]
        for entry in self.entries:
            self.assertRegex(body, r"\nOSStatus " + re.escape(entry["CMFactoryFunction"]) + r"\(")
        self.assertIn('CFSTR("paravirtualized:%s")', body)
        self.assertIn("kVTVideoDecoderSpecification_DecoderID", body)
        self.assertIn("VTSelectAndCreateVideoDecoderInstance", body)
        self.assertIn("kVTVideoEncoderSpecification_EncoderID", body)
        self.assertIn("VTSelectAndCreateVideoEncoderInstance", body)
        self.assertIn("kVTParameterErr", body)
        self.assertIn("kVTCouldNotFindVideoDecoderErr", body)
        self.assertIn("kVTCouldNotFindVideoEncoderErr", body)
        self.assertIn("kVTAllocationFailedErr", body)
        # Ensure balanced braces/parens in the C++ source.
        self.assertEqual(source.count("{"), source.count("}"))
        self.assertEqual(source.count("("), source.count(")"))

    def test_service_map_matches_all_host_ids_and_rejects_unknown(self) -> None:
        hdr = SERVICE_MAP_H.read_text(encoding="utf-8")
        self.assertIn("SPDX-License-Identifier: BSD-2-Clause-Patent", hdr)
        for host in self.inventory:
            decoder_id = host["Entry"]["CMClassImplementationID"]
            self.assertIn(f'"{decoder_id}"', hdr)
            for fc in host["Entry"]["VTCodecType"]:
                self.assertIn(f'fourcc("{fc}")', hdr)
        for host in self.encoder_inventory:
            encoder_id = host["Entry"]["CMClassImplementationID"]
            self.assertIn(f'"{encoder_id}"', hdr)
            self.assertIn(f'fourcc("{host["Entry"]["VTCodecType"]}")', hdr)
        self.assertIn("vtEncoderIdForCodecType", hdr)
        self.assertEqual(hdr.count("default:\n        return nullptr;"), 2)
        self.assertIn("constexpr int kHostDecoderRating = 400;", hdr)
        self.assertIn("constexpr int kServiceDecoderRating = 300;", hdr)
        self.assertIn("constexpr int kHostEncoderRating = 400;", hdr)
        self.assertIn("constexpr int kServiceEncoderRating = 300;", hdr)

    def test_emit_info_plist_cli_and_plutil_lint(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "Info.plist"
            rc = BUILD["main"](["--emit-info-plist", str(out)])
            self.assertEqual(rc, 0)
            self.assertTrue(out.is_file())
            parsed = plistlib.loads(out.read_bytes())
            self.assertEqual(parsed, self.plist)
            if shutil.which("plutil"):
                subprocess.run(["plutil", "-lint", str(out)], check=True, capture_output=True)

    def test_build_py_exports_factories_and_defaults_16k(self) -> None:
        build_src = (SOURCE / "build.py").read_text(encoding="utf-8")
        compile(build_src, str(SOURCE / "build.py"), "exec")
        self.assertEqual(BUILD["BUNDLE_REL"], "System/Library/Video/Plug-Ins/PianoVideoService.bundle")
        self.assertEqual(BUILD["FACTORY"], "PianoVideoServiceCreateInstance")
        self.assertEqual(BUILD["ENCODER_FACTORY"], "PianoVideoServiceCreateEncoderInstance")
        self.assertIn("-exported_symbol", build_src)
        self.assertIn('"16384"', build_src)


if __name__ == "__main__":
    unittest.main()
