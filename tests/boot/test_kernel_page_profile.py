#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure host tests for 4k / mixed16k build path isolation across tools/build and build-support."""
from __future__ import annotations

import ast
import contextlib
import hashlib
import io
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
BUILD_PY = REPO / "tools/build"
KERNEL_PY = REPO / "tools/build-support/kernel.py"
DRIVERS_PY = REPO / "tools/build-support/drivers.py"
COLLECTION_PY = REPO / "tools/build-support/collection.py"


def load_ast_functions(path: Path, names: tuple[str, ...], extra_ns: dict) -> tuple[str, ast.Module, dict]:
    source = path.read_text(encoding="utf-8")
    tree = ast.parse(source, filename=str(path))
    wanted = [
        node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name in names
    ]
    mod = ast.Module(body=wanted, type_ignores=[])
    ns = dict(extra_ns)
    exec(compile(mod, str(path), "exec"), ns)
    return source, tree, ns


def load_kernel_helpers(work: Path | None = None):
    work = work or Path("/work")
    source, tree, ns = load_ast_functions(
        KERNEL_PY,
        ("profile_paths", "platform_kexts_root", "prepare_kernel_command"),
        {"WORK": work, "X": work / "out/x12377"},
    )
    return source, tree, ns


def load_drivers_helpers(work: Path | None = None):
    work = work or Path("/work")
    source, tree, ns = load_ast_functions(
        DRIVERS_PY,
        ("profile_paths", "configure_profile", "main"),
        {
            "argparse": __import__("argparse"),
            "Path": Path,
            "PAGE_PROFILES": ("4k", "mixed16k"),
            "PAGE_PROFILE": "4k",
            "WORK": work,
            "OUTPUT": Path("/build/native-kexts"),
            "INCLUDE": Path("/build/native-kexts/include"),
            "PERSISTENT_OUTPUT": Path("/build/persistent-kexts"),
        },
    )
    return source, tree, ns


def load_collection_helpers(work: Path | None = None):
    work = work or Path("/work")
    source, tree, ns = load_ast_functions(
        COLLECTION_PY,
        ("profile_paths",),
        {
            "Path": Path,
            "WORK": work,
        },
    )
    return source, tree, ns


