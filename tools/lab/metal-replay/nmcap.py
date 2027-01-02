#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Minimal deterministic Metal capture container (.nmcap) and RGBA8/BGRA8 pixel-diff tool."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import sys
import zlib
from typing import Any

NMCAP_MAGIC = b"NMCAP001"
NMCAP_VERSION = 1

CHUNK_META_JSON = 1
CHUNK_RESOURCE_BLOB = 2
CHUNK_COMMAND_BATCH = 3
CHUNK_GOLDEN_FRAME = 4

FMT_RGBA8 = 1
FMT_BGRA8 = 2

CHUNK_NAMES = {
    CHUNK_META_JSON: "META_JSON",
    CHUNK_RESOURCE_BLOB: "RESOURCE_BLOB",
    CHUNK_COMMAND_BATCH: "COMMAND_BATCH",
    CHUNK_GOLDEN_FRAME: "GOLDEN_FRAME",
}


def pack_nmcap(chunks: list[tuple[int, int, bytes]], out_path: Path, flags: int = 0) -> str:
    """Write a deterministic NMCAP001 container and return its SHA-256 hex digest."""
    hdr_prefix = NMCAP_MAGIC + struct.pack("<IIII", NMCAP_VERSION, flags, len(chunks), 0)
    hdr_crc = zlib.crc32(hdr_prefix) & 0xFFFFFFFF
    header = hdr_prefix + struct.pack("<II", hdr_crc, 0)

    h = hashlib.sha256()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(header)
        h.update(header)
        for kind, cflags, payload in chunks:
            ch = struct.pack("<IIQ", kind, cflags, len(payload))
            f.write(ch)
            h.update(ch)
            f.write(payload)
            h.update(payload)
    return h.hexdigest()


def read_nmcap(path: Path) -> tuple[dict[str, Any], list[tuple[int, int, bytes]]]:
    """Read and validate an NMCAP001 container."""
    data = path.read_bytes()
    if len(data) < 32 or data[:8] != NMCAP_MAGIC:
        raise ValueError(f"{path}: bad NMCAP001 magic")
    version, flags, count, reserved, hdr_crc, _pad = struct.unpack_from("<IIIIII", data, 8)
    expected_crc = zlib.crc32(data[:24]) & 0xFFFFFFFF
    if hdr_crc != expected_crc:
        raise ValueError(f"{path}: header CRC mismatch (got 0x{hdr_crc:08x}, expected 0x{expected_crc:08x})")
    if version != NMCAP_VERSION or reserved != 0:
        raise ValueError(f"{path}: unsupported version={version} reserved={reserved}")

    pos = 32
    chunks: list[tuple[int, int, bytes]] = []
    for i in range(count):
        if pos + 16 > len(data):
            raise ValueError(f"{path}: truncated chunk header {i}")
        kind, cflags, sz = struct.unpack_from("<IIQ", data, pos)
        pos += 16
        if pos + sz > len(data):
            raise ValueError(f"{path}: truncated chunk payload {i}")
        chunks.append((kind, cflags, data[pos : pos + sz]))
        pos += sz
    if pos != len(data):
        raise ValueError(f"{path}: trailing bytes after chunks ({len(data) - pos})")

    summary: dict[str, Any] = {
        "path": str(path),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "version": version,
        "flags": flags,
        "chunk_count": count,
        "chunks": [
            {"index": i, "kind": CHUNK_NAMES.get(k, str(k)), "flags": cf, "bytes": len(p)}
            for i, (k, cf, p) in enumerate(chunks)
        ],
    }
    return summary, chunks


def encode_golden_frame(width: int, height: int, fmt: int, pixels: bytes) -> bytes:
    """Encode a GOLDEN_FRAME chunk payload."""
    expected = width * height * 4
    if len(pixels) != expected:
        raise ValueError(f"Expected {expected} pixel bytes for {width}x{height}x4, got {len(pixels)}")
    return struct.pack("<III", width, height, fmt) + pixels


def diff_pixels(
    a_pixels: bytes,
    b_pixels: bytes,
    *,
    width: int,
    height: int,
    tolerance: int = 0,
) -> dict[str, Any]:
    """Compare two RGBA8/BGRA8 framebuffers pixel-by-pixel."""
    expected = width * height * 4
    if len(a_pixels) != expected or len(b_pixels) != expected:
        raise ValueError(f"Pixel size mismatch: expected {expected}, got {len(a_pixels)} and {len(b_pixels)}")
    total_pixels = width * height
    if total_pixels == 0:
        raise ValueError("Empty framebuffer")

    max_abs = 0
    sum_abs = 0
    sum_sq = 0
    failing_pixels = 0
    for i in range(0, expected, 4):
        px_fail = False
        for c in range(4):
            d = abs(a_pixels[i + c] - b_pixels[i + c])
            if d > max_abs:
                max_abs = d
            sum_abs += d
            sum_sq += d * d
            if d > tolerance:
                px_fail = True
        if px_fail:
            failing_pixels += 1

    mean_abs = sum_abs / expected
    mse = sum_sq / expected
    psnr = float("inf") if mse == 0.0 else (20.0 * math.log10(255.0 / math.sqrt(mse)))
    return {
        "width": width,
        "height": height,
        "tolerance": tolerance,
        "exact_match": max_abs == 0,
        "pass": failing_pixels == 0,
        "max_abs_diff": max_abs,
        "mean_abs_diff": round(mean_abs, 4),
        "failing_pixels": failing_pixels,
        "total_pixels": total_pixels,
        "failing_pct": round(100.0 * failing_pixels / total_pixels, 4),
        "psnr_db": "inf" if math.isinf(psnr) else round(psnr, 2),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Validate and inspect an NMCAP001 file")
    p_ins.add_argument("capture", type=Path)

    p_diff = sub.add_parser("diff-pixels", help="Compare two raw RGBA8/BGRA8 dumps")
    p_diff.add_argument("host_raw", type=Path)
    p_diff.add_argument("tablet_raw", type=Path)
    p_diff.add_argument("--width", type=int, required=True)
    p_diff.add_argument("--height", type=int, required=True)
    p_diff.add_argument("--tolerance", type=int, default=0)

    args = ap.parse_args()
    if args.cmd == "inspect":
        summary, _ = read_nmcap(args.capture)
        print(json.dumps(summary, indent=2))
        return 0
    if args.cmd == "diff-pixels":
        res = diff_pixels(
            args.host_raw.read_bytes(),
            args.tablet_raw.read_bytes(),
            width=args.width,
            height=args.height,
            tolerance=args.tolerance,
        )
        print(json.dumps(res, indent=2))
        return 0 if res["pass"] else 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
