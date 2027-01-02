#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect, validate, and byte-compare NMAIRPK1 shader cache packs and host compiler readiness."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys
from typing import Any

PACK_MAGIC = b"NMAIRPK1"
NMAC_MAGIC = 0x43414D4E
K_PACK_MAX_ENTRIES = 1 << 20

MESA_REQUIRED_LIBS = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
)


def load_nmpack(path: Path) -> tuple[dict[str, bytes], dict[str, Any]]:
    """Validate and parse an NMAIRPK1 file into {hex_key: blob} and metadata."""
    data = path.read_bytes()
    if len(data) < 16 or data[:8] != PACK_MAGIC:
        raise ValueError(f"{path}: bad NMAIRPK1 header")
    count, reserved = struct.unpack_from("<II", data, 8)
    if reserved != 0 or count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"{path}: invalid count={count} reserved={reserved}")
    table_end = 16 + count * 48
    if table_end > len(data):
        raise ValueError(f"{path}: truncated index table")

    entries: dict[str, bytes] = {}
    sizes: list[int] = []
    prev_key: bytes | None = None
    for i in range(count):
        key = data[16 + i * 48 : 16 + i * 48 + 32]
        off, sz = struct.unpack_from("<QQ", data, 16 + i * 48 + 32)
        if prev_key is not None and key <= prev_key:
            raise ValueError(f"{path}: keys not strictly sorted at index {i}")
        prev_key = key
        if off < table_end or sz < 128 or off + sz > len(data):
            raise ValueError(f"{path}: entry {i} out of bounds (off={off}, sz={sz})")
        magic = struct.unpack_from("<I", data, off)[0]
        if magic != NMAC_MAGIC:
            raise ValueError(f"{path}: entry {i} bad NMAC magic 0x{magic:08x}")
        if data[off + 64 : off + 96] != key:
            raise ValueError(f"{path}: entry {i} embedded key mismatch")
        blob = data[off : off + sz]
        entries[key.hex()] = blob
        sizes.append(sz)

    meta = {
        "path": str(path),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "entry_count": count,
        "min_entry_bytes": min(sizes),
        "max_entry_bytes": max(sizes),
        "mean_entry_bytes": round(sum(sizes) / len(sizes), 1),
    }
    return entries, meta


def diff_nmpacks(device_path: Path, host_path: Path) -> dict[str, Any]:
    """Byte-compare device vs host NMAIRPK1 files by 32-byte key."""
    dev_entries, dev_meta = load_nmpack(device_path)
    host_entries, host_meta = load_nmpack(host_path)

    dev_keys = set(dev_entries)
    host_keys = set(host_entries)
    shared = sorted(dev_keys & host_keys)
    exact = 0
    payload_diffs: list[dict[str, Any]] = []
    for k in shared:
        db = dev_entries[k]
        hb = host_entries[k]
        if db == hb:
            exact += 1
        else:
            first_diff = next((i for i in range(min(len(db), len(hb))) if db[i] != hb[i]), min(len(db), len(hb)))
            payload_diffs.append({
                "key": k,
                "device_bytes": len(db),
                "host_bytes": len(hb),
                "first_diff_offset": first_diff,
            })

    return {
        "device": dev_meta,
        "host": host_meta,
        "shared_keys": len(shared),
        "exact_match": exact,
        "payload_diff_count": len(payload_diffs),
        "device_only_count": len(dev_keys - host_keys),
        "host_only_count": len(host_keys - dev_keys),
        "payload_diffs": payload_diffs[:50],
        "device_only_sample": sorted(dev_keys - host_keys)[:20],
        "host_only_sample": sorted(host_keys - dev_keys)[:20],
    }


def check_host_toolchain(mesa_build: Path | None = None) -> dict[str, Any]:
    """Report availability of macOS arm64 offline shader compiler dependencies."""
    extra_path = ":".join([
        "/opt/homebrew/opt/bison/bin",
        "/opt/homebrew/opt/llvm/bin",
        os.environ.get("PATH", ""),
    ])
    tools = {
        name: shutil.which(name, path=extra_path)
        for name in ("clang++", "meson", "ninja", "cmake", "python3", "bison", "llvm-config")
    }
    mesa_status: dict[str, Any] = {"checked": False}
    if mesa_build is not None:
        missing = [lib for lib in MESA_REQUIRED_LIBS if not (mesa_build / lib).is_file()]
        mesa_status = {
            "checked": True,
            "path": str(mesa_build),
            "ready": len(missing) == 0,
            "present": len(MESA_REQUIRED_LIBS) - len(missing),
            "total": len(MESA_REQUIRED_LIBS),
            "missing": missing,
        }
    return {
        "platform": sys.platform,
        "tools": tools,
        "tools_ready": all(v is not None for v in tools.values()),
        "mesa_host": mesa_status,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Validate and summarize an NMAIRPK1 file")
    p_ins.add_argument("pack", type=Path)

    p_diff = sub.add_parser("diff", help="Byte-compare two NMAIRPK1 files")
    p_diff.add_argument("device_pack", type=Path)
    p_diff.add_argument("host_pack", type=Path)
    p_diff.add_argument("--json-out", type=Path, default=None)

    p_chk = sub.add_parser("check-host", help="Check host offline shader compiler toolchain readiness")
    p_chk.add_argument("--mesa-build", type=Path, default=None)

    args = ap.parse_args()
    if args.cmd == "inspect":
        _, meta = load_nmpack(args.pack)
        print(json.dumps(meta, indent=2))
        return 0
    if args.cmd == "diff":
        res = diff_nmpacks(args.device_pack, args.host_pack)
        text = json.dumps(res, indent=2)
        if args.json_out:
            args.json_out.write_text(text, encoding="utf-8")
        print(text)
        return 0 if (res["payload_diff_count"] == 0 and res["device_only_count"] == 0 and res["host_only_count"] == 0) else 1
    if args.cmd == "check-host":
        res = check_host_toolchain(args.mesa_build)
        print(json.dumps(res, indent=2))
        return 0 if res["tools_ready"] and (not res["mesa_host"]["checked"] or res["mesa_host"]["ready"]) else 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
