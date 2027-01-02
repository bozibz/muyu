#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for opt-in build flags in tools/build-native-metal-v2.py."""
from __future__ import annotations

import importlib.util
from pathlib import Path
import sys
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
MOD_PATH = REPO_ROOT / "tools" / "build-native-metal-v2.py"
SPEC = importlib.util.spec_from_file_location("build_native_metal_v2", MOD_PATH)
assert SPEC and SPEC.loader
nm_build = importlib.util.module_from_spec(SPEC)
sys.modules["build_native_metal_v2"] = nm_build
SPEC.loader.exec_module(nm_build)


class TestBuildNativeMetalV2Flags(unittest.TestCase):
    def setUp(self) -> None:
        self.sdk = Path("/tmp/MacOSX26.5.sdk")
        self.map_path = Path("/tmp/work/NativeAdrenoMetalV2.map")
        self.objs = ["/tmp/work/objs/RustPacBoundary.o", "/tmp/work/objs/NativeAdrenoMetalV2.o"]
        self.pac_a = Path("/tmp/work/libnative_metal_v2_ffi_pac.a")
        self.mesa_libs = ["/tmp/work/mesa-arm64e/src/compiler/nir/libnir.a"]
        self.linked_bin = Path("/tmp/work/NativeAdrenoMetalV2.unrewritten")
        self.lto_cache = Path("/tmp/work/lto-cache")

    def test_default_compile_flags_unchanged(self) -> None:
        cc, cxx = nm_build.build_compile_flags(self.sdk)
        self.assertEqual(
            cc,
            [
                "xcrun", "clang", "-target", "arm64e-apple-macos14.0",
                "-isysroot", str(self.sdk), "-mmacosx-version-min=14.0",
                "-O2", "-DNDEBUG", "-Wall", "-Wextra",
            ],
        )
        self.assertEqual(
            cxx,
            [
                "xcrun", "clang++", "-std=c++20", "-target", "arm64e-apple-macos14.0",
                "-isysroot", str(self.sdk), "-mmacosx-version-min=14.0",
                "-O2", "-DNDEBUG", "-Wall", "-Wextra", "-Wno-missing-field-initializers",
            ],
        )
        self.assertNotIn("-flto=thin", cc)
        self.assertNotIn("-flto=thin", cxx)
        self.assertNotIn("-O3", cxx)

    def test_default_link_flags_unchanged(self) -> None:
        cmd = nm_build.build_link_flags(
            self.sdk, self.map_path, self.objs, self.pac_a, self.mesa_libs, self.linked_bin
        )
        self.assertEqual(
            cmd,
            [
                "xcrun", "clang++", "-bundle",
                "-target", "arm64e-apple-macos14.0",
                "-isysroot", str(self.sdk),
                "-mmacosx-version-min=14.0",
                f"-F{self.sdk / 'System/Library/PrivateFrameworks'}",
                "-Wl,-dead_strip",
                "-Wl,-fixup_chains",
                f"-Wl,-map,{self.map_path}",
                *self.objs,
                str(self.pac_a),
                *self.mesa_libs,
                "-lz",
                "-framework", "Foundation",
                "-framework", "Metal",
                "-framework", "IOSurface",
                "-framework", "IOKit",
                "-framework", "OSLog",
                "-framework", "IOGPU",
                "-o", str(self.linked_bin),
            ],
        )
        self.assertNotIn("-flto=thin", cmd)
        self.assertNotIn("-O3", cmd)

    def test_o3_thinlto_compile_and_link_flags(self) -> None:
        cc, cxx = nm_build.build_compile_flags(self.sdk, opt_level="o3", lto="thin")
        # RustPacBoundary.c must remain non-LTO and at -O2 for PAC trampoline stability.
        self.assertIn("-O2", cc)
        self.assertNotIn("-O3", cc)
        self.assertNotIn("-flto=thin", cc)
        # C++/ObjC++ gets -O3 and -flto=thin while preserving target/flags.
        self.assertIn("-O3", cxx)
        self.assertNotIn("-O2", cxx)
        self.assertIn("-flto=thin", cxx)
        self.assertIn("arm64e-apple-macos14.0", cxx)

        cmd = nm_build.build_link_flags(
            self.sdk,
            self.map_path,
            self.objs,
            self.pac_a,
            self.mesa_libs,
            self.linked_bin,
            opt_level="o3",
            lto="thin",
            lto_cache_dir=self.lto_cache,
        )
        self.assertIn("-O3", cmd)
        self.assertIn("-flto=thin", cmd)
        self.assertIn(f"-Wl,-cache_path_lto,{self.lto_cache}", cmd)
        self.assertIn("-Wl,-dead_strip", cmd)
        self.assertIn("-Wl,-fixup_chains", cmd)
        self.assertIn(f"-Wl,-map,{self.map_path}", cmd)
        self.assertIn(str(self.pac_a), cmd)

    def test_o2_thinlto_uses_o2_at_link(self) -> None:
        cc, cxx = nm_build.build_compile_flags(self.sdk, opt_level="o2", lto="thin")
        self.assertIn("-O2", cc)
        self.assertNotIn("-flto=thin", cc)
        self.assertIn("-O2", cxx)
        self.assertIn("-flto=thin", cxx)
        cmd = nm_build.build_link_flags(
            self.sdk, self.map_path, self.objs, self.pac_a, self.mesa_libs, self.linked_bin,
            opt_level="o2", lto="thin",
        )
        self.assertIn("-O2", cmd)
        self.assertIn("-flto=thin", cmd)
        self.assertNotIn("-O3", cmd)
        self.assertFalse(any(a.startswith("-Wl,-cache_path_lto,") for a in cmd))

    def test_o3_no_lto_does_not_add_lto_link_flags(self) -> None:
        _, cxx = nm_build.build_compile_flags(self.sdk, opt_level="o3", lto="none")
        self.assertIn("-O3", cxx)
        self.assertNotIn("-flto=thin", cxx)
        cmd = nm_build.build_link_flags(
            self.sdk, self.map_path, self.objs, self.pac_a, self.mesa_libs, self.linked_bin,
            opt_level="o3", lto="none",
        )
        self.assertNotIn("-flto=thin", cmd)
        self.assertNotIn("-O3", cmd)

    def test_mimalloc_fails_closed(self) -> None:
        with self.assertRaises(SystemExit) as ctx:
            nm_build.validate_build_options("o2", "none", "mimalloc")
        self.assertIn("docs/GRAPHICS.md", str(ctx.exception))
        self.assertIn("--allocator system", str(ctx.exception))
        with self.assertRaises(SystemExit):
            nm_build.build_link_flags(
                self.sdk, self.map_path, self.objs, self.pac_a, self.mesa_libs, self.linked_bin,
                allocator="mimalloc",
            )

    def test_invalid_options_raise_value_error(self) -> None:
        with self.assertRaises(ValueError):
            nm_build.build_compile_flags(self.sdk, opt_level="o1")
        with self.assertRaises(ValueError):
            nm_build.build_compile_flags(self.sdk, lto="full")
        with self.assertRaises(ValueError):
            nm_build.validate_build_options("o2", "none", "jemalloc")

    def test_pac_redefine_syms_intact(self) -> None:
        expected = {
            "_pthread_create=_nmb_pac_pthread_create",
            "__tlv_atexit=_nmb_pac_tlv_atexit",
            "_atexit=_nmb_pac_atexit",
            "___cxa_atexit=_nmb_pac_cxa_atexit",
            "__dyld_register_func_for_add_image=_nmb_pac_dyld_register_func_for_add_image",
            "__Unwind_Backtrace=_nmb_pac_Unwind_Backtrace",
            "_dlsym=_nmb_pac_dlsym",
        }
        self.assertEqual(set(nm_build.PAC_REDEFINE_SYMS), expected)


if __name__ == "__main__":
    unittest.main()
