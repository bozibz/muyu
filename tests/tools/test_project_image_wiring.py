#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure synthetic integration tests for boot-stage-darwin muyu sync and --project-image wiring."""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
import uuid

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
IMAGE_DIR = REPO_ROOT / "image"
if str(IMAGE_DIR) not in sys.path:
    sys.path.insert(0, str(IMAGE_DIR))
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import packed_ramdisk  # noqa: E402
import project_overlay  # noqa: E402
import trust_gate  # noqa: E402

MUYU_STAGE_FILES = (
    "MuyuMemoryFdt.h",
    "MuyuMemoryFdt.c",
    "MuyuBoardReserved.h",
    "MuyuMemoryHandoff.h",
    "MuyuMemoryHandoff.c",
)


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def make_memory_map(path: Path) -> Path:
    """Write a minimal valid synthetic memory map JSON matching tools/muyu-memory.py."""
    data = {
        "banks": [[0x80000000, 0x100000000], [0x880000000, 0xA00000000]],
        "granted": [[0x80000000, 0xFF000000], [0x880000000, 0xA00000000]],
        "reserved": [[0x9919c000, 0x9989c000]],
    }
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def make_dbrdisk1(logical_bytes: int, extents: list[tuple[int, bytes]]) -> bytes:
    """Build a valid DBRDISK1 packed image without writing a huge sparse raw file."""
    header = struct.pack("<8sIIQQ", b"DBRDISK1", 1, packed_ramdisk.PAGE, logical_bytes, len(extents))
    table = b"".join(struct.pack("<QQ", off, len(data)) for off, data in extents)
    payload = b"".join(data for _, data in extents)
    blob = header + table + payload
    packed_ramdisk.regions(blob)
    return blob


def make_v2_trustcache(entries: list[tuple[str, int]], *, ns: str = "synthetic-wiring:") -> bytes:
    ordered = sorted(set(entries))
    raw = b"".join(bytes.fromhex(h) + bytes([t, 0, 0, 0]) for h, t in ordered)
    ident = uuid.uuid5(uuid.NAMESPACE_URL, ns + hashlib.sha256(raw).hexdigest())
    mod = struct.pack("<I16sI", 2, ident.bytes, len(ordered)) + raw
    return struct.pack("<2I", 1, 8) + mod


def make_minimal_fileset_kc() -> bytes:
    """Minimal MH_FILESET 64-bit Mach-O header recognized by image/trust_gate.py:payload()."""
    return struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, 0, 0, 0, 0) + b"\x00" * 32


def make_synthetic_firmware_tree(root: Path) -> Path:
    board = root / "Platforms/Xiaomi/muyuPkg"
    (board / "Library/MemoryMapLib").mkdir(parents=True)
    (board / "muyu.dsc").write_text(
        "[Components]\n  muyuPkg/Diagnostic/Banner.inf\n", encoding="utf-8"
    )
    (board / "muyu.fdf").write_text(
        "  APRIORI DXE {\n    INF muyuPkg/Diagnostic/Banner.inf\n  }\n"
        "  INF muyuPkg/Diagnostic/Banner.inf\n",
        encoding="utf-8",
    )
    (board / "Library/MemoryMapLib/MemoryMapLib.c").write_text(
        '  {"Stage0_Mailbox", 0x9919C000, 0x00700000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},\n'
        "  // Other Memory Regions\n",
        encoding="utf-8",
    )
    laff = root / "Mu_Basecore/MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c"
    laff.parent.mkdir(parents=True)
    laff.write_text("/* synthetic */\n", encoding="utf-8")
    unixnu_lib = root / "package/UniXNUPkg/Library/UniXNULib"
    unixnu_lib.mkdir(parents=True)
    (unixnu_lib / "Config.c").write_text(
        '  "title = \\"OnePlus Pad 2 Pro\\"\\n"\n', encoding="utf-8"
    )
    sec = root / "Silicon/Qualcomm/PalawanPkg/Library/PlatformSecLib/PlatformSec.c"
    sec.parent.mkdir(parents=True)
    sec.write_text("  if (!MapDiagnosticMailbox(box)) return;\n", encoding="utf-8")
    return root


