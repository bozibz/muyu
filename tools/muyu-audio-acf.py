#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Inspect the private OS4.0.4.0 ACF or generate a local MuyuAudio.h bank."""
import argparse
import hashlib
from pathlib import Path
import struct
import unittest

STOCK = "3a30a3037bdc0ee0121bd8b1dc2af7fa3233f0df797a871c72e5b16b7ea63aa1"
# tools/build hashes this file and the staged ACF before checking the driver cache.
POLICY = "aw88261-strict-stock-profile0-v1"


def crc8(data):
    value = 0
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0x8c if value & 1 else 0)
    return value


def parse(data):
    if len(data) != 5328 or data[:4] != bytes.fromhex("08f9150a"):
        raise ValueError("expected muyu ACF v1")
    if struct.unpack_from("<4I", data, 52) != (1024, 16, 80, 1):
        raise ValueError("unexpected directory")
    profiles, monitors = {}, {}
    cursor = 1104
    for offset in range(80, 1104, 64):
        device, name, ch, bus, addr, pid, kind, size, start, crc = struct.unpack_from(
            "<I16s4H4I", data, offset)
        if (device, name.rstrip(b"\0"), bus, addr) != (2, b"aw88261", 65535, 65535) or ch >= 4:
            raise ValueError(f"unexpected device at {offset}")
        block = data[start:start + size]
        if start != cursor or len(block) != size or size < 8 or crc8(block) != crc:
            raise ValueError(f"bad section at {offset}")
        cursor += size
        if int.from_bytes(block[:4], "little") != sum(block[4:]):
            raise ValueError(f"bad payload checksum at {start}")
        if kind == 10 and size == 180 and pid == 0 and ch not in monitors:
            if block[8:16] != b"AW88261\0":
                raise ValueError("unexpected monitor model")
            monitors[ch] = block
        elif kind == 4 and size == 292 and pid in (0, 6, 10) and (ch, pid) not in profiles:
            if (block[24:32] != b"AW88261\0" or struct.unpack_from("<II", block, 32) != (2, 2)
                    or struct.unpack_from("<I", block, 60)[0] != 57):
                raise ValueError("unexpected register format")
            profiles[ch, pid] = list(struct.iter_unpack("<HH", block[64:]))
        else:
            raise ValueError(f"invalid or duplicate section at {offset}")
    if cursor != len(data) or len(profiles) != 12 or len(monitors) != 4:
        raise ValueError("incomplete bank")
    return profiles, monitors


def calibration_summary(ch, pairs, monitor):
    """FNV-1a over channel, profile 0, LE register pairs and monitor bytes."""
    value = 2166136261
    for byte in bytes((ch, 0)) + b"".join(struct.pack("<HH", *r) for r in pairs) + monitor:
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


def generate(data, *, strict_stock, profile=0):
    if strict_stock is not True:
        raise ValueError("generation requires --strict-stock")
    if profile != 0:
        raise ValueError(f"unauthorized profile {profile}")
    profiles, monitors = parse(data)
    digest = hashlib.sha256(data).hexdigest()
    if digest != STOCK:
        raise ValueError("unapproved ACF SHA-256")
    # PlaybackAmps selects profile 0 by channel. Omit all other register banks.
    lines = [f'// {POLICY} sha256={digest}',
             '#pragma once', '#include "MuyuAudio.h"', 'namespace muyuaudio {',
             'static constexpr Bank kStockBank = {{']
    for ch in range(4):
        pairs = profiles[ch, profile]
        regs = ",".join("{%#x,%#x}" % pair for pair in pairs)
        lines.append("    {%d,%d,{%s}}," % (ch, profile, regs))
    lines.append("}, {")
    for ch in range(4):
        lines.append("    {" + ",".join(map(hex, monitors[ch])) + "},")
    lines.append("}, {")
    for ch in range(4):
        summary = calibration_summary(ch, profiles[ch, profile], monitors[ch])
        lines.append(f"    {summary:#010x}u,")
    return "\n".join(lines + ["}};", "}", ""])


def synthetic_bank():
    """host-only fixture with distinct register markers per channel and profile."""
    data = bytearray(1104)
    data[:4] = bytes.fromhex("08f9150a")
    struct.pack_into("<4I", data, 52, 1024, 16, 80, 1)
    offset = 80
    for ch in range(4):
        for pid in (0, 6, 10, None):
            if pid is None:
                kind, block = 10, bytearray(180)
                block[8:16] = b"AW88261\0"
            else:
                kind, block = 4, bytearray(292)
                struct.pack_into("<8sII", block, 24, b"AW88261", 2, 2)
                struct.pack_into("<IHH", block, 60, 57, ch, pid)
            struct.pack_into("<I", block, 0, sum(block[4:]))
            struct.pack_into("<I16s4H4I", data, offset, 2, b"aw88261", ch,
                             65535, 65535, pid or 0, kind, len(block), len(data), crc8(block))
            data.extend(block)
            offset += 64
    return bytes(data)


class GateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = synthetic_bank()

    def test_a08_truncation(self):
        with self.assertRaisesRegex(ValueError, "expected muyu"):
            parse(self.data[:-1])

    def test_a08_overlap_duplicate_crc(self):
        for field, value, error in ((36, 1104, "bad section"), (26, 0, "duplicate"),
                                    (40, 256, "bad section")):
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, error):
                data = bytearray(self.data)
                struct.pack_into("<H", data, 144 + field, value)
                parse(data)

    def test_a09_unapproved(self):
        self.assertEqual(len(parse(self.data)[0]), 12)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            generate(self.data, strict_stock=True)

    def test_a10_channel(self):
        for ch in (1, 4):
            with self.subTest(ch=ch), self.assertRaisesRegex(ValueError, "duplicate|device"):
                data = bytearray(self.data)
                struct.pack_into("<H", data, 80 + 20, ch)
                generate(data, strict_stock=True)

    def test_calibration_summary(self):
        self.assertEqual(calibration_summary(0, [(0, 0)] * 57, bytes(180)), 0xc97dd7ad)
        profiles, monitors = parse(self.data)
        pairs = profiles[2, 0]
        expected = 0x28ab275a
        self.assertEqual(calibration_summary(2, pairs, monitors[2]), expected)
        self.assertNotEqual(calibration_summary(1, pairs, monitors[2]), expected)
        self.assertNotEqual(calibration_summary(2, pairs, bytes(180)), expected)
        pairs[-1] = (0x50, 1)
        self.assertNotEqual(calibration_summary(2, pairs, monitors[2]), expected)

    def test_a10_r05_generation(self):
        from unittest.mock import patch
        with patch.dict(globals(), STOCK=hashlib.sha256(self.data).hexdigest()):
            for pid in (6, 10):
                with self.assertRaisesRegex(ValueError, "unauthorized"):
                    generate(self.data, strict_stock=True, profile=pid)
            with self.assertRaisesRegex(ValueError, "strict-stock"):
                generate(self.data, strict_stock=False)
            bank = generate(self.data, strict_stock=True)
            self.assertIn(POLICY, bank)
            self.assertIn("0x28ab275au,", bank)
            for ch in range(4):
                self.assertIn("    {%d,0,{{%#x,0x0}" % (ch, ch), bank)
                for pid in (6, 10):
                    self.assertNotIn("    {%d,%d,{" % (ch, pid), bank)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("acf", type=Path, nargs="?")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--profile", type=int, help="profile to generate (only 0 is authorized)")
    parser.add_argument("--out-dir", type=Path, help="private build directory")
    parser.add_argument("--strict-stock", action="store_true",
                        help="require exact OS4.0.4.0 stock SHA-256")
    args = parser.parse_args()
    if args.self_test:
        if args.acf or args.out_dir or args.strict_stock or args.profile is not None:
            parser.error("--self-test accepts no inputs")
        print("host-only ACF gate A08-A10/R05", flush=True)
        unittest.main(argv=[parser.prog])
        return
    if not args.acf:
        parser.error("expected ACF path")
    if args.out_dir and not args.strict_stock:
        parser.error("--out-dir requires --strict-stock")
    if args.profile is not None and not args.out_dir:
        parser.error("--profile requires --out-dir")
    try:
        data = args.acf.read_bytes()
        if args.out_dir:
            bank = generate(data, strict_stock=args.strict_stock,
                            profile=0 if args.profile is None else args.profile)
            args.out_dir.mkdir(parents=True, exist_ok=True)
            (args.out_dir / "MuyuAudioBank.h").write_text(bank)
            print(f"AW88261 {POLICY} sha256={STOCK}")
            return
        profiles, monitors = parse(data)
        digest = hashlib.sha256(data).hexdigest()
        if args.strict_stock and digest != STOCK:
            parser.error("unapproved ACF SHA-256")
        print(f"AW88261 sha256={digest}")
        for ch in range(4):
            ids = sorted(pid for c, pid in profiles if c == ch)
            print(f"channel {ch}: profiles {ids}, 57 pairs each, monitor {len(monitors[ch])} B")
    except (OSError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
