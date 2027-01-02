#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for Storage.appex fixup table and offline patcher."""
from __future__ import annotations

import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
FIXUPS = ROOT / "fixups-26C5035r.toml"
SCRIPT = ROOT / "build-storage-appex.py"


def load_module():
    spec = importlib.util.spec_from_file_location("build_storage_appex", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_synthetic(fixups: list[dict], corrupt_index: int | None = None) -> bytes:
    max_off = max(int(e["offset"]) for e in fixups)
    buf = bytearray(max_off + 16)
    for idx, entry in enumerate(fixups):
        off = int(entry["offset"])
        raw = bytes.fromhex(entry["original"])
        if corrupt_index == idx:
            raw = b"\xde\xad\xbe\xef"
        buf[off : off + 4] = raw
    return bytes(buf)


def test_arm64_encodings(fixups: list[dict]) -> None:
    assert len(fixups) == 8
    slices = {e["slice"] for e in fixups}
    assert slices == {"arm64e-cpusub-2", "arm64e-cpusub-0xc"}
    for entry in fixups:
        orig_insn = struct.unpack("<I", bytes.fromhex(entry["original"]))[0]
        repl_insn = struct.unpack("<I", bytes.fromhex(entry["replacement"]))[0]
        # Original instruction must be ARM64 BL (bits [31:26] == 0b100101 -> 0x94xxxxxx).
        assert (orig_insn >> 26) == 0b100101, f"expected BL, got {hex(orig_insn)}"
        # Replacement must be ARM64 `mov x0, #0` (0xd2800000).
        assert repl_insn == 0xD2800000, f"expected mov x0,#0, got {hex(repl_insn)}"


def main() -> int:
    mod = load_module()
    target, fixups = mod.load_fixups(FIXUPS)
    assert target["build"] == "26C5035r"
    test_arm64_encodings(fixups)

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        src = td_path / "Storage.mock"
        out = td_path / "Storage.patched"
        bad = td_path / "Storage.bad"
        src.write_bytes(make_synthetic(fixups))
        bad.write_bytes(make_synthetic(fixups, corrupt_index=3))

        # Dry-run succeeds and writes no output.
        subprocess.run(
            [sys.executable, str(SCRIPT), "--input", str(src), "--output", str(out), "--dry-run", "--no-sign"],
            check=True,
        )
        assert not out.exists()

        # Patch without signing (synthetic non-Mach-O fixture).
        subprocess.run(
            [sys.executable, str(SCRIPT), "--input", str(src), "--output", str(out), "--no-sign", "--pagesize", "16384"],
            check=True,
        )
        patched = out.read_bytes()
        for entry in fixups:
            off = int(entry["offset"])
            assert patched[off : off + 4] == bytes.fromhex(entry["replacement"])

        # Idempotent re-run succeeds.
        buf2 = bytearray(patched)
        actions2, already = mod.apply_fixups(buf2, fixups)
        assert already is True and actions2 == []

        # Mismatched bytes fail closed.
        res = subprocess.run(
            [sys.executable, str(SCRIPT), "--input", str(bad), "--output", str(td_path / "bad.out"), "--no-sign"],
            capture_output=True,
            text=True,
        )
        assert res.returncode != 0
        assert "byte mismatch" in res.stderr or "byte mismatch" in res.stdout

        # Partial patch state fails closed.
        partial = bytearray(src.read_bytes())
        off0 = int(fixups[0]["offset"])
        partial[off0 : off0 + 4] = bytes.fromhex(fixups[0]["replacement"])
        try:
            mod.apply_fixups(partial, fixups)
        except ValueError as exc:
            assert "partial patch" in str(exc)
        else:
            raise AssertionError("expected partial patch failure")

    print("storage-appex tests passed: 8 fixup sites (2 arm64e slices), fail-closed checks OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
