#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""4 KB chunk gzipped binary delta generator and verifier for BOOT.BIN deploys."""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
from typing import Any

MAGIC = b"MUYUDLT1"
VERSION = 1
DEFAULT_BLOCK_SIZE = 4096
MAX_BLOCK_SIZE = 16 * 1024 * 1024
SENTINEL = 0xFFFFFFFF
MAX_FILE_SIZE = 0xFFFFFFFE

# Fixed 104-byte little-endian header:
#   magic (8s), version (u32), block_size (u32),
#   base_size (u64), target_size (u64),
#   base_sha256 (32s), target_sha256 (32s),
#   flags (u32), entry_count (u32)
HEADER_FMT = "<8sIIQQ32s32sII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
ENTRY_HDR_FMT = "<II"
ENTRY_HDR_SIZE = struct.calcsize(ENTRY_HDR_FMT)


class DeltaError(ValueError):
    """Structured error raised for invalid, mismatched, or corrupt delta patches."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


def _read_exact(stream: Any, length: int) -> bytes:
    chunks: list[bytes] = []
    remaining = length
    while remaining > 0:
        piece = stream.read(remaining)
        if not piece:
            raise DeltaError("corrupt_delta", f"unexpected EOF (needed {length} bytes, got {length - remaining})")
        chunks.append(piece)
        remaining -= len(piece)
    return b"".join(chunks)


def _sha256_file(path: Path, block_size: int = 1024 * 1024) -> tuple[bytes, int]:
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as fh:
        while True:
            buf = fh.read(block_size)
            if not buf:
                break
            digest.update(buf)
            size += len(buf)
    return digest.digest(), size


def _parse_header_bytes(hdr: bytes) -> dict[str, Any]:
    if len(hdr) != HEADER_SIZE:
        raise DeltaError("corrupt_delta", f"truncated header ({len(hdr)} != {HEADER_SIZE})")
    magic, version, block_size, base_size, target_size, base_sha, target_sha, flags, entry_count = struct.unpack(
        HEADER_FMT, hdr
    )
    if magic != MAGIC:
        raise DeltaError("corrupt_delta", f"bad magic: {magic!r}")
    if version != VERSION:
        raise DeltaError("corrupt_delta", f"unsupported version: {version}")
    if block_size <= 0 or block_size > MAX_BLOCK_SIZE:
        raise DeltaError("corrupt_delta", f"invalid block_size: {block_size}")
    if base_size > MAX_FILE_SIZE or target_size > MAX_FILE_SIZE:
        raise DeltaError("file_too_large", f"file size exceeds 32-bit offset limit: base={base_size} target={target_size}")
    return {
        "magic": magic.decode("ascii"),
        "version": version,
        "block_size": block_size,
        "base_size": base_size,
        "target_size": target_size,
        "base_sha256": base_sha.hex(),
        "target_sha256": target_sha.hex(),
        "flags": flags,
        "entry_count": entry_count,
    }


def read_header(patch_path: Path) -> dict[str, Any]:
    """Read and validate the header of a gzipped delta patch."""
    try:
        with gzip.open(patch_path, "rb") as gz:
            hdr = _read_exact(gz, HEADER_SIZE)
    except DeltaError:
        raise
    except (OSError, EOFError, zlib_error()) as exc:
        raise DeltaError("corrupt_delta", f"failed to decompress patch header: {exc}") from exc
    return _parse_header_bytes(hdr)


def zlib_error() -> type[BaseException]:
    import zlib
    return zlib.error


def generate_delta(
    base_path: Path,
    target_path: Path,
    out_path: Path,
    *,
    block_size: int = DEFAULT_BLOCK_SIZE,
    compresslevel: int = 6,
) -> dict[str, Any]:
    """Generate a gzipped 4 KB chunk delta patch transforming base_path into target_path."""
    if block_size <= 0 or block_size > MAX_BLOCK_SIZE:
        raise DeltaError("invalid_args", f"block_size out of range: {block_size}")
    if not base_path.is_file():
        raise DeltaError("base_missing", f"base file not found: {base_path}")
    if not target_path.is_file():
        raise DeltaError("target_missing", f"target file not found: {target_path}")

    base_size_stat = base_path.stat().st_size
    target_size_stat = target_path.stat().st_size
    if base_size_stat > MAX_FILE_SIZE or target_size_stat > MAX_FILE_SIZE:
        raise DeltaError(
            "file_too_large",
            f"file exceeds 32-bit offset limit: base={base_size_stat} target={target_size_stat}",
        )

    base_hasher = hashlib.sha256()
    target_hasher = hashlib.sha256()
    entry_count = 0
    changed_bytes = 0
    base_offset = 0
    target_offset = 0

    out_path.parent.mkdir(parents=True, exist_ok=True)
    raw_tmp_fd, raw_tmp_name = tempfile.mkstemp(prefix=".muyu-delta-raw.", dir=str(out_path.parent))
    raw_tmp = Path(raw_tmp_name)
    gz_tmp_fd, gz_tmp_name = tempfile.mkstemp(prefix=".muyu-delta-gz.", dir=str(out_path.parent))
    os.close(gz_tmp_fd)
    gz_tmp = Path(gz_tmp_name)

    try:
        with os.fdopen(raw_tmp_fd, "wb") as raw_fh, base_path.open("rb") as base_fh, target_path.open("rb") as tgt_fh:
            while True:
                b_chunk = base_fh.read(block_size)
                t_chunk = tgt_fh.read(block_size)
                if not b_chunk and not t_chunk:
                    break
                if b_chunk:
                    base_hasher.update(b_chunk)
                    base_offset += len(b_chunk)
                if t_chunk:
                    target_hasher.update(t_chunk)
                    if b_chunk != t_chunk:
                        if target_offset >= SENTINEL:
                            raise DeltaError("file_too_large", f"offset exceeds 32-bit limit: {target_offset}")
                        raw_fh.write(struct.pack(ENTRY_HDR_FMT, target_offset, len(t_chunk)))
                        raw_fh.write(t_chunk)
                        entry_count += 1
                        changed_bytes += len(t_chunk)
                    target_offset += len(t_chunk)

        if base_offset != base_size_stat or target_offset != target_size_stat:
            raise DeltaError(
                "size_mismatch",
                f"file size changed during read (base={base_offset}!={base_size_stat}, target={target_offset}!={target_size_stat})",
            )

        base_digest = base_hasher.digest()
        target_digest = target_hasher.digest()
        header = struct.pack(
            HEADER_FMT,
            MAGIC,
            VERSION,
            block_size,
            base_offset,
            target_offset,
            base_digest,
            target_digest,
            0,
            entry_count,
        )

        with gz_tmp.open("wb") as gz_raw:
            with gzip.GzipFile(filename="", mode="wb", compresslevel=compresslevel, mtime=0, fileobj=gz_raw) as gz:
                gz.write(header)
                with raw_tmp.open("rb") as raw_in:
                    while True:
                        buf = raw_in.read(1024 * 1024)
                        if not buf:
                            break
                        gz.write(buf)
                gz.write(struct.pack("<I", SENTINEL))

        os.replace(gz_tmp, out_path)
    except Exception:
        if gz_tmp.exists():
            gz_tmp.unlink()
        raise
    finally:
        if raw_tmp.exists():
            raw_tmp.unlink()

    patch_bytes = out_path.stat().st_size
    ratio = round(patch_bytes / target_offset, 6) if target_offset > 0 else 0.0
    return {
        "ok": True,
        "command": "delta",
        "base": str(base_path),
        "target": str(target_path),
        "patch": str(out_path),
        "block_size": block_size,
        "base_size": base_offset,
        "target_size": target_offset,
        "base_sha256": base_digest.hex(),
        "target_sha256": target_digest.hex(),
        "changed_blocks": entry_count,
        "changed_bytes": changed_bytes,
        "patch_bytes": patch_bytes,
        "ratio": ratio,
    }


def apply_delta(
    patch_path: Path,
    base_path: Path,
    out_path: Path,
    *,
    expect_sha256: str | None = None,
) -> dict[str, Any]:
    """Reference Python delta applier verifying header, base SHA, bounds, and target SHA."""
    if not base_path.is_file():
        raise DeltaError("base_missing", f"base file not found: {base_path}")
    if not patch_path.is_file():
        raise DeltaError("patch_missing", f"patch file not found: {patch_path}")

    expect_norm = expect_sha256.strip().lower() if expect_sha256 else None
    header = read_header(patch_path)
    if expect_norm and expect_norm != header["target_sha256"]:
        raise DeltaError(
            "expect_sha256_mismatch",
            f"patch target_sha256 {header['target_sha256']} != expected {expect_norm}",
        )

    base_digest, base_size = _sha256_file(base_path)
    if base_size != header["base_size"]:
        raise DeltaError(
            "size_mismatch",
            f"base file size ({base_size}) != patch base_size ({header['base_size']})",
        )
    if base_digest.hex() != header["base_sha256"]:
        raise DeltaError(
            "base_sha256_mismatch",
            f"base sha256 {base_digest.hex()} != patch base_sha256 {header['base_sha256']}",
        )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_fd, tmp_name = tempfile.mkstemp(prefix=".muyu-delta-out.", dir=str(out_path.parent))
    os.close(tmp_fd)
    tmp_out = Path(tmp_name)
    applied = 0
    changed_bytes = 0

    try:
        with base_path.open("rb") as src, tmp_out.open("wb") as dst:
            while True:
                buf = src.read(1024 * 1024)
                if not buf:
                    break
                dst.write(buf)

        with gzip.open(patch_path, "rb") as gz, tmp_out.open("r+b") as dst:
            hdr_again = _parse_header_bytes(_read_exact(gz, HEADER_SIZE))
            if hdr_again != header:
                raise DeltaError("corrupt_delta", "patch header changed between passes")
            seen_sentinel = False
            while True:
                off = struct.unpack("<I", _read_exact(gz, 4))[0]
                if off == SENTINEL:
                    trailing = gz.read(1)
                    if trailing:
                        raise DeltaError("corrupt_delta", "unexpected trailing bytes after sentinel")
                    seen_sentinel = True
                    break
                if applied >= header["entry_count"]:
                    raise DeltaError("corrupt_delta", "more entries than declared entry_count")
                length = struct.unpack("<I", _read_exact(gz, 4))[0]
                if length <= 0 or length > header["block_size"]:
                    raise DeltaError("corrupt_delta", f"invalid entry length {length} at offset {off}")
                if off > header["target_size"] or length > header["target_size"] - off:
                    raise DeltaError("corrupt_delta", f"entry out of bounds: offset={off} len={length}")
                data = _read_exact(gz, length)
                dst.seek(off)
                dst.write(data)
                applied += 1
                changed_bytes += length
            if not seen_sentinel:
                raise DeltaError("corrupt_delta", "missing sentinel")
            if applied != header["entry_count"]:
                raise DeltaError("corrupt_delta", f"entry count mismatch ({applied} != {header['entry_count']})")
            dst.truncate(header["target_size"])
            dst.flush()
            os.fsync(dst.fileno())

        out_digest, out_size = _sha256_file(tmp_out)
        if out_size != header["target_size"]:
            raise DeltaError("size_mismatch", f"output size {out_size} != target_size {header['target_size']}")
        if out_digest.hex() != header["target_sha256"]:
            raise DeltaError(
                "patched_sha256_mismatch",
                f"output sha256 {out_digest.hex()} != patch target_sha256 {header['target_sha256']}",
            )
        if expect_norm and out_digest.hex() != expect_norm:
            raise DeltaError(
                "patched_sha256_mismatch",
                f"output sha256 {out_digest.hex()} != expected {expect_norm}",
            )
        os.replace(tmp_out, out_path)
        readback_digest, readback_size = _sha256_file(out_path)
        if readback_size != header["target_size"] or readback_digest.hex() != header["target_sha256"]:
            raise DeltaError(
                "readback_sha256_mismatch",
                f"post-replace readback mismatch: size={readback_size} sha256={readback_digest.hex()}",
            )
    except DeltaError:
        if tmp_out.exists():
            tmp_out.unlink()
        raise
    except (OSError, EOFError, zlib_error()) as exc:
        if tmp_out.exists():
            tmp_out.unlink()
        raise DeltaError("corrupt_delta", f"failed to apply patch: {exc}") from exc

    return {
        "ok": True,
        "command": "delta-apply",
        "patch": str(patch_path),
        "base": str(base_path),
        "out": str(out_path),
        "bytes": readback_size,
        "base_sha256": header["base_sha256"],
        "target_sha256": readback_digest.hex(),
        "readback_sha256": readback_digest.hex(),
        "changed_blocks": applied,
        "changed_bytes": changed_bytes,
        "verified": True,
    }


def _emit_error(command: str, exc: DeltaError) -> int:
    print(json.dumps({"ok": False, "command": command, "error_code": exc.code, "error": exc.message}))
    return 3 if exc.code == "size_mismatch" else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_gen = sub.add_parser("generate", help="Generate a gzipped 4 KB chunk delta patch")
    p_gen.add_argument("base", type=Path, help="Path to base BOOT.BIN")
    p_gen.add_argument("target", type=Path, help="Path to target BOOT.BIN")
    p_gen.add_argument("output", type=Path, help="Path to output .delta.gz patch")
    p_gen.add_argument("--block-size", type=int, default=DEFAULT_BLOCK_SIZE)
    p_gen.add_argument("--level", type=int, default=6, help="gzip compression level (1-9)")

    p_ins = sub.add_parser("inspect", help="Inspect header of a gzipped delta patch")
    p_ins.add_argument("patch", type=Path, help="Path to .delta.gz patch")

    p_app = sub.add_parser("apply", help="Apply a gzipped delta patch (reference verifier)")
    p_app.add_argument("patch", type=Path, help="Path to .delta.gz patch")
    p_app.add_argument("base", type=Path, help="Path to base BOOT.BIN")
    p_app.add_argument("output", type=Path, help="Path to reconstructed BOOT.BIN")
    p_app.add_argument("--expect-sha256", default=None)

    args = ap.parse_args(argv)
    try:
        if args.cmd == "generate":
            res = generate_delta(
                args.base,
                args.target,
                args.output,
                block_size=args.block_size,
                compresslevel=args.level,
            )
        elif args.cmd == "inspect":
            res = {"ok": True, "command": "delta-inspect", **read_header(args.patch)}
        else:
            res = apply_delta(args.patch, args.base, args.output, expect_sha256=args.expect_sha256)
    except DeltaError as exc:
        return _emit_error(f"delta-{args.cmd}", exc)

    print(json.dumps(res))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