class KernelPageProfileIsolationTest(unittest.TestCase):
    def setUp(self) -> None:
        self.source, self.tree, self.ns = load_kernel_helpers()
        self.profile_paths = self.ns["profile_paths"]
        self.platform_kexts_root = self.ns["platform_kexts_root"]

    def test_4k_preserves_legacy_paths(self) -> None:
        p = self.profile_paths("4k")
        self.assertEqual(p["suffix"], "")
        self.assertEqual(p["hdrs_name"], "hdrs")
        self.assertEqual(p["hdrs_obj"], Path("/work/out/x12377/build/xnu/hdrs-obj"))
        self.assertEqual(p["hdrs_dst"], Path("/work/out/x12377/build/xnu/hdrs-dst"))
        self.assertEqual(p["fakeroot"], Path("/work/out/x12377/fakeroot"))
        self.assertEqual(p["fakeroot_logs"], Path("/work/out/x12377/build/fakeroot-logs"))
        self.assertEqual(p["output"], Path("/work/out/k27"))
        self.assertEqual(p["native_name"], "native")
        self.assertEqual(p["obj_name"], "native-obj")
        self.assertEqual(p["obj"], Path("/work/out/x12377/build/xnu/native-obj"))
        self.assertEqual(p["platform"], Path("/work/out/x12377/un/build/platform-12377-arm64e"))
        self.assertEqual(p["native_kexts"], Path("/work/out/x12377/native-kexts"))
        self.assertEqual(self.platform_kexts_root("native-obj"), Path("/work/out/x12377/native-kexts"))

    def test_mixed16k_uses_isolated_16k_paths(self) -> None:
        p4 = self.profile_paths("4k")
        p16 = self.profile_paths("mixed16k")
        self.assertEqual(p16["suffix"], "-16k")
        self.assertEqual(p16["hdrs_name"], "hdrs-16k")
        self.assertEqual(p16["hdrs_obj"], Path("/work/out/x12377/build/xnu/hdrs-16k-obj"))
        self.assertEqual(p16["hdrs_dst"], Path("/work/out/x12377/build/xnu/hdrs-16k-dst"))
        self.assertEqual(p16["fakeroot"], Path("/work/out/x12377/fakeroot-16k"))
        self.assertEqual(p16["fakeroot_logs"], Path("/work/out/x12377/build/fakeroot-logs-16k"))
        self.assertEqual(p16["output"], Path("/work/out/k27-16k"))
        self.assertEqual(p16["native_name"], "native-16k")
        self.assertEqual(p16["obj_name"], "native-16k-obj")
        self.assertEqual(p16["obj"], Path("/work/out/x12377/build/xnu/native-16k-obj"))
        self.assertEqual(p16["platform"], Path("/work/out/x12377/un/build/platform-12377-arm64e-16k"))
        self.assertEqual(p16["native_kexts"], Path("/work/out/x12377/native-kexts-16k"))
        self.assertEqual(self.platform_kexts_root("native-16k-obj"), Path("/work/out/x12377/native-kexts-16k"))

        for key in (
            "hdrs_name",
            "hdrs_obj",
            "hdrs_dst",
            "fakeroot",
            "fakeroot_logs",
            "output",
            "native_name",
            "obj_name",
            "obj",
            "platform",
            "platform_rel",
            "native_kexts",
            "native_kexts_rel",
        ):
            self.assertNotEqual(p4[key], p16[key], f"path key {key!r} is not isolated between 4k and mixed16k")

    def test_unknown_profile_rejected(self) -> None:
        with self.assertRaises(ValueError):
            self.profile_paths("64k")

    def test_no_hardcoded_shared_paths_in_kernel_functions(self) -> None:
        funcs = {
            node.name: ast.get_source_segment(self.source, node) or ""
            for node in self.tree.body
            if isinstance(node, ast.FunctionDef)
        }
        hdrs_src = funcs["refresh_fakeroot_headers"]
        for literal in ("build/xnu/hdrs-obj", "build/xnu/hdrs-dst", "build/fakeroot-logs", "XNU_OBJ='hdrs'", "build-kernel.sh"):
            self.assertNotIn(literal, hdrs_src)
        self.assertIn("prepare_kernel_command(page_profile)", hdrs_src)
        build_src = funcs["build_kernel"]
        for literal in ("WORK / 'out/k27'", "build/xnu/native-obj", "XNU_OBJ='native'", "'--obj native-obj'", "build-kernel.sh"):
            self.assertNotIn(literal, build_src)
        self.assertIn("prepare_kernel_command(page_profile)", build_src)
        self.assertIn("output.mkdir(parents=True, exist_ok=True)", build_src)
        self.assertIn("platform_kexts_root(obj_name)", funcs["compile_platform_object"])

    def test_env_sh_kernel_sdkroot_isolation_and_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp).resolve()
            src_dir = work / "k27/x12377"
            src_dir.mkdir(parents=True)
            (work / "out/x12377").mkdir(parents=True)
            env_sh = src_dir / "env.sh"
            build_sh = src_dir / "build-kernel.sh"
            orig_env = (
                "# synthetic pinned env.sh\n"
                'R=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)\n'
                "TC=$R/toolchains/linux\n"
                "export KERNEL_SDKROOT=$R/out/x12377/fakeroot\n"
            )
            orig_script = (
                "#!/usr/bin/env bash\n"
                "set -u\n"
                'HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)\n'
                '. "$HERE/env.sh"\n'
                'cd "$R/out/x12377"\n'
                'printf "SDKROOT=%s\\n" "$KERNEL_SDKROOT"\n'
            )
            env_sh.write_text(orig_env, encoding="utf-8")
            build_sh.write_text(orig_script, encoding="utf-8")

            _, _, ns = load_kernel_helpers(work)
            prepare = ns["prepare_kernel_command"]

            # 4k keeps the pinned script directly.
            self.assertEqual(prepare("4k"), ["bash", build_sh])
            self.assertFalse((work / "k27/x12377-16k").exists())

            # mixed16k creates isolated wrapper without touching pinned k27/x12377/.
            cmd16 = prepare("mixed16k")
            wrapper_sh = work / "k27/x12377-16k/build-kernel.sh"
            wrapper_env = work / "k27/x12377-16k/env.sh"
            self.assertEqual(cmd16, ["bash", wrapper_sh])
            self.assertEqual(env_sh.read_text(encoding="utf-8"), orig_env)
            self.assertEqual(build_sh.read_text(encoding="utf-8"), orig_script)

            expected_16k = str(work / "out/x12377/fakeroot-16k")
            expected_4k = str(work / "out/x12377/fakeroot")
            for caller in (None, expected_16k):
                run_env = {"PATH": "/usr/bin:/bin"}
                if caller is not None:
                    run_env["KERNEL_SDKROOT"] = caller
                proc = subprocess.run([str(c) for c in cmd16], env=run_env, capture_output=True, text=True)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(proc.stdout.strip(), f"SDKROOT={expected_16k}")

            # Caller mistakenly passing 4k fakeroot must fail closed.
            bad_caller = subprocess.run(
                [str(c) for c in cmd16],
                env={"PATH": "/usr/bin:/bin", "KERNEL_SDKROOT": expected_4k},
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad_caller.returncode, 0)
            self.assertIn("mismatch", bad_caller.stderr)

            # Even if wrapper env.sh were tampered to reset to 4k fakeroot, runtime guard exits non-zero.
            wrapper_env.write_text(orig_env, encoding="utf-8")
            tampered_env_run = subprocess.run(
                [str(c) for c in cmd16],
                env={"PATH": "/usr/bin:/bin", "KERNEL_SDKROOT": expected_16k},
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(tampered_env_run.returncode, 0)
            self.assertIn("mismatch", tampered_env_run.stderr)

            # Unexpected pinned env.sh line format fails closed during preparation.
            env_sh.write_text(orig_env.replace("fakeroot", "fakeroot-other"), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Unexpected KERNEL_SDKROOT"):
                prepare("mixed16k")
            env_sh.write_text(orig_env + "export KERNEL_SDKROOT=/tmp/evil\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Unexpected KERNEL_SDKROOT"):
                prepare("mixed16k")
            env_sh.write_text(orig_env, encoding="utf-8")

            # Direct reference to k27/x12377/env.sh in build-kernel.sh fails closed.
            build_sh.write_text(orig_script.replace('. "$HERE/env.sh"', '. "$HERE/../x12377/env.sh"'), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Unexpected env.sh sourcing"):
                prepare("mixed16k")

    def test_cs_hash_cache_policy_by_page_profile(self) -> None:
        source = KERNEL_PY.read_text(encoding="utf-8")
        self.assertIn("cs_hash_cache = '0' if page_profile == 'mixed16k' else '1'", source)
        self.assertIn("-DXNU_NATIVE_CS_HASH_CACHE={cs_hash_cache}", source)
        # Ensure NativeUfs guards 4K-only counters as weak_import so mixed16k links cleanly.
        native_ufs = (REPO / "drivers/soc/ufs/NativeUfs.cpp").read_text(encoding="utf-8")
        for sym in ("cs_native4k_full_blocks", "cs_native4k_page_checks", "cs_native4k_ready_blobs"):
            self.assertIn(f"extern unsigned long {sym} __attribute__ ((weak_import));", native_ufs)


class DriversAndCollectionIsolationTest(unittest.TestCase):
    def test_drivers_paths_and_cli(self) -> None:
        source, tree, ns = load_drivers_helpers()
        p4 = ns["profile_paths"]("4k")
        p16 = ns["profile_paths"]("mixed16k")

        self.assertEqual(p4["output"], Path("/build/native-kexts"))
        self.assertEqual(p4["include"], Path("/build/native-kexts/include"))
        self.assertEqual(p4["persistent_output"], Path("/build/persistent-kexts"))
        self.assertEqual(p4["tree"], Path("/work/out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837"))
        for key in ("input", "backlight", "video", "wifi", "bluetooth"):
            self.assertEqual(p4[f"gen_{key}"], Path(f"/build/{key}"))

        self.assertEqual(p16["output"], Path("/build/native-kexts-16k"))
        self.assertEqual(p16["include"], Path("/build/native-kexts-16k/include"))
        self.assertEqual(p16["persistent_output"], Path("/build/persistent-kexts-16k"))
        self.assertEqual(p16["tree"], Path("/work/out/x12377/build/xnu/native-16k-obj/DEVELOPMENT_ARM64_BCM2837"))
        for key in ("input", "backlight", "video", "wifi", "bluetooth"):
            self.assertEqual(p16[f"gen_{key}"], Path(f"/build/{key}-16k"))
            self.assertNotEqual(p4[f"gen_{key}"], p16[f"gen_{key}"])
        for key in ("output", "include", "persistent_output", "obj_name", "tree"):
            self.assertNotEqual(p4[key], p16[key])

        with self.assertRaises(ValueError):
            ns["profile_paths"]("64k")

        # CLI configures module globals dynamically; default is mixed16k.
        calls = []
        ns["sdk_headers"] = lambda: calls.append(("sdk_headers", ns["OUTPUT"], ns["PERSISTENT_OUTPUT"]))
        ns["display_abi"] = lambda: calls.append(("display_abi", ns["OUTPUT"]))
        ns["policy_driver"] = lambda: calls.append(("policy_driver", ns["OUTPUT"]))
        ns["mvp_group"] = lambda persistent=False: calls.append(("mvp_group", persistent, ns["OUTPUT"], ns["PERSISTENT_OUTPUT"]))

        ns["main"](["--prepare-only"])
        self.assertEqual(ns["PAGE_PROFILE"], "mixed16k")
        self.assertEqual(calls[-2:], [
            ("sdk_headers", Path("/build/native-kexts-16k"), Path("/build/persistent-kexts-16k")),
            ("display_abi", Path("/build/native-kexts-16k")),
        ])

        ns["main"](["--mvp-rw", "--page-profile", "mixed16k"])
        self.assertEqual(ns["PAGE_PROFILE"], "mixed16k")
        self.assertEqual(calls[-1], (
            "mvp_group", True, Path("/build/native-kexts-16k"), Path("/build/persistent-kexts-16k"),
        ))

        ns["main"](["--page-profile", "mixed16k", "--t1"])
        self.assertEqual(calls[-1], ("policy_driver", Path("/build/native-kexts-16k")))

        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                ns["main"](["--mvp-ro", "--mvp-rw"])
            with self.assertRaises(SystemExit):
                ns["main"](["--mvp-ro", "--page-profile", "64k"])

        # Ensure no stale hardcoded defaults remain inside drivers.py functions.
        funcs = {
            node.name: ast.get_source_segment(source, node) or ""
            for node in tree.body
            if isinstance(node, ast.FunctionDef)
        }
        self.assertNotIn("destination=OUTPUT", funcs["compile_driver"])
        self.assertIn("destination = OUTPUT if destination is None else Path(destination)", funcs["compile_driver"])
        self.assertNotIn("native-obj", funcs["_compile_objects"])
        self.assertNotIn("Path('/build/persistent-kexts')", funcs["storage_driver"])
        for fn, name in (("input_driver", "input"), ("backlight_driver", "backlight"),
                         ("video_driver", "video"), ("wifi_drivers", "wifi"), ("bluetooth_driver", "bluetooth")):
            self.assertNotIn(f"'/build/{name}", funcs[fn])

    def test_collection_paths_and_cli_wiring(self) -> None:
        source, tree, ns = load_collection_helpers()
        p4 = ns["profile_paths"]("4k")
        p16 = ns["profile_paths"]("mixed16k")

        self.assertEqual(p4["objects"], Path("/build/native-kexts"))
        self.assertEqual(p4["persistent_objects"], Path("/build/persistent-kexts"))
        self.assertEqual(p4["kernel"], Path("/work/out/k27/kernel.macho"))

        self.assertEqual(p16["objects"], Path("/build/native-kexts-16k"))
        self.assertEqual(p16["persistent_objects"], Path("/build/persistent-kexts-16k"))
        self.assertEqual(p16["kernel"], Path("/work/out/k27-16k/kernel.macho"))

        for key in ("objects", "persistent_objects", "kernel"):
            self.assertNotEqual(p4[key], p16[key])
        with self.assertRaises(ValueError):
            ns["profile_paths"]("64k")

        # Exercise main() argument handling and path resolution up to the temp git clone step.
        funcs = {
            node.name: ast.get_source_segment(source, node) or ""
            for node in tree.body
            if isinstance(node, ast.FunctionDef)
        }
        self.assertIn("parser.add_argument('--page-profile'", funcs["main"])
        self.assertNotIn("Path('/build/persistent-kexts')", funcs["main"])
        self.assertNotIn("WORK / 'out/k27/kernel.macho'", funcs["main"])
        self.assertNotIn("'--natives', OBJECTS", funcs["main"])
        self.assertIn("'--natives', objects", funcs["main"])
        self.assertIn("kernelcollection{kc_suffix}.bin", funcs["main"])
        self.assertIn("collection{kc_suffix}.log", funcs["main"])

        class StopAfterPaths(Exception):
            pass

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            keep_file = root / "keep.txt"
            keep_file.write_text("", encoding="utf-8")
            seen = []

            def capture_copyrights(specs, _driver_root):
                seen.append(list(specs))
                raise StopAfterPaths()

            _, _, col_ns = load_ast_functions(
                COLLECTION_PY,
                ("profile_paths", "module_selection", "main"),
                {
                    "argparse": __import__("argparse"),
                    "Path": Path,
                    "PAGE_PROFILES": ("4k", "mixed16k"),
                    "WORK": root,
                    "KEEP": keep_file,
                    "MODULES": ("ARMPlatformStandIn", "NativeUfs"),
                    "load_copyrights": capture_copyrights,
                    "tempfile": tempfile,
                },
            )
            probes = ("ARMPlatformStandIn", "NativeUfs", "MuyuCamera", "PianoDp")
            for argv, expected in (
                (["--peripheral-probes"], [Path("/build/native-kexts-16k") / (name + ".json") for name in probes]),
                (["--peripheral-probes", "--page-profile", "4k"],
                 [Path("/build/native-kexts") / (name + ".json") for name in probes]),
                ([], [Path("/build/native-kexts-16k/ARMPlatformStandIn.json"), Path("/build/native-kexts-16k/NativeUfs.json")]),
                (["--persistent-data"], [Path("/build/native-kexts-16k/ARMPlatformStandIn.json"), Path("/build/persistent-kexts-16k/NativeUfs.json")]),
                (["--page-profile", "4k"], [Path("/build/native-kexts/ARMPlatformStandIn.json"), Path("/build/native-kexts/NativeUfs.json")]),
                (["--persistent-data", "--page-profile", "4k"], [Path("/build/native-kexts/ARMPlatformStandIn.json"), Path("/build/persistent-kexts/NativeUfs.json")]),
                (["--page-profile", "mixed16k"], [Path("/build/native-kexts-16k/ARMPlatformStandIn.json"), Path("/build/native-kexts-16k/NativeUfs.json")]),
                (["--persistent-data", "--page-profile", "mixed16k"], [Path("/build/native-kexts-16k/ARMPlatformStandIn.json"), Path("/build/persistent-kexts-16k/NativeUfs.json")]),
            ):
                with self.assertRaises(StopAfterPaths):
                    col_ns["main"](argv)
                self.assertEqual(seen[-1], expected)
            with contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    col_ns["main"](["--page-profile", "64k"])


class ToolsBuildIsolationTest(unittest.TestCase):
    def setUp(self) -> None:
        self.build = runpy.run_path(str(BUILD_PY))

    def test_dry_run_4k_and_mixed16k_paths(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            ext_out = root / "out"
            ext_in = root / "in"
            for profile, persistent, expected_paths, expected_limit in (
                ("4k", False, "kernel=builder/out/k27/kernel.macho obj=builder/out/x12377/build/xnu/native-obj kexts=native-kexts kc=kernelcollection.bin", "655360"),
                ("4k", True, "kernel=builder/out/k27/kernel.macho obj=builder/out/x12377/build/xnu/native-obj kexts=persistent-kexts kc=kernelcollection-persistent.bin", "655360"),
                ("mixed16k", False, "kernel=builder/out/k27-16k/kernel.macho obj=builder/out/x12377/build/xnu/native-16k-obj kexts=native-kexts-16k kc=kernelcollection-16k.bin", "163840"),
                ("mixed16k", True, "kernel=builder/out/k27-16k/kernel.macho obj=builder/out/x12377/build/xnu/native-16k-obj kexts=persistent-kexts-16k kc=kernelcollection-16k-persistent.bin", "163840"),
            ):
                argv = [
                    sys.executable, "-B", str(BUILD_PY), "boot",
                    "--output", str(ext_out), "--inputs", str(ext_in),
                    "--page-profile", profile, "--dry-run",
                ]
                if persistent:
                    argv.append("--persistent-data")
                proc = subprocess.run(argv, capture_output=True, text=True)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn(f"page-profile={profile}", proc.stdout)
                self.assertIn(f"paths {expected_paths}", proc.stdout)
                self.assertIn(f"vm_compression_limit={expected_limit}", proc.stdout.strip().splitlines()[-1])

    def _seed_kernel_profile(self, sources: Path, profile: str, tool_ver: str) -> dict[str, Path]:
        suffix = self.build["profile_suffix"](profile)
        kdir = sources / f"out/k27{suffix}"
        kdir.mkdir(parents=True, exist_ok=True)
        kernel = kdir / "kernel.macho"
        kernel.write_bytes(profile.encode())
        (kdir / "kernel.inputs.sha256").write_text("inputs-" + profile, encoding="utf-8")
        tool_stamp = kdir / "kernel.toolchain.sha256"
        tool_stamp.write_text(tool_ver, encoding="utf-8")
        obj = sources / f"out/x12377/build/xnu/native{suffix}-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
        obj.parent.mkdir(parents=True, exist_ok=True)
        obj.write_bytes(b"obj-" + profile.encode())
        hdrs = sources / f"out/x12377/build/xnu/hdrs{suffix}-obj"
        hdrs.mkdir(parents=True, exist_ok=True)
        (hdrs / "stamp").write_text(profile, encoding="utf-8")
        fakeroot = sources / f"out/x12377/fakeroot{suffix}"
        fakeroot.mkdir(parents=True, exist_ok=True)
        (fakeroot / "hdr.h").write_text(profile, encoding="utf-8")
        plat = sources / f"out/x12377/un/build/platform-12377-arm64e{suffix}"
        plat.mkdir(parents=True, exist_ok=True)
        (plat / "lib.a").write_text(profile, encoding="utf-8")
        kexts = sources / f"out/x12377/native-kexts{suffix}"
        kexts.mkdir(parents=True, exist_ok=True)
        (kexts / "mod.o").write_text(profile, encoding="utf-8")
        return {"kernel": kernel, "tool_stamp": tool_stamp, "obj": obj, "hdrs": hdrs, "fakeroot": fakeroot, "plat": plat, "kexts": kexts}

    def _seed_build_prereqs(self, output: Path, inputs: Path) -> Path:
        pin = self.build["PIN"]
        sdk = inputs / pin["sdk"]["directory"]
        sdk.mkdir(parents=True, exist_ok=True)
        settings = sdk / "SDKSettings.json"
        settings.write_text("{}", encoding="utf-8")
        sdk_sha = hashlib.sha256(settings.read_bytes()).hexdigest()
        sources = output / "builder"
        (sources / "configs").mkdir(parents=True, exist_ok=True)
        (sources / "configs/env.lock.json").write_text(
            json.dumps({
                "git": {
                    "xnu": {"path": "out/x12377/xnu-m", "commit": "deadbeef"},
                    **{name: {"path": f"out/x12377/{name}"} for name in (
                        "refer-libdispatch", "refer-libplatform", "refer-AvailabilityVersions", "ArmCpu", "ArmDTPlatform"
                    )},
                },
                "toolchain": {"sdk": "sdk"},
            }),
            encoding="utf-8",
        )
        (sources / "compat/xnu-linux/linux").mkdir(parents=True, exist_ok=True)
        (sources / "compat/xnu-linux/linux/sources.json").write_text(
            json.dumps({"bootstrap_cmds-linux": {}, "cctools-port-linux": {}}),
            encoding="utf-8",
        )
        (sources / "sdk").mkdir(parents=True, exist_ok=True)
        (sources / "sdk/SDKSettings.json").write_text("{}", encoding="utf-8")
        (sources / "out/x12377/xnu-m/osfmk").mkdir(parents=True, exist_ok=True)
        xnu = sources / "out/k27/xnu"
        (xnu / ".git").mkdir(parents=True, exist_ok=True)
        (xnu / "keep.txt").write_text("shared-xnu", encoding="utf-8")
        (output / "downloads").mkdir(parents=True, exist_ok=True)
        (output / "downloads/keep.bin").write_bytes(b"dl")
        # Return adjusted PIN dict copy with matching sdk hash.
        patched_pin = dict(pin)
        patched_pin["sdk"] = dict(pin["sdk"], settings_sha256=sdk_sha)
        return patched_pin

    def test_build_kernel_fresh_replace_preserves_sibling_and_fails_closed_on_stale(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            output, inputs = root / "out", root / "in"
            patched_pin = self._seed_build_prereqs(output, inputs)
            sources = output / "builder"
            globs = self.build["build_kernel_fresh"].__globals__
            with mock.patch.dict(globs, {"PIN": patched_pin}):
                tv4 = self.build["kernel_toolchain_version"]("4k")
                tv16 = self.build["kernel_toolchain_version"]("mixed16k")
            p4 = self._seed_kernel_profile(sources, "4k", tv4)
            p16 = self._seed_kernel_profile(sources, "mixed16k", tv16)
            w16 = sources / "k27/x12377-16k"
            w16.mkdir(parents=True, exist_ok=True)
            (w16 / "env.sh").write_text("# wrapper", encoding="utf-8")
            pinned_env = sources / "k27/x12377/env.sh"
            pinned_env.parent.mkdir(parents=True, exist_ok=True)
            pinned_env.write_text("# pinned", encoding="utf-8")
            container_calls = []
            with (
                mock.patch.dict(globs, {
                    "PIN": patched_pin,
                    "checkout": lambda *a, **kw: None,
                    "stage_file": lambda *a, **kw: None,
                    "container_image": lambda: "fake-img",
                    "in_container": lambda *a: container_calls.append(a[3:]),
                }),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                # Replacing mixed16k preserves all 4k artifacts, shared xnu, downloads, and pinned k27/x12377.
                self.build["build_kernel_fresh"](output, inputs, replace=True, page_profile="mixed16k")
                self.assertEqual(container_calls[-1], ("kernel.py", "--page-profile", "mixed16k"))
                for path in p4.values():
                    self.assertTrue(path.exists(), f"4k artifact wiped: {path}")
                self.assertTrue((sources / "out/k27/xnu/keep.txt").is_file())
                self.assertTrue((output / "downloads/keep.bin").is_file())
                self.assertTrue(pinned_env.is_file())
                self.assertFalse(p16["kernel"].exists())
                self.assertFalse(w16.exists())
                self.assertEqual((sources / "out/k27-16k/kernel.toolchain.sha256").read_text(), tv16)

                # Re-seed mixed16k, then replace 4k: preserves mixed16k and shared xnu.
                p16 = self._seed_kernel_profile(sources, "mixed16k", tv16)
                self.build["build_kernel_fresh"](output, inputs, replace=True, page_profile="4k")
                self.assertEqual(container_calls[-1], ("kernel.py", "--page-profile", "4k"))
                for path in p16.values():
                    self.assertTrue(path.exists(), f"mixed16k artifact wiped: {path}")
                self.assertTrue((sources / "out/k27/xnu/keep.txt").is_file())
                self.assertFalse(p4["kernel"].exists())
                self.assertEqual((sources / "out/k27/kernel.toolchain.sha256").read_text(), tv4)

                # Stale sibling toolchain stamp must fail closed without destroying sibling outputs.
                p4 = self._seed_kernel_profile(sources, "4k", "stale-tool-ver")
                with self.assertRaisesRegex(SystemExit, "Cannot replace shared"):
                    self.build["build_kernel_fresh"](output, inputs, replace=True, page_profile="mixed16k")
                self.assertTrue(p4["kernel"].is_file())

        # When only shared out/k27/xnu exists (no 4k outputs), mixed16k replace=True cleans sources + downloads.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            output, inputs = root / "out", root / "in"
            patched_pin = self._seed_build_prereqs(output, inputs)
            sources = output / "builder"
            self.assertFalse(self.build["has_profile_kernel_outputs"](sources, "4k"))
            calls = []
            globs = self.build["build_kernel_fresh"].__globals__
            with mock.patch.dict(globs, {
                "PIN": patched_pin,
                "checkout": lambda *a, **kw: calls.append("checkout"),
                "stage_file": lambda *a, **kw: None,
                "container_image": lambda: "fake-img",
                "in_container": lambda *a: calls.append(a[3:]),
                "run": lambda *a, **kw: None,
            }):
                # Recreate minimal metadata after rmtree inside mocked checkout.
                def fake_checkout(name, *_a, **_kw):
                    if name == "builder":
                        self._seed_build_prereqs(output, inputs)
                with (
                    mock.patch.dict(globs, {"checkout": fake_checkout}),
                    contextlib.redirect_stdout(io.StringIO()),
                ):
                    self.build["build_kernel_fresh"](output, inputs, replace=True, page_profile="mixed16k")
            self.assertEqual(calls[-1], ("kernel.py", "--page-profile", "mixed16k"))

    def test_ensure_kernel_incremental_isolation_and_refresh_headers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            output, inputs = root / "out", root / "in"
            sources = output / "builder"
            tv4 = self.build["kernel_toolchain_version"]("4k")
            tv16 = self.build["kernel_toolchain_version"]("mixed16k")
            self._seed_kernel_profile(sources, "4k", tv4)
            p16 = self._seed_kernel_profile(sources, "mixed16k", tv16)
            (sources / "out/k27/xnu/.git").mkdir(parents=True, exist_ok=True)
            (inputs / "git/xnu").mkdir(parents=True, exist_ok=True)
            container_calls = []
            globs = self.build["ensure_kernel"].__globals__
            with (
                mock.patch.dict(globs, {
                    "container_image": lambda: "fake-img",
                    "in_container": lambda *a: container_calls.append(a[3:]),
                    "run": lambda *a, **kw: None,
                }),
                mock.patch.object(subprocess, "check_output", return_value=""),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                self.build["ensure_kernel"](output, inputs, page_profile="mixed16k")
            # Shared xnu had no diff for mixed16k while 4k outputs exist -> refresh headers defensively.
            self.assertEqual(container_calls, [("kernel.py", "--incremental", "--refresh-headers", "--page-profile", "mixed16k")])
            self.assertEqual((sources / "out/k27-16k/kernel.inputs.sha256").read_text(), self.build["kernel_version"]("mixed16k"))
            self.assertEqual((sources / "out/k27-16k/kernel.toolchain.sha256").read_text(), tv16)
            # 4k stamps were not touched.
            self.assertEqual((sources / "out/k27/kernel.inputs.sha256").read_text(), "inputs-4k")
            self.assertTrue(p16["kernel"].is_file())

    def test_collection_and_display_abi_forwarding_and_stamps(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            output, inputs = root / "out", root / "in"
            vendor = inputs / "vendor"
            vendor.mkdir(parents=True)
            for name in self.build["REQUIRED_VENDOR"]:
                (vendor / name).write_bytes(b"fw")
            (output / "driver-inputs").mkdir(parents=True)
            (output / "driver-inputs/desktop_collection.bin").write_bytes(b"base")
            (output / "driver-inputs/display_reference.bin").write_bytes(b"ref")

            calls = []
            abi_calls = []
            globs = self.build["collection"].__globals__
            with mock.patch.dict(globs, {
                "ensure_kernel": lambda *a, **kw: calls.append(("kernel", kw.get("page_profile"))),
                "ensure_mac_sdk": lambda *a, **kw: None,
                "ensure_display_abi": lambda *a, **kw: abi_calls.append(kw.get("page_profile")),
                "container_image": lambda: "fake-img",
                "in_container": lambda *a: calls.append(a[3:]),
            }):
                self.build["collection"](output, inputs, persistent=False, page_profile="4k")
                self.build["collection"](output, inputs, persistent=True, page_profile="mixed16k")

            self.assertEqual(abi_calls, ["4k", "mixed16k"])
            self.assertEqual(calls, [
                ("kernel", "4k"),
                ("drivers.py", "--mvp-ro", "--page-profile", "4k"),
                ("collection.py", "--page-profile", "4k"),
                ("kernel", "mixed16k"),
                ("drivers.py", "--mvp-rw", "--page-profile", "mixed16k"),
                ("collection.py", "--persistent-data", "--page-profile", "mixed16k"),
            ])
            self.assertTrue((output / "native-kexts/mvp.sha256").is_file())
            self.assertTrue((output / "persistent-kexts-16k/mvp.sha256").is_file())
            self.assertFalse((output / "persistent-kexts/mvp.sha256").exists())
            self.assertFalse((output / "native-kexts-16k/mvp.sha256").exists())

            # ensure_display_abi writes isolated stamp and forwards --page-profile only for mixed16k.
            abi_dir = output / "driver-inputs"
            (output / "native-kexts/include").mkdir(parents=True, exist_ok=True)
            (output / "native-kexts/include/IOMobileFramebufferABI.h").write_text("4k", encoding="utf-8")
            apple = __import__("tomllib").loads((REPO / "pins/apple.lock.toml").read_text())
            pin = self.build["PIN"]
            for key in ("display_reference", "desktop_collection"):
                p = pin[key]
                member = next(m for m in apple["member"] if m["file"] == p["member"] and m["source"] == p["build"])
                local = inputs / "apple" / p["build"] / member["file"]
                local.parent.mkdir(parents=True, exist_ok=True)
                data = b"apple-" + key.encode()
                local.write_bytes(data)
                member_sha = hashlib.sha256(data).hexdigest()
                target = abi_dir / "apple" / p["build"] / member["file"]
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
                member["sha256"] = member_sha
            prep_calls = []
            with mock.patch.dict(globs, {
                "ensure_mac_sdk": lambda *a, **kw: None,
                "checkout": lambda *a, **kw: None,
                "container_image": lambda: "fake-img",
                "in_container": lambda *a: prep_calls.append(a[3:]),
                "tomllib": type("T", (), {"loads": staticmethod(lambda _s: apple)}),
            }):
                abi_key = self.build["display_abi_version"]()
                (abi_dir / ".display-abi.sha256").write_text(abi_key, encoding="utf-8")
                (output / "builder/configs").mkdir(parents=True, exist_ok=True)
                (output / "builder/configs/sources.lock.json").write_text(json.dumps({"sources": {"lzfse": {}}}), encoding="utf-8")
                self.build["ensure_display_abi"](output, inputs, need_header=True, page_profile="4k")
                self.assertEqual(prep_calls, [])
                self.build["ensure_display_abi"](output, inputs, need_header=True, page_profile="mixed16k")
                self.assertEqual(prep_calls, [("drivers.py", "--prepare-only", "--page-profile", "mixed16k")])
                self.assertTrue((abi_dir / ".display-abi-16k.sha256").is_file())

    def test_pack_boot_isolates_mixed16k_kc_image_and_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            out_dir, in_dir = root / "out", root / "in"
            mem = root / "mem.json"
            dtb = root / "muyu.dtb"
            mem.write_text("{}", encoding="utf-8")
            oracle = runpy.run_path(str(REPO / "tests/boot/muyu_memory_oracle.py"))
            dtb.write_bytes(
                oracle["build_fdt"](
                    (
                        "",
                        [("#address-cells", oracle["u32"](2)), ("#size-cells", oracle["u32"](2))],
                        [
                            ("ddr-regions", [], []),
                            ("memory", [("device_type", b"memory\0"), ("reg", oracle["reg_pairs"]((0, 0)))], []),
                            ("chosen", [("stdout-path", b"/soc/uart\0")], []),
                        ],
                    )
                )
            )
            (out_dir / "boot-inputs/tools/usr/bin").mkdir(parents=True)
            (out_dir / "boot-inputs/tools/usr/bin/dtc").write_bytes(b"")
            pin = self.build["PIN"]
            (out_dir / "boot-inputs/tools/.dtc-inputs.sha256").write_text(
                pin["dtc"]["sha256"] + pin["libfdt"]["sha256"], encoding="utf-8"
            )
            captured = []

            def fake_run(*args, **kwargs):
                cmd = [str(a) for a in args]
                captured.append(cmd)
                stage = Path(next(c for c in cmd if c.endswith(":/boot-output")).split(":", 1)[0])
                out_name = Path(cmd[cmd.index("--output") + 1]).name
                bundle_name = Path(cmd[cmd.index("--esp-bundle") + 1]).name
                (stage / out_name).write_bytes(b"img")
                (stage / bundle_name).write_bytes(b"bin")

            globs = self.build["pack_boot"].__globals__
            with (
                mock.patch.dict(globs, {
                    "run": fake_run,
                    "container_image": lambda: "fake-img",
                    "build_jobs": lambda: "1",
                    "verify_packed_boot_memory": lambda *a, **kw: None,
                }),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                self.build["pack_boot"](out_dir, in_dir, mem, dtb, esp=True, persistent=True, page_profile="4k")
                self.build["pack_boot"](out_dir, in_dir, mem, dtb, esp=True, persistent=True, page_profile="mixed16k")

            c4, c16 = captured
            self.assertEqual(c4[c4.index("--kc") + 1], "/build/kernelcollection-persistent.bin")
            self.assertEqual(c4[c4.index("--output") + 1], "/boot-output/boot-esp-persistent.img")
            self.assertEqual(c4[c4.index("--esp-bundle") + 1], "/boot-output/BOOT.BIN")
            self.assertTrue((out_dir / "boot-esp-persistent.img").is_file())
            self.assertTrue((out_dir / "BOOT.BIN").is_file())

            self.assertEqual(c16[c16.index("--kc") + 1], "/build/kernelcollection-16k-persistent.bin")
            self.assertEqual(c16[c16.index("--output") + 1], "/boot-output/boot-esp-16k-persistent.img")
            self.assertEqual(c16[c16.index("--esp-bundle") + 1], "/boot-output/BOOT-16k.BIN")
            self.assertTrue((out_dir / "boot-esp-16k-persistent.img").is_file())
            self.assertTrue((out_dir / "BOOT-16k.BIN").is_file())


if __name__ == "__main__":
    unittest.main()
