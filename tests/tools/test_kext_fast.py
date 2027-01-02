#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for tools/build --kext-fast, drivers.py --kext, and tools/esp-image --vpu-fw."""
from __future__ import annotations

import ast
import contextlib
import hashlib
import io
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
BUILD_PATH = REPO / "tools/build"
DRIVERS_PATH = REPO / "tools/build-support/drivers.py"
ESP_IMAGE_PATH = REPO / "tools/esp-image"


def _make_fake_cached_output(output: Path, *, persistent: bool = True) -> None:
    (output / "builder/.git").mkdir(parents=True, exist_ok=True)
    (output / "builder/scripts").mkdir(parents=True, exist_ok=True)
    (output / "builder/scripts/fileset_kc.py").write_text("# stub\n", encoding="utf-8")
    (output / "builder/out/k27").mkdir(parents=True, exist_ok=True)
    (output / "builder/out/k27/kernel.macho").write_bytes(b"kernel")
    recipe_dir = output / "builder/out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837"
    (recipe_dir / "iokit/DEVELOPMENT").mkdir(parents=True, exist_ok=True)
    (recipe_dir / "bsd/DEVELOPMENT").mkdir(parents=True, exist_ok=True)
    (recipe_dir / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").write_text("[]", encoding="utf-8")
    (recipe_dir / "bsd/DEVELOPMENT/bsd_init.o.json").write_text("[]", encoding="utf-8")

    (output / "driver-inputs/MacOSX26.5.sdk").mkdir(parents=True, exist_ok=True)
    (output / "driver-inputs/desktop_collection.bin").write_bytes(b"base")
    (output / "driver-inputs/display_reference.bin").write_bytes(b"ref")
    (output / "native-kexts/include").mkdir(parents=True, exist_ok=True)
    (output / "native-kexts/include/IOMobileFramebufferABI.h").write_text("// abi\n", encoding="utf-8")

    build_mod = runpy.run_path(str(BUILD_PATH))
    for name in build_mod["KEXT_MODULES"]:
        sub = "persistent-kexts" if (persistent and name == "NativeUfs") else "native-kexts"
        kdir = output / sub
        kdir.mkdir(parents=True, exist_ok=True)
        if name == "PianoUsbHostStackA2":
            (kdir / f"{name}.json").write_text(json.dumps({"name": name}), encoding="utf-8")
            continue
        obj_dir = kdir / name
        obj_dir.mkdir(parents=True, exist_ok=True)
        obj_file = obj_dir / f"{name}.o"
        obj_file.write_bytes(b"obj")
        objs_json = obj_dir / "objects.json"
        objs_json.write_text(json.dumps([f"/build/{sub}/{name}/{name}.o"]), encoding="utf-8")
        (kdir / f"{name}.json").write_text(
            json.dumps({"name": name, "objects": f"/build/{sub}/{name}/objects.json"}),
            encoding="utf-8",
        )


class KextFastBuildTests(unittest.TestCase):
    def test_parse_and_detect_targets(self) -> None:
        ns = runpy.run_path(str(BUILD_PATH))
        self.assertEqual(
            ns["parse_fast_kext_names"](["MuyuBacklight,MuyuGpu", "MuyuBacklight", "PianoUsbHostStackA2"]),
            ["MuyuBacklight", "MuyuGpu", "PianoUsbHostStackA2"],
        )
        with self.assertRaises(ValueError):
            ns["parse_fast_kext_names"](["NoSuchKext"])

        fake_checker = {
            "collect_changed_paths": lambda repo, kext_base=None, kext_ref=None: (
                ["drivers/board/muyu/backlight/MuyuBacklight.cpp", "boards/muyu/gop.toml"],
                "fake-scope",
            ),
            "map_paths_to_kexts": lambda files: {"MuyuBacklight": {"drivers/board/muyu/backlight/MuyuBacklight.cpp"}},
        }
        with mock.patch.dict(ns["detect_kext_fast_targets"].__globals__, {"runpy": mock.Mock(run_path=lambda _: fake_checker)}):
            selected, desc = ns["detect_kext_fast_targets"](kext_base="HEAD~1")
        self.assertEqual(desc, "fake-scope")
        self.assertEqual(selected, ["PianoDpu", "NativeGopDisplay", "MuyuBacklight"])

    def test_turnip_fast_build_relinks_matching_gpu_peer(self) -> None:
        ns = runpy.run_path(str(BUILD_PATH))
        for path, expected in (
            ("userland/metal/mesa/series", ["MuyuGpu"]),
            ("userland/metal/driver/Device.mm", ["MuyuGpu"]),
            ("userland/metal/backend/a735_geometry.h", ["MuyuGpu"]),
            ("drivers/soc/gpu/gpu_abi.h", ["MuyuGpu"]),
            ("userland/metal/tests/test_metal_geometry.cc", []),
            ("userland/metal-probe/a735-geometry.mm", []),
        ):
            with self.subTest(path=path):
                checker = {
                    "collect_changed_paths": lambda *a, **kw: ([path], "fixture"),
                    "map_paths_to_kexts": lambda _: {},
                }
                fake_runpy = mock.Mock(run_path=lambda _: checker)
                with mock.patch.dict(ns["detect_kext_fast_targets"].__globals__, {"runpy": fake_runpy}):
                    selected, _ = ns["detect_kext_fast_targets"](kext_base="HEAD~1")
                    self.assertEqual(selected, expected)

    def test_verify_cached_kexts_requires_kernel_and_unmodified_objects(self) -> None:
        ns = runpy.run_path(str(BUILD_PATH))
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            _make_fake_cached_output(out, persistent=True)
            ns["_verify_cached_kexts"](out, page_profile="4k", persistent=True, rebuild_kexts=["MuyuBacklight"])

            # Missing an unmodified kext .o fails closed unless it is in rebuild_kexts.
            (out / "native-kexts/MuyuGpu/MuyuGpu.o").unlink()
            with self.assertRaises(SystemExit):
                ns["_verify_cached_kexts"](out, page_profile="4k", persistent=True, rebuild_kexts=["MuyuBacklight"])
            ns["_verify_cached_kexts"](out, page_profile="4k", persistent=True, rebuild_kexts=["MuyuBacklight", "MuyuGpu"])

            # Missing kernel.macho always fails closed.
            (out / "builder/out/k27/kernel.macho").unlink()
            with self.assertRaises(SystemExit):
                ns["_verify_cached_kexts"](out, page_profile="4k", persistent=True, rebuild_kexts=["MuyuBacklight", "MuyuGpu"])

    def test_collection_kext_fast_skips_kernel_and_rebuilds_only_selected_kext(self) -> None:
        ns = runpy.run_path(str(BUILD_PATH))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = root / "out"
            inputs = root / "inputs"
            _make_fake_cached_output(out, persistent=True)
            (inputs / "vendor").mkdir(parents=True)
            for name in ns["REQUIRED_VENDOR"]:
                (inputs / "vendor" / name).write_bytes(b"fw-" + name.encode())
            (out / "builder/out/k27/kernel.inputs.sha256").write_text(ns["kernel_version"]("4k"), encoding="utf-8")

            calls: list[tuple] = []
            globs = ns["collection_kext_fast"].__globals__
            with (
                mock.patch.dict(globs, {
                    "ensure_kernel": lambda *a, **kw: (_ for _ in ()).throw(AssertionError("kernel must not rebuild")),
                    "build_kernel_fresh": lambda *a, **kw: (_ for _ in ()).throw(AssertionError("kernel must not rebuild")),
                    "ensure_display_abi": lambda *a, **kw: (_ for _ in ()).throw(AssertionError("ABI cached")),
                    "ensure_mac_sdk": lambda *a, **kw: None,
                    "container_image": lambda: "fake-image",
                    "in_container": lambda *args: calls.append(args),
                }),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                selected, _ = ns["collection_kext_fast"](
                    out, inputs, persistent=True, page_profile="4k", kext_names=["MuyuBacklight"],
                )

            self.assertEqual(selected, ["MuyuBacklight"])
            self.assertEqual(len(calls), 2)
            self.assertEqual(calls[0][3:], ("drivers.py", "--mvp-rw", "--page-profile", "4k", "--kext=MuyuBacklight"))
            self.assertEqual(calls[1][3:], ("collection.py", "--persistent-data", "--page-profile", "4k"))

    def test_cli_validation_rejects_invalid_kext_fast_combinations(self) -> None:
        ns = runpy.run_path(str(BUILD_PATH))
        for bad in (
            ["kernel", "--kext-fast", "--output", "/tmp/x", "--inputs", "/tmp/y"],
            ["boot", "--kext-base", "HEAD~1", "--output", "/tmp/x", "--inputs", "/tmp/y"],
            ["boot", "--kext-name", "MuyuBacklight", "--output", "/tmp/x", "--inputs", "/tmp/y"],
            ["boot", "--kext-fast", "--esp", "--esp-image", "a.img", "--esp-image", "b.img",
             "--output", "/tmp/x", "--inputs", "/tmp/y"],
        ):
            with (
                mock.patch.object(sys, "argv", ["tools/build", *bad]),
                contextlib.redirect_stderr(io.StringIO()),
                self.assertRaises(SystemExit) as ctx,
            ):
                ns["main"]()
            self.assertEqual(ctx.exception.code, 2, bad)

    def test_drivers_py_mvp_group_filters_only_selected_kext(self) -> None:
        source = DRIVERS_PATH.read_text(encoding="utf-8")
        tree = ast.parse(source, filename=str(DRIVERS_PATH))
        wanted = [
            node for node in tree.body
            if (isinstance(node, ast.FunctionDef) and node.name in ("parse_kext_filter", "mvp_group"))
            or (isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name) and node.targets[0].id == "MVP_KEXTS")
        ]
        calls: list[str] = []
        ns = {
            "platform_standin": lambda: calls.append("ARMPlatformStandIn"),
            "storage_driver": lambda persistent=False: calls.append(f"NativeUfs:{persistent}"),
            "ramblock_driver": lambda: calls.append("NativeRamBlock"),
            "dpu_driver": lambda: calls.append("PianoDpu"),
            "display_gop": lambda: calls.append("NativeGopDisplay"),
            "null_ethernet": lambda: calls.append("PianoNullEthernet"),
            "software_aes": lambda: calls.append("SoftwareAES"),
            "touch_driver": lambda: calls.append("MuyuTouch"),
            "input_driver": lambda: calls.append("PianoInput"),
            "keyboard_driver": lambda: calls.append("MuyuKeyboard"),
            "sensors_driver": lambda: calls.append("MuyuSensors"),
            "backlight_driver": lambda: calls.append("MuyuBacklight"),
            "policy_driver": lambda: calls.append("Sm8750Policy"),
            "devproxy_driver": lambda: calls.append("MuyuDevProxy"),
            "thermal_driver": lambda: calls.append("MuyuThermal"),
            "gpu_driver": lambda: calls.append("MuyuGpu"),
            "video_driver": lambda persistent: calls.append(f"PianoVideo:{persistent}"),
            "cdsp_driver": lambda: calls.append("MuyuCdsp"),
            "adsp_driver": lambda: calls.append("MuyuAdspCore"),
            "audio_drivers": lambda sel=None: calls.append(f"audio:{sorted(sel)}"),
            "power_driver": lambda: calls.append("MuyuPower"),
            "usb_host_drivers": lambda sel=None: calls.append(f"usb:{sorted(sel)}"),
            "wifi_drivers": lambda sel=None: calls.append(f"wifi:{sorted(sel)}"),
            "bluetooth_driver": lambda: calls.append("Sm8750Bluetooth"),
        }
        exec(compile(ast.Module(body=wanted, type_ignores=[]), str(DRIVERS_PATH), "exec"), ns)
        ns["mvp_group"](persistent=True, kexts=ns["parse_kext_filter"](["MuyuBacklight", "PianoWifiEthernet"]))
        self.assertEqual(calls, ["MuyuBacklight", "wifi:['MuyuBacklight', 'PianoWifiEthernet']"])

        calls.clear()
        ns["mvp_group"](persistent=False, kexts=ns["parse_kext_filter"](["MuyuCdsp"]))
        self.assertEqual(calls, ["MuyuCdsp"])

    def test_esp_image_embeds_vpu_fw_and_checks_geometry(self) -> None:
        ns = runpy.run_path(str(ESP_IMAGE_PATH))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bundle = root / "BOOT.BIN"
            vpu = root / "vpu30_2v.mbn"
            out_img = root / "esp.img"
            bundle.write_bytes(b"BOOTDATA")
            vpu.write_bytes(b"VPUDATA")

            boot_sector = bytearray(4096)
            struct.pack_into("<H", boot_sector, 11, 4096)
            boot_sector[13] = 2
            struct.pack_into("<H", boot_sector, 14, 32)
            boot_sector[16] = 2
            struct.pack_into("<I", boot_sector, 32, 262144)
            struct.pack_into("<I", boot_sector, 36, 128)

            cmds: list[list[str]] = []

            def fake_run(cmd, check=False):
                cmds.append([str(c) for c in cmd])
                if cmd[0] == "mformat":
                    img_path = Path(cmd[2])
                    with img_path.open("wb") as fh:
                        fh.write(boot_sector)
                        fh.truncate(262144 * 4096)
                return subprocess.CompletedProcess(cmd, 0)

            class FakePopen:
                def __init__(self, cmd, stdout=None):
                    cmds.append([str(c) for c in cmd])
                    target = cmd[3]
                    payload = vpu.read_bytes() if "vpu30_2v.mbn" in target else bundle.read_bytes()
                    self.stdout = io.BytesIO(payload)

                def __enter__(self):
                    return self

                def __exit__(self, *exc):
                    return False

                def wait(self):
                    return 0

            with (
                mock.patch.object(sys, "argv", [
                    "tools/esp-image", str(bundle), str(out_img),
                    "--blocks", "262144", "--first-lba", "18690048", "--vpu-fw", str(vpu),
                ]),
                mock.patch.dict(ns["main"].__globals__, {
                    "subprocess": mock.Mock(run=fake_run, Popen=FakePopen),
                }),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                ns["main"]()

            self.assertTrue(out_img.is_file())
            self.assertIn(["mformat", "-i", mock.ANY, "-C", "-F", "-S", "5", "-M", "4096",
                           "-T", "262144", "-h", "1", "-s", "1", "-c", "2", "-H", "18690048", "-v", "MACOS_ESP", "::"], cmds)
            mmd_targets = [c[3] for c in cmds if c[0] == "mmd"]
            self.assertEqual(mmd_targets, [
                "::/EFI",
                "::/EFI/DARWIN",
                "::/EFI/UniXNU",
                "::/EFI/UniXNU/firmware",
                "::/EFI/UniXNU/firmware/PianoVideo",
            ])
            mcopy_cmds = [c for c in cmds if c[0] == "mcopy"]
            self.assertEqual(mcopy_cmds[0][4], "::/EFI/DARWIN/BOOT.BIN")
            self.assertEqual(mcopy_cmds[2][4], "::/EFI/UniXNU/firmware/PianoVideo/vpu30_2v.mbn")


if __name__ == "__main__":
    unittest.main()