def parse_bundle(blob: bytes) -> tuple[list[bytes], bytes]:
    sizes = struct.unpack_from("<4I", blob, 0)
    cmd = blob[16:1040].split(b"\x00", 1)[0]
    parts = []
    at = 1040
    for size in sizes:
        parts.append(blob[at : at + size])
        at += size
    assert at == len(blob)
    return parts, cmd


class SyntheticBootBuildMixin:
    """Invoke tools/boot-build-kc.py main() with host-unavailable shim/write_v2 stubbed."""

    @staticmethod
    def _fake_shim(work, fd_size, config, args, *, main=None, appended_bytes=0):
        return bytearray(b"SHIM" + b"\x00" * 60)

    @staticmethod
    def _fake_write_v2(path, prefix, payload, dtb):
        length = len(prefix) + len(payload)
        header = bytearray(4096)
        header[:8] = b"ANDROID!"
        struct.pack_into("<I", header, 8, length)
        with Path(path).open("xb") as f:
            for block in (header, prefix, payload, bytes(-length % 4096), dtb, bytes(-len(dtb) % 4096)):
                f.write(block)

    def run_kc_packer(self, argv: list[str], *, shim_fn=None) -> tuple[int, str, str]:
        orig_run_path = runpy.run_path
        fake_diag = {
            "shim": shim_fn or self._fake_shim,
            "write_v2": self._fake_write_v2,
        }

        def patched_run_path(path_name, *args, **kwargs):
            if Path(path_name).name == "boot-build-diagnostics.py":
                return fake_diag
            return orig_run_path(path_name, *args, **kwargs)

        out = io.StringIO()
        err = io.StringIO()
        code = 0
        kc_mod = orig_run_path(str(TOOLS_DIR / "boot/boot-build-kc.py"))
        with (
            mock.patch.object(runpy, "run_path", side_effect=patched_run_path),
            mock.patch.object(sys, "argv", ["boot-build-kc.py", *argv]),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(err),
        ):
            try:
                kc_mod["main"]()
            except SystemExit as exc:
                if exc.code is None:
                    code = 0
                elif isinstance(exc.code, int):
                    code = exc.code
                else:
                    err.write(str(exc.code) + "\n")
                    code = 1
        return code, out.getvalue(), err.getvalue()

    def make_kc_inputs(self, root: Path) -> dict[str, Path]:
        kc = root / "kc.bin"
        fd = root / "muyu.fd"
        dtb = root / "muyu.dtb"
        mem = make_memory_map(root / "muyu-memory.json")
        kc.write_bytes(make_minimal_fileset_kc())
        fd.write_bytes(b"FD" * 2048)
        # Minimal valid pre-ABL stock DTB so pack_boot's live-FDT guard accepts the fixture.
        oracle = runpy.run_path(str(REPO_ROOT / "tests/boot/muyu_memory_oracle.py"))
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
        return {
            "kc": kc,
            "fd": fd,
            "dtb": dtb,
            "mem": mem,
            "adt_tools": TOOLS_DIR / "k27/adt",
        }

    def make_overlay_fixture(self, root: Path) -> dict[str, object]:
        base = self.make_kc_inputs(root)
        # Logical size > 2 GiB exercises the real SHNGSEED2 seedIdentity contract.
        seed_logical = 3 * 1024**3
        seed_page = b"SEEDPAGE" + bytes(packed_ramdisk.PAGE - 8)
        proj_page = b"PROJDATA" + bytes(packed_ramdisk.PAGE - 8)
        seed_blob = make_dbrdisk1(seed_logical, [(0, seed_page)])
        proj_blob = make_dbrdisk1(4 * packed_ramdisk.PAGE, [(0, proj_page)])

        seed_path = root / "seed.img"
        proj_path = root / "project.img"
        root_img = root / "root.img"
        seed_path.write_bytes(seed_blob)
        proj_path.write_bytes(proj_blob)
        root_img.write_bytes(b"SYNTHROOT" + b"\x00" * 4087)

        root_hash = "11" * 20
        data_hash = "22" * 20
        proj_hash = "33" * 20
        records = [
            {"path": "/image/OS/sbin/launchd", "cpu": 0x100000C, "subtype": 0, "filetype": 2, "hash_type": 2, "cdhash": root_hash},
            {"path": "/image/Data/bin/helper", "cpu": 0x100000C, "subtype": 0, "filetype": 2, "hash_type": 2, "cdhash": data_hash},
            {"path": "/image/Project/Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2", "cpu": 0x100000C, "subtype": 0, "filetype": 8, "hash_type": 2, "cdhash": proj_hash},
            {"path": "/image/Project/Library/GPUBundles/shader.air", "cpu": 0x1000013, "subtype": 0, "filetype": 13, "hash_type": 0, "cdhash": None},
        ]
        inventory = {
            **trust_gate.root_binding(root_img),
            "seed_sha256": sha256_file(seed_path),
            "project_sha256": sha256_file(proj_path),
            "records": records,
        }
        inv_path = root / "inventory.json"
        inv_path.write_text(json.dumps(inventory, indent=2), encoding="utf-8")

        combined_tc = root / "combined.tc"
        combined_tc.write_bytes(make_v2_trustcache([(root_hash, 2), (data_hash, 2), (proj_hash, 2)]))
        proj_tc = root / "project.tc"
        proj_tc.write_bytes(make_v2_trustcache([(proj_hash, 2)], ns="synthetic-proj:"))

        return {
            **base,
            "seed_path": seed_path,
            "seed_blob": seed_blob,
            "seed_logical": seed_logical,
            "seed_identity": packed_ramdisk.seed_identity(seed_logical, [(0, memoryview(seed_page))]),
            "seed_sha256": sha256_file(seed_path),
            "proj_path": proj_path,
            "proj_blob": proj_blob,
            "root_img": root_img,
            "inv_path": inv_path,
            "inventory": inventory,
            "combined_tc": combined_tc,
            "proj_tc": proj_tc,
            "root_hash": root_hash,
            "data_hash": data_hash,
            "proj_hash": proj_hash,
        }


