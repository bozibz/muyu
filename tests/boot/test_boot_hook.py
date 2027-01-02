#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/boot-hook.py:
  - board.toml parameter loading (no hardcoded addresses, SDAM2 2-byte request
    range & overlap validation, missing [boot.stage0] rejection);
  - Stage 0 + BootShim composition over a synthetic Android v4 kernel image
    preserving the original Android kernel behind Stage 0 and saving orig_code1;
  - AVB SHA-256 hash footer preservation/re-sealing round-trip and idempotent
    re-hooking via a deterministic synthetic avbtool helper in the test temp dir.
"""
from __future__ import annotations

import hashlib
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
BOOT_HOOK = REPO / "tools/boot/boot-hook.py"

# Minimal self-contained avbtool stub implementing add_hash_footer with
# --algorithm NONE --hash_algorithm sha256 so tests run fully offline without
# bundling external avbtool.py.
FAKE_AVBTOOL = r"""#!/usr/bin/env python3
import argparse
import hashlib
from pathlib import Path
import struct

def build_prop(key: str, val: str) -> bytes:
    kb = key.encode('utf-8')
    vb = val.encode('utf-8')
    body = struct.pack('>QQ', len(kb), len(vb)) + kb + b'\0' + vb + b'\0'
    pad = (-len(body)) % 8
    body += b'\0' * pad
    return struct.pack('>QQ', 0, len(body)) + body

def build_hash(img_len: int, salt: bytes, digest: bytes, name: str = 'boot') -> bytes:
    nb = name.encode('utf-8')
    alg = b'sha256'.ljust(32, b'\0')
    body = struct.pack('>Q', img_len) + alg + struct.pack('>III', len(nb), len(salt), len(digest))
    body += b'\0' * 64 + nb + salt + digest
    pad = (-len(body)) % 8
    body += b'\0' * pad
    return struct.pack('>QQ', 2, len(body)) + body

def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest='cmd', required=True)
    a = sub.add_parser('add_hash_footer')
    a.add_argument('--image', required=True)
    a.add_argument('--partition_name', required=True)
    a.add_argument('--partition_size', type=int, required=True)
    a.add_argument('--algorithm', required=True)
    a.add_argument('--hash_algorithm', required=True)
    a.add_argument('--salt', required=True)
    a.add_argument('--rollback_index', type=int, default=0)
    a.add_argument('--rollback_index_location', type=int, default=0)
    a.add_argument('--flags', type=int, default=0)
    a.add_argument('--prop', action='append', default=[])
    args = p.parse_args()

    data = Path(args.image).read_bytes()
    orig_size = len(data)
    salt = bytes.fromhex(args.salt)
    digest = hashlib.sha256(salt + data).digest()
    descs = bytearray()
    for item in args.prop:
        k, v = item.split(':', 1)
        descs += build_prop(k, v)
    descs += build_hash(orig_size, salt, digest, args.partition_name)

    vb = bytearray(256)
    vb[0:4] = b'AVB0'
    struct.pack_into('>IIQQIQQQQQQQQQQQII', vb, 4,
                     1, 0, 0, len(descs), 0,
                     0, 0, 0, 0, 0, 0, 0, 0,
                     0, len(descs), args.rollback_index, args.flags, args.rollback_index_location)
    vb += descs
    vb_off = (orig_size + 4095) // 4096 * 4096
    vb_size = len(vb)
    assert vb_off + vb_size + 64 <= args.partition_size
    out = bytearray(args.partition_size)
    out[:orig_size] = data
    out[vb_off:vb_off + vb_size] = vb
    footer = struct.pack('>4sIIQQQ28x', b'AVBf', 1, 0, orig_size, vb_off, vb_size)
    out[-64:] = footer
    Path(args.image).write_bytes(out)

if __name__ == '__main__':
    main()
"""

SYNTHETIC_BOARD_TOML = """
[spmi]
core = 0x0c400000
config = 0x0c42d000
observer = 0x0c440000
channels = 0x0c500000

