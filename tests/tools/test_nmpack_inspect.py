#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/shader-cache/nmpack_inspect.py."""
from __future__ import annotations

import hashlib
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
MOD_PATH = REPO_ROOT / "tools" / "shader-cache" / "nmpack_inspect.py"
SPEC = importlib.util.spec_from_file_location("nmpack_inspect", MOD_PATH)
assert SPEC and SPEC.loader
nmpack_inspect = importlib.util.module_from_spec(SPEC)
sys.modules["nmpack_inspect"] = nmpack_inspect
SPEC.loader.exec_module(nmpack_inspect)


def _make_nmac(tag: bytes, payload: bytes = b"AAAA") -> tuple[bytes, bytes]:
    key = hashlib.sha256(tag).digest()
    blob = bytearray(128 + len(payload))
    struct.pack_into("<III", blob, 0, nmpack_inspect.NMAC_MAGIC, 12, 0)
    blob[64:96] = key
    blob[128:] = payload
    return key, bytes(blob)


def _write_nmpack(path: Path, items: list[tuple[bytes, bytes]]) -> None:
    items = sorted(items, key=lambda kv: kv[0])
    count = len(items)
    off = 16 + count * 48
    out = bytearray(nmpack_inspect.PACK_MAGIC + struct.pack("<II", count, 0))
    for key, blob in items:
        out.extend(key + struct.pack("<QQ", off, len(blob)))
        off += len(blob)
    for _, blob in items:
        out.extend(blob)
    path.write_bytes(out)


class TestNmpackInspect(unittest.TestCase):
    def test_inspect_and_diff(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            k1, b1 = _make_nmac(b"s1", b"1111")
            k2, b2_dev = _make_nmac(b"s2", b"2222")
            _, b2_host = _make_nmac(b"s2", b"22X2")
            k3, b3 = _make_nmac(b"s3", b"3333")
            k4, b4 = _make_nmac(b"s4", b"4444")

            dev_p = d / "dev.nmpack"
            host_p = d / "host.nmpack"
            _write_nmpack(dev_p, [(k1, b1), (k2, b2_dev), (k3, b3)])
            _write_nmpack(host_p, [(k1, b1), (k2, b2_host), (k4, b4)])

            _, meta = nmpack_inspect.load_nmpack(dev_p)
            self.assertEqual(meta["entry_count"], 3)

            res = nmpack_inspect.diff_nmpacks(dev_p, host_p)
            self.assertEqual(res["shared_keys"], 2)
            self.assertEqual(res["exact_match"], 1)
            self.assertEqual(res["payload_diff_count"], 1)
            self.assertEqual(res["payload_diffs"][0]["first_diff_offset"], 130)
            self.assertEqual(res["device_only_count"], 1)
            self.assertEqual(res["host_only_count"], 1)

    def test_check_host(self) -> None:
        res = nmpack_inspect.check_host_toolchain(None)
        self.assertIn("tools", res)
        self.assertIn("clang++", res["tools"])


if __name__ == "__main__":
    unittest.main()