class FirmwareStagingSyncTest(unittest.TestCase):
    def test_boot_stage_darwin_copies_all_five_muyu_files_and_matches_inf(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fw = make_synthetic_firmware_tree(root / "fw")
            mem = make_memory_map(root / "muyu-memory.json")
            proc = subprocess.run(
                [sys.executable, "-B", str(TOOLS_DIR / "boot/boot-stage-darwin.py"), str(fw), "--memory-map", str(mem)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            staged_driver = fw / "Platforms/Xiaomi/muyuPkg/DarwinLoader"
            staged_muyu = staged_driver / "muyu"
            self.assertTrue(staged_muyu.is_dir())
            for name in MUYU_STAGE_FILES:
                src = REPO_ROOT / "boot/darwin/muyu" / name
                dst = staged_muyu / name
                self.assertTrue(dst.is_file(), f"missing staged {name}")
                self.assertEqual(dst.read_bytes(), src.read_bytes())

            inf_text = (staged_driver / "DarwinLoader.inf").read_text(encoding="utf-8")
            muyu_inf_sources = re.findall(r"^\s*(muyu/\S+)\s*$", inf_text, re.M)
            self.assertEqual(
                sorted(muyu_inf_sources),
                ["muyu/MuyuCore.c", "muyu/MuyuMemoryFdt.c", "muyu/MuyuMemoryHandoff.c"],
            )
            for rel in muyu_inf_sources:
                self.assertTrue((staged_driver / rel).is_file(), f"INF entry missing: {rel}")

    def test_tools_build_firmware_version_tracks_all_five_muyu_files(self):
        build_mod = runpy.run_path(str(TOOLS_DIR / "build"))
        real_sha256 = hashlib.sha256
        with tempfile.TemporaryDirectory() as tmp:
            mem = make_memory_map(Path(tmp) / "muyu-memory.json")
            seen_chunks: list[bytes] = []

            class RecordingHash:
                def __init__(self, initial=b""):
                    self._h = real_sha256(initial)

                def update(self, data):
                    seen_chunks.append(data)
                    self._h.update(data)

                def hexdigest(self):
                    return self._h.hexdigest()

            with mock.patch.object(hashlib, "sha256", side_effect=RecordingHash):
                base_digest = build_mod["firmware_version"](mem, REPO_ROOT / "boards/muyu/board.toml")

            blob = b"".join(seen_chunks)
            for name in MUYU_STAGE_FILES:
                rel = f"boot/darwin/muyu/{name}".encode("utf-8")
                self.assertIn(rel + b"\0", blob, f"firmware_version missing {name}")

            # Flip one byte in each file's bytes in memory and verify the cache key changes.
            orig_read_bytes = Path.read_bytes
            for name in MUYU_STAGE_FILES:
                target = (REPO_ROOT / "boot/darwin/muyu" / name).resolve()

                def flip_one(self_path, _t=target):
                    data = orig_read_bytes(self_path)
                    if self_path.resolve() == _t:
                        return bytes([data[0] ^ 1]) + data[1:]
                    return data

                with mock.patch.object(Path, "read_bytes", autospec=True, side_effect=flip_one):
                    mutated = build_mod["firmware_version"](mem, REPO_ROOT / "boards/muyu/board.toml")
                self.assertNotEqual(mutated, base_digest, f"cache key ignored {name}")


class ProjectImageWiringTest(SyntheticBootBuildMixin, unittest.TestCase):
    def test_default_without_project_image_unchanged(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            out_img = root / "boot-esp.img"
            out_bin = root / "BOOT.BIN"
            code, _out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--esp-bundle", str(out_bin),
                "--output", str(out_img),
            ])
            self.assertEqual(code, 0, err)
            fields, cmd = parse_bundle(out_bin.read_bytes())
            self.assertNotIn(b"project-image=1", cmd)
            self.assertEqual(fields[2], fx["seed_blob"])
            self.assertEqual(sha256_file(fx["seed_path"]), fx["seed_sha256"])

    def test_project_image_valid_roundtrip_esp_and_non_esp(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            for use_esp in (True, False):
                with self.subTest(use_esp=use_esp):
                    out_img = root / ("boot-esp.img" if use_esp else "boot.img")
                    out_bin = root / "BOOT.BIN"
                    argv = [
                        "--kc", str(fx["kc"]),
                        "--fd", str(fx["fd"]),
                        "--dtb", str(fx["dtb"]),
                        "--adt-tools", str(fx["adt_tools"]),
                        "--memory-map", str(fx["mem"]),
                        "--data-seed", str(fx["seed_path"]),
                        "--trust-cache", str(fx["combined_tc"]),
                        "--project-image", str(fx["proj_path"]),
                        "--project-trustcache", str(fx["proj_tc"]),
                        "--root-image", str(fx["root_img"]),
                        "--trust-inventory", str(fx["inv_path"]),
                        "--boot-args", "-v native-ufs-root=1 data-persist=2 project-image=1 project-image=1",
                        "--output", str(out_img),
                    ]
                    if use_esp:
                        argv += ["--esp-bundle", str(out_bin)]
                    code, _out, err = self.run_kc_packer(argv)
                    self.assertEqual(code, 0, err)

                    bundle_bytes = out_bin.read_bytes() if use_esp else None
                    if use_esp:
                        fields, cmd = parse_bundle(bundle_bytes)
                    else:
                        fields = trust_gate.payload(out_img)
                        img_blob = out_img.read_bytes()
                        kc_pos = img_blob.find(fx["kc"].read_bytes())
                        cmd = img_blob[kc_pos - 1024 : kc_pos].split(b"\x00", 1)[0]

                    tokens = cmd.decode("ascii").split()
                    self.assertEqual(tokens.count("project-image=1"), 1)
                    self.assertLessEqual(len(cmd), 780)
                    self.assertEqual(fields[2], fx["seed_blob"] + fx["proj_blob"])
                    parts = packed_ramdisk.split(fields[2])
                    self.assertEqual(len(parts), 2)
                    self.assertEqual(parts[0], fx["seed_blob"])
                    self.assertEqual(parts[1], fx["proj_blob"])
                    logical, extents = packed_ramdisk.regions(parts[0])
                    self.assertEqual(packed_ramdisk.seed_identity(logical, extents), fx["seed_identity"])
                    self.assertEqual(sha256_file(fx["seed_path"]), fx["seed_sha256"])

    def test_project_image_rejects_missing_seed_trust_inventory_and_bad_args(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            out_img = root / "out.img"
            common = [
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--output", str(out_img),
            ]
            cases = [
                ("no data-seed", ["--project-image", str(fx["proj_path"]), "--trust-cache", str(fx["combined_tc"])], "--data-seed"),
                ("no trust-cache", ["--data-seed", str(fx["seed_path"]), "--project-image", str(fx["proj_path"])], "--trust-cache"),
                ("project-trustcache without project-image", ["--project-trustcache", str(fx["proj_tc"])], "--project-image"),
                ("root-image without inventory", ["--data-seed", str(fx["seed_path"]), "--root-image", str(fx["root_img"])], "together"),
                ("inventory without data-seed", ["--root-image", str(fx["root_img"]), "--trust-inventory", str(fx["inv_path"])], "--data-seed"),
                ("dbrdisk1 without inventory", ["--data-seed", str(fx["seed_path"]), "--trust-cache", str(fx["combined_tc"]), "--project-image", str(fx["proj_path"])], "refusing to skip verification"),
            ]
            for label, extra, needle in cases:
                with self.subTest(case=label):
                    code, _out, err = self.run_kc_packer(common + extra)
                    self.assertNotEqual(code, 0)
                    self.assertIn(needle, err)
                    self.assertFalse(out_img.exists())

            # head > 780 rejected when --project-image is enabled.
            long_head = "-v " + " ".join(f"arg{i}=1234567890" for i in range(52))
            self.assertGreater(len(long_head), 780)
            self.assertLess(len(long_head), 896)
            code, _out, err = self.run_kc_packer(common + [
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(fx["proj_path"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--boot-args", long_head,
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("780", err)
            self.assertFalse(out_img.exists())

            # merged > 4095 rejected (use unique keys so merge_boot_args does not collapse them).
            too_long = "-v " + " ".join(f"arg{i}=12345678" for i in range(300))
            self.assertGreater(len(too_long), 4095)
            code, _out, err = self.run_kc_packer(common + [
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(fx["proj_path"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--boot-args", too_long,
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("4095", err)
            self.assertFalse(out_img.exists())

    def test_project_image_rejects_tar_raw_apfs_unknown_and_bad_seed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            out_img = root / "out.img"
            base = [
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--output", str(out_img),
            ]
            # Deterministic tar archive emitted by project_overlay.write_deterministic_tar().
            tar_path = root / "overlay.tar"
            entry = project_overlay.OverlayEntry(
                path="Library/GPUBundles/NativeAdrenoMetalV2.publish",
                kind="file",
                mode=0o644,
                uid=0,
                gid=0,
                size=0,
                sha256=hashlib.sha256(b"").hexdigest(),
                link_target=None,
                data=b"",
            )
            tar_path.write_bytes(project_overlay.write_deterministic_tar([entry], ["Library/GPUBundles"]))
            code, _out, err = self.run_kc_packer(base + ["--project-image", str(tar_path)])
            self.assertNotEqual(code, 0)
            self.assertIn("tar archive", err)
            self.assertIn("packed_ramdisk", err)

            # Raw unpacked APFS container (NXSB magic at offset 32).
            raw_apfs = root / "raw-apfs.img"
            apfs_buf = bytearray(4096)
            apfs_buf[32:36] = b"NXSB"
            raw_apfs.write_bytes(apfs_buf)
            code, _out, err = self.run_kc_packer(base + ["--project-image", str(raw_apfs)])
            self.assertNotEqual(code, 0)
            self.assertIn("raw APFS", err)

            # Unknown bytes.
            bogus = root / "bogus.bin"
            bogus.write_bytes(b"NOTANIMAGE" * 64)
            code, _out, err = self.run_kc_packer(base + ["--project-image", str(bogus)])
            self.assertNotEqual(code, 0)
            self.assertIn("unsupported project image format", err)

            # Non-DBRDISK1 data seed rejected when paired with --project-image.
            bad_seed = root / "bad-seed.img"
            bad_seed.write_bytes(b"RAWSEED" + b"\x00" * 4089)
            bad_seed_args = list(base)
            bad_seed_args[bad_seed_args.index("--data-seed") + 1] = str(bad_seed)
            code, _out, err = self.run_kc_packer(bad_seed_args + ["--project-image", str(fx["proj_path"])])
            self.assertNotEqual(code, 0)
            self.assertIn("invalid DBRDISK1 Data seed", err)

            # Multi-image concatenated seed rejected.
            double_seed = root / "double-seed.img"
            double_seed.write_bytes(fx["seed_blob"] + fx["proj_blob"])
            double_args = list(base)
            double_args[double_args.index("--data-seed") + 1] = str(double_seed)
            code, _out, err = self.run_kc_packer(double_args + ["--project-image", str(fx["proj_path"])])
            self.assertNotEqual(code, 0)
            self.assertIn("expected exactly 1 DBRDISK1 image", err)

    def test_project_image_rejects_oversize_256mib_and_240mib_boot_img(self):
        kc_mod = runpy.run_path(str(TOOLS_DIR / "boot/boot-build-kc.py"))
        self.assertEqual(kc_mod["MAX_RAMDISK_FIELD_BYTES"], 256 * 1024 * 1024)
        self.assertEqual(kc_mod["MAX_RAMDISK_FIELD_BYTES"], packed_ramdisk.MAX_INPUT)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            combined = len(fx["seed_blob"]) + len(fx["proj_blob"])

            # Patch load_project_image_pair's bound via module globals to verify exact > 256 MiB boundary quickly.
            out_img = root / "out.img"
            orig_run_path = runpy.run_path
            mod = orig_run_path(str(TOOLS_DIR / "boot/boot-build-kc.py"))
            mod["load_project_image_pair"].__globals__["MAX_RAMDISK_FIELD_BYTES"] = combined - 1
            with self.assertRaisesRegex(ValueError, "exceed the 256 MiB RAM disk field"):
                mod["load_project_image_pair"](fx["seed_path"], fx["proj_path"])
            mod["load_project_image_pair"].__globals__["MAX_RAMDISK_FIELD_BYTES"] = combined
            s_out, p_out = mod["load_project_image_pair"](fx["seed_path"], fx["proj_path"])
            self.assertEqual(s_out, fx["seed_blob"])
            self.assertEqual(p_out, fx["proj_blob"])

            # Non-ESP boot.img exceeding 240 MiB is rejected cleanly without writing output.
            def giant_shim(work, fd_size, config, args, *, main=None, appended_bytes=0):
                return bytearray(240 * 1024 * 1024)

            code, _out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(fx["proj_path"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--output", str(out_img),
            ], shim_fn=giant_shim)
            self.assertNotEqual(code, 0)
            self.assertIn("240 MiB", err)
            self.assertFalse(out_img.exists())

    def test_project_image_missing_macho_in_trustcache_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            out_img = root / "out.img"
            out_bin = root / "BOOT.BIN"

            # Case A: combined trustcache omits /image/Project/ Mach-O slice.
            stale_combined = root / "stale-combined.tc"
            stale_combined.write_bytes(make_v2_trustcache([(fx["root_hash"], 2), (fx["data_hash"], 2)]))
            code, out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(stale_combined),
                "--project-image", str(fx["proj_path"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--esp-bundle", str(out_bin),
                "--output", str(out_img),
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("MISSING", out)
            self.assertIn("Final Mach-O trust coverage failed", err)
            self.assertFalse(out_img.exists())
            self.assertFalse(out_bin.exists())

            # Case B: standalone --project-trustcache omits /image/Project/ Mach-O slice.
            stale_proj_tc = root / "stale-proj.tc"
            stale_proj_tc.write_bytes(make_v2_trustcache([(fx["data_hash"], 2)]))
            code, _out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(fx["proj_path"]),
                "--project-trustcache", str(stale_proj_tc),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--output", str(out_img),
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("project trustcache missing Mach-O slice", err)
            self.assertFalse(out_img.exists())

            # Case C: unsigned ARM64 Mach-O in /image/Project/ inventory fails closed.
            unsigned_inv = dict(fx["inventory"])
            unsigned_inv["records"] = list(fx["inventory"]["records"]) + [{
                "path": "/image/Project/opt/muyu/bin/unsigned",
                "cpu": 0x100000C,
                "subtype": 0,
                "filetype": 2,
                "hash_type": 0,
                "cdhash": None,
            }]
            unsigned_inv_path = root / "unsigned-inv.json"
            unsigned_inv_path.write_text(json.dumps(unsigned_inv), encoding="utf-8")
            code, out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(fx["proj_path"]),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(unsigned_inv_path),
                "--output", str(out_img),
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("UNSIGNED", out)
            self.assertFalse(out_img.exists())

            # Case D: project image modified after inventory fails closed.
            tampered_proj = root / "tampered-project.img"
            tampered_proj.write_bytes(make_dbrdisk1(4 * packed_ramdisk.PAGE, [(0, b"TAMPERED" + bytes(4088))]))
            code, _out, err = self.run_kc_packer([
                "--kc", str(fx["kc"]),
                "--fd", str(fx["fd"]),
                "--dtb", str(fx["dtb"]),
                "--adt-tools", str(fx["adt_tools"]),
                "--memory-map", str(fx["mem"]),
                "--data-seed", str(fx["seed_path"]),
                "--trust-cache", str(fx["combined_tc"]),
                "--project-image", str(tampered_proj),
                "--root-image", str(fx["root_img"]),
                "--trust-inventory", str(fx["inv_path"]),
                "--output", str(out_img),
            ])
            self.assertNotEqual(code, 0)
            self.assertIn("Project image changed after signing inventory", err)
            self.assertFalse(out_img.exists())

    def test_tools_build_dry_run_and_pack_boot_forwarding(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fx = self.make_overlay_fixture(root)
            ext_out = root / "ext-build"
            ext_in = root / "ext-inputs"

            # Default dry-run (4k and mixed16k) must omit project-image=1.
            for profile, limit in (("4k", "655360"), ("mixed16k", "163840")):
                proc = subprocess.run(
                    [
                        sys.executable, "-B", str(TOOLS_DIR / "build"), "boot",
                        "--output", str(ext_out), "--inputs", str(ext_in),
                        "--page-profile", profile,
                        "--data-seed", str(fx["seed_path"]),
                        "--trust-cache", str(fx["combined_tc"]),
                        "--dry-run",
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertNotIn("vm_compression_limit=", proc.stdout)
                self.assertNotIn("project-image=1", proc.stdout)

            # Dry-run with --project-image injects project-image=1 once.
            proc = subprocess.run(
                [
                    sys.executable, "-B", str(TOOLS_DIR / "build"), "boot",
                    "--output", str(ext_out), "--inputs", str(ext_in),
                    "--data-seed", str(fx["seed_path"]),
                    "--trust-cache", str(fx["combined_tc"]),
                    "--project-image", str(fx["proj_path"]),
                    "--boot-arg", "project-image=1",
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn(f"project-image={fx['proj_path'].resolve()}", proc.stdout)
            boot_line = proc.stdout.strip().splitlines()[-1]
            self.assertEqual(boot_line.split().count("project-image=1"), 1)

            # Reject --project-image on non-boot target and without --data-seed.
            for extra in (
                ["firmware", "--project-image", str(fx["proj_path"])],
                ["boot", "--project-image", str(fx["proj_path"]), "--dry-run"],
                ["boot", "--project-trustcache", str(fx["proj_tc"]), "--dry-run"],
            ):
                bad = subprocess.run(
                    [sys.executable, "-B", str(TOOLS_DIR / "build"), *extra,
                     "--output", str(ext_out), "--inputs", str(ext_in)],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(bad.returncode, 0)

            # pack_boot forwards exact mounts and flags only when enabled.
            build_mod = runpy.run_path(str(TOOLS_DIR / "build"))
            captured: list[list[str]] = []
            output_dir = ext_out
            (output_dir / "boot-inputs/tools/usr/bin").mkdir(parents=True)
            (output_dir / "boot-inputs/tools/usr/bin/dtc").write_bytes(b"")
            pin = build_mod["PIN"]
            (output_dir / "boot-inputs/tools/.dtc-inputs.sha256").write_text(
                pin["dtc"]["sha256"] + pin["libfdt"]["sha256"]
            )

            def fake_run(*args, **kwargs):
                cmd = [str(a) for a in args]
                captured.append(cmd)
                stage_mount = next(c for c in cmd if c.endswith(":/boot-output"))
                stage = Path(stage_mount.split(":", 1)[0])
                (stage / "boot-esp-16k.img").write_bytes(b"IMG")
                (stage / "BOOT-16k.BIN").write_bytes(b"BIN")

            orig_run = build_mod["run"]
            orig_img = build_mod["container_image"]
            orig_jobs = build_mod["build_jobs"]
            orig_verify = build_mod["verify_packed_boot_memory"]
            verified_calls: list[tuple[str, Path, Path]] = []
            build_mod["pack_boot"].__globals__["run"] = fake_run
            build_mod["pack_boot"].__globals__["container_image"] = lambda: "fake-img"
            build_mod["pack_boot"].__globals__["build_jobs"] = lambda: "1"
            build_mod["pack_boot"].__globals__["verify_packed_boot_memory"] = (
                lambda bundle_p, dtb_p, mem_p: verified_calls.append((bundle_p.name, dtb_p, mem_p))
            )
            try:
                build_mod["pack_boot"](
                    output_dir, ext_in, fx["mem"], fx["dtb"],
                    data_seed=fx["seed_path"], trust_cache=fx["combined_tc"], esp=True,
                )
                self.assertEqual(len(captured), 1)
                self.assertEqual(len(verified_calls), 1)
                self.assertEqual(verified_calls[0][0], "BOOT-16k.BIN")
                self.assertNotIn("--project-image", captured[0])
                self.assertNotIn("--trust-inventory", captured[0])
                boot_arg_idx = captured[0].index("--boot-args") + 1
                self.assertNotIn("project-image=1", captured[0][boot_arg_idx])

                build_mod["pack_boot"](
                    output_dir, ext_in, fx["mem"], fx["dtb"],
                    data_seed=fx["seed_path"], trust_cache=fx["combined_tc"], esp=True,
                    project_image=fx["proj_path"], project_trustcache=fx["proj_tc"],
                    root_image=fx["root_img"], trust_inventory=fx["inv_path"],
                )
                self.assertEqual(len(captured), 2)
                self.assertEqual(len(verified_calls), 2)
                cmd = captured[1]
                for flag, value in (
                    ("--project-image", "/project-image"),
                    ("--project-trustcache", "/project-trustcache"),
                    ("--root-image", "/trust-root.img"),
                    ("--trust-inventory", "/trust-inventory.json"),
                ):
                    self.assertIn(flag, cmd)
                    self.assertEqual(cmd[cmd.index(flag) + 1], value)
                boot_arg_idx = cmd.index("--boot-args") + 1
                self.assertIn("project-image=1", cmd[boot_arg_idx].split())

                # Live FDT must be rejected by pack_boot unless allow_live_fdt=True.
                oracle = runpy.run_path(str(REPO_ROOT / "tests/boot/muyu_memory_oracle.py"))
                live_dtb = root / "live.dtb"
                live_dtb.write_bytes(
                    oracle["build_fdt"](
                        (
                            "",
                            [("#address-cells", oracle["u32"](2)), ("#size-cells", oracle["u32"](2))],
                            [
                                ("memory", [("device_type", b"memory\0"), ("reg", oracle["reg_pairs"]((0x80000000, 0x100000)))], []),
                                ("chosen", [("kaslr-seed", b"\x00" * 8)], []),
                            ],
                        )
                    )
                )
                with self.assertRaises(SystemExit) as ctx:
                    build_mod["pack_boot"](
                        output_dir, ext_in, fx["mem"], live_dtb,
                        data_seed=fx["seed_path"], trust_cache=fx["combined_tc"], esp=True,
                    )
                self.assertIn("--allow-live-fdt", str(ctx.exception))
                self.assertEqual(len(captured), 2)

                with io.StringIO() as err_buf, mock.patch.object(sys, "stderr", err_buf):
                    build_mod["pack_boot"](
                        output_dir, ext_in, fx["mem"], live_dtb,
                        data_seed=fx["seed_path"], trust_cache=fx["combined_tc"], esp=True,
                        allow_live_fdt=True,
                    )
                    self.assertIn("WARNING: --allow-live-fdt enabled", err_buf.getvalue())
                self.assertEqual(len(captured), 3)
            finally:
                build_mod["pack_boot"].__globals__["run"] = orig_run
                build_mod["pack_boot"].__globals__["container_image"] = orig_img
                build_mod["pack_boot"].__globals__["build_jobs"] = orig_jobs
                build_mod["pack_boot"].__globals__["verify_packed_boot_memory"] = orig_verify


if __name__ == "__main__":
    unittest.main()