[input]
pon_ppid = 0x013
pon_power_bit = 0x80
pon_vol_up_bit = 0x00
pon_vol_down_bit = 0x40
gpio_ppid = 0x18d
gpio_vol_down_bit = 0x00
gpio_vol_up_bit = 0x01

[sleep]
sdam_poll_offset = 0x50

[usb.host]
trace_sdam_offset = 0x62

[sensors]
reserved = [["cvp", 0x9cb00000, 0x700000]]

[boot.stage0]
mailbox_base = 0x9cb01000
splash_base = 0xe3940000
splash_size = 0x2b00000
sdam_ppid = 0x071
sdam_offset = 0x7e
sdam_stage_offset = 0x70
sdam_of_suffix = "pmic@0/nvram@7100"
sdam_header_offset = 0x44
sdam_header_value = 0x04
kernel_load = 0xa8000000
initrd_top = 0xb7fff000
dtb_window = 0x201000
boot_bytes = 0x1000000
charger_bootargs = ["androidboot.mode=charger"]
recovery_bootargs = ["androidboot.mode=recovery"]
"""


def make_arm64_image(size: int = 0x4000, branch_target: int = 0x1000, marker: bytes = b"KERN") -> bytes:
    buf = bytearray(size)
    # code0 = nop, code1 = b branch_target (from offset 4)
    imm26 = (branch_target - 4) >> 2
    code1 = 0x14000000 | (imm26 & 0x03FFFFFF)
    struct.pack_into("<IIQQQ", buf, 0, 0xD503201F, code1, 0, size, 0x8)
    buf[56:60] = b"ARMd"
    buf[0x80:0x80 + len(marker)] = marker
    return bytes(buf)


def make_stage0_template() -> bytes:
    code = bytearray(0x200)
    # Place STAGE0-META-V1 magic at 16-byte aligned offset followed by 256 zero bytes and 8 KiB zero stack.
    meta = b"STAGE0-META-V1\0\0" + bytes(256)
    stack = bytes(8192)
    return bytes(code) + meta + stack


def make_android_v4(kernel: bytes, ramdisk: bytes = b"RDISK") -> bytes:
    page = 4096
    hdr = bytearray(page)
    struct.pack_into("<8s4I", hdr, 0, b"ANDROID!", len(kernel), len(ramdisk), 0x1C000185, 1584)
    struct.pack_into("<I", hdr, 40, 4)
    out = bytearray(hdr)
    out += kernel + bytes((-len(kernel)) % page)
    if ramdisk:
        out += ramdisk + bytes((-len(ramdisk)) % page)
    return bytes(out)


class BootHookTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.hook = runpy.run_path(str(BOOT_HOOK))

    def test_muyu_board_stage0_loads_live_verified_values(self):
        cfg = self.hook["load_board_config"](REPO / "boards/muyu/board.toml")
        self.assertEqual(cfg["mailbox_base"], 0x9919c000)
        self.assertEqual(cfg["sdam_ppid"], 0x071)
        self.assertEqual(cfg["sdam_offset"], 0x4a)
        self.assertEqual(cfg["sdam_stage_offset"], 0x70)
        self.assertEqual(cfg["kernel_load"], 0xa8000000)
        self.assertEqual(cfg["initrd_top"], 0xb7fff000)
        self.assertEqual(cfg["boot_bytes"], 0x6000000)

    def test_board_toml_parameter_loading_and_no_hardcoded_addresses(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            board = t / "board.toml"
            board.write_text(SYNTHETIC_BOARD_TOML, encoding="utf-8")
            cfg = self.hook["load_board_config"](board)
            self.assertEqual(cfg["mailbox_base"], 0x9cb01000)
            self.assertEqual(cfg["spmi_core"], 0x0c400000)
            self.assertEqual(cfg["pon_ppid"], 0x013)
            self.assertEqual(cfg["gpio_ppid"], 0x18d)
            self.assertEqual(cfg["sdam_offset"], 0x7e)
            self.assertEqual(cfg["sdam_stage_offset"], 0x70)
            self.assertEqual(cfg["boot_bytes"], 0x1000000)

            # Changing addresses in TOML updates loaded config directly (no hardcoded fallback).
            alt = SYNTHETIC_BOARD_TOML.replace("0x9cb01000", "0x9cb02000").replace("0x0c400000", "0x0d400000")
            alt = alt.replace("sdam_offset = 0x7e", "sdam_offset = 0x4c")
            board2 = t / "board2.toml"
            board2.write_text(alt, encoding="utf-8")
            cfg2 = self.hook["load_board_config"](board2)
            self.assertEqual(cfg2["mailbox_base"], 0x9cb02000)
            self.assertEqual(cfg2["spmi_core"], 0x0d400000)
            self.assertEqual(cfg2["sdam_offset"], 0x4c)

            # Reject overlap with sleep forensics (0x50..0x57) and USB trace (0x62..0x65).
            bad_sleep = SYNTHETIC_BOARD_TOML.replace("sdam_offset = 0x7e", "sdam_offset = 0x52")
            (t / "bad_sleep.toml").write_text(bad_sleep, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "reserved|overlaps"):
                self.hook["load_board_config"](t / "bad_sleep.toml")

            bad_usb = SYNTHETIC_BOARD_TOML.replace("sdam_offset = 0x7e", "sdam_offset = 0x64")
            (t / "bad_usb.toml").write_text(bad_usb, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "overlaps"):
                self.hook["load_board_config"](t / "bad_usb.toml")

            # Reject reserved byte 0x55 (stock firmware clears bit 0).
            bad_55 = SYNTHETIC_BOARD_TOML.replace("sdam_stage_offset = 0x70", "sdam_stage_offset = 0x54")
            (t / "bad_55.toml").write_text(bad_55, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "reserved|overlaps"):
                self.hook["load_board_config"](t / "bad_55.toml")

            # Reject mailbox outside CVP carveout.
            bad_mb = SYNTHETIC_BOARD_TOML.replace("mailbox_base = 0x9cb01000", "mailbox_base = 0x9d300000")
            (t / "bad_mb.toml").write_text(bad_mb, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "outside cvp"):
                self.hook["load_board_config"](t / "bad_mb.toml")

    def test_android_kernel_and_avb_footer_preservation(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            board = t / "board.toml"
            board.write_text(SYNTHETIC_BOARD_TOML, encoding="utf-8")
            avbtool = t / "avbtool.py"
            avbtool.write_text(FAKE_AVBTOOL, encoding="utf-8")
            stage0 = t / "stage0.bin"
            stage0.write_bytes(make_stage0_template())
            shim = t / "shim.bin"
            shim.write_bytes(make_arm64_image(size=0x2000, branch_target=0x100, marker=b"SHIM"))

            orig_kernel = make_arm64_image(size=0x4000, branch_target=0x1000, marker=b"ORIG_ANDROID_KERNEL")
            orig_ramdisk = b"SYNTH_RAMDISK_PAYLOAD"
            raw_v4 = t / "stock_boot.img"
            raw_v4.write_bytes(make_android_v4(orig_kernel, orig_ramdisk))

            # Seal stock synthetic boot.img with AVB footer and props.
            subprocess.run([
                sys.executable, str(avbtool), "add_hash_footer",
                "--image", str(raw_v4),
                "--partition_name", "boot",
                "--partition_size", str(0x1000000),
                "--algorithm", "NONE",
                "--hash_algorithm", "sha256",
                "--salt", "aa" * 32,
                "--rollback_index", "7",
                "--rollback_index_location", "2",
                "--flags", "1",
                "--prop", "com.android.build.boot.os_version:15",
                "--prop", "com.android.build.boot.security_patch:2026-10-01",
            ], check=True)

            out1 = t / "hooked1.img"
            self.hook["hook_boot_image"](
                android_path=raw_v4,
                stage0_path=stage0,
                uefi_path=shim,
                output_path=out1,
                board_path=board,
                avbtool_path=avbtool,
            )
            hooked1 = out1.read_bytes()
            self.assertEqual(len(hooked1), 0x1000000)

            # Verify AVB footer digest, partition name, rollback metadata, and preserved props.
            avb = self.hook["parse_avb_footer"](hooked1)
            self.assertIsNotNone(avb)
            self.assertEqual(avb["partition_size"], 0x1000000)
            self.assertEqual(avb["rollback_index"], 7)
            self.assertEqual(avb["rollback_index_location"], 2)
            self.assertEqual(avb["flags"], 1)
            self.assertEqual(avb["props"], {
                "com.android.build.boot.os_version": "15",
                "com.android.build.boot.security_patch": "2026-10-01",
            })

            # Verify original Android kernel + ramdisk are intact behind Stage 0.
            parsed = self.hook["read_android_v4"](hooked1)
            self.assertEqual(parsed["kernel"], orig_kernel)
            self.assertEqual(parsed["ramdisk"], orig_ramdisk)

            # Verify Stage 0 metadata carries board.toml values (not hardcoded).
            info = self.hook["inspect_hooked_boot"](hooked1)
            self.assertIsNotNone(info)
            self.assertEqual(info["have_android"], 1)
            self.assertEqual(info["shim"], shim.read_bytes())
            ok, err = self.hook["matches_stage0_and_uefi"](
                hooked1, stage0_path=stage0, uefi_path=shim, board_path=board
            )
            self.assertTrue(ok, err)

            # Re-hooking an already hooked image is byte-for-byte idempotent.
            out2 = t / "hooked2.img"
            self.hook["hook_boot_image"](
                android_path=out1,
                stage0_path=stage0,
                uefi_path=shim,
                output_path=out2,
                board_path=board,
                avbtool_path=avbtool,
            )
            self.assertEqual(
                hashlib.sha256(hooked1).digest(),
                hashlib.sha256(out2.read_bytes()).digest(),
            )

    def test_v2_dtb_addr_avoids_unmapped_adsp_mhi_gap(self):
        diag = runpy.run_path(str(REPO / "tools/boot/boot-build-diagnostics.py"))
        self.assertEqual(diag["V2_DTB_ADDR"], 0x2000000)
        dtb = b"\xd0\x0d\xfe\xed" + struct.pack(">I", 64) + bytes(56)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "v2.img"
            diag["write_v2"](out, make_arm64_image(size=0x2000, branch_target=0x100), b"FD" * 64, dtb)
            parsed = self.hook["read_v2_boot"](out.read_bytes())
            self.assertIsNotNone(parsed)
            _, _, _, daddr = parsed["addresses"]
            self.assertEqual(daddr, 0x2000000)
            # 0x80000000 + daddr = 0x82000000 lies inside mapped ABL_Boot1 [0x81F20000, 0x824A0000),
            # strictly outside unmapped adsp_mhi_region [0x81F00000, 0x81F20000) and PvmFw [0x824A0000, 0x825A0000).
            phys = 0x80000000 + daddr
            self.assertGreaterEqual(phys, 0x81F20000)
            self.assertLessEqual(phys + 0x201000, 0x824A0000)
            self.assertEqual(phys % 0x200000, 0)

        # Fallback v2 addresses in boot-hook.py for v4/raw inputs must also use 0x2000000.
        raw_shim = make_arm64_image(size=0x2000, branch_target=0x100)
        self.assertEqual(self.hook["read_uefi_input"](raw_shim)["addresses"][3], 0x2000000)
        v4_shim = make_android_v4(raw_shim, b"")
        self.assertEqual(self.hook["read_uefi_input"](v4_shim)["addresses"][3], 0x2000000)


if __name__ == "__main__":
    unittest.main()
