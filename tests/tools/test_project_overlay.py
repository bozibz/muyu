#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic offline unit tests for tools/project_overlay.py."""
from __future__ import annotations

import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
import uuid

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))
sys.path.insert(0, str(REPO_ROOT / "image"))

import apfs_macos  # noqa: E402
import build_volumes  # noqa: E402
import packed_ramdisk  # noqa: E402
import project_overlay as overlay  # noqa: E402
import trust_gate  # noqa: E402

PAGE_SHIFT = {4096: 12, 16384: 14}
HASH_SIZES = {1: ("sha1", 20), 2: ("sha256", 32), 3: ("sha256", 20), 4: ("sha384", 48)}


def make_code_directory(
    payload: bytes,
    *,
    ident: str = "org.example.synthetic",
    pagesize: int = 4096,
    hash_type: int = 2,
    flags: int = overlay.CS_ADHOC,
    version: int = 0x20400,
    n_special: int = 0,
    override_n_code: int | None = None,
    override_page_shift: int | None = None,
    override_code_limit: int | None = None,
    override_hash_size: int | None = None,
) -> bytes:
    """Build a synthetic CS_CodeDirectory blob for testing."""
    algo, std_hash_size = HASH_SIZES[hash_type]
    hash_size = std_hash_size if override_hash_size is None else override_hash_size
    page_shift = PAGE_SHIFT[pagesize] if override_page_shift is None else override_page_shift
    code_limit = len(payload) if override_code_limit is None else override_code_limit
    ident_bytes = ident.encode("utf-8") + b"\x00"
    ident_off = 44
    special_bytes = b"\x00" * (n_special * std_hash_size)
    hash_off = ident_off + len(ident_bytes) + len(special_bytes)

    page_hashes = []
    for off in range(0, len(payload), pagesize):
        chunk = payload[off : off + pagesize]
        page_hashes.append(hashlib.new(algo, chunk).digest()[:std_hash_size])
    n_code = len(page_hashes) if override_n_code is None else override_n_code
    body = ident_bytes + special_bytes + b"".join(page_hashes)
    total_len = 44 + len(body)
    header = struct.pack(
        ">9I4BI",
        overlay.CSMAGIC_CODEDIRECTORY,
        total_len,
        version,
        flags,
        hash_off,
        ident_off,
        n_special,
        n_code,
        code_limit,
        hash_size,
        hash_type,
        0,  # platform
        page_shift,
        0,  # spare2
    )
    return header + body


def make_superblob(blobs: list[tuple[int, bytes]], *, magic: int = overlay.CSMAGIC_EMBEDDED_SIGNATURE) -> bytes:
    """Wrap blobs in a big-endian CS_SuperBlob."""
    header_len = 12 + 8 * len(blobs)
    cursor = header_len
    index = []
    chunks = []
    for slot_type, blob in blobs:
        index.append(struct.pack(">2I", slot_type, cursor))
        chunks.append(blob)
        cursor += len(blob)
    return struct.pack(">3I", magic, cursor, len(blobs)) + b"".join(index) + b"".join(chunks)


def make_thin_macho64(
    *,
    cpu: int = overlay.CPU_TYPE_ARM64,
    subtype: int = 0x80000002,
    filetype: int = 8,  # MH_BUNDLE
    signed: bool = True,
    pagesize: int = 4096,
    hash_type: int = 2,
    body_bytes: bytes = b"\x00" * 64,
    ident: str = "org.example.synthetic",
    cd_kwargs: dict | None = None,
    superblob_override: bytes | None = None,
) -> bytes:
    """Build a synthetic 64-bit little-endian Mach-O with optional LC_CODE_SIGNATURE."""
    ncmds = 1 if (signed or superblob_override is not None) else 0
    sizeofcmds = 16 if ncmds else 0
    header = struct.pack("<8I", overlay.MH_MAGIC_64, cpu, subtype, filetype, ncmds, sizeofcmds, 0, 0)
    if not ncmds:
        return header + body_bytes

    payload = header + struct.pack("<4I", overlay.LC_CODE_SIGNATURE, 16, 0, 0) + body_bytes
    sig_off = len(payload)
    # Rebuild header + load command with final sig_off and sig_size.
    if superblob_override is not None:
        sb = superblob_override
    else:
        placeholder_payload = header + struct.pack("<4I", overlay.LC_CODE_SIGNATURE, 16, sig_off, 0) + body_bytes
        cd_kw = dict(cd_kwargs or {})
        cd = make_code_directory(placeholder_payload, ident=ident, pagesize=pagesize, hash_type=hash_type, **cd_kw)
        sb = make_superblob([(0, cd)])
    # CodeDirectory hashes bytes up to sig_off; if sig_size sits inside the command, re-sign with exact sig_size.
    if superblob_override is None:
        final_prefix = header + struct.pack("<4I", overlay.LC_CODE_SIGNATURE, 16, sig_off, len(sb)) + body_bytes
        cd_kw = dict(cd_kwargs or {})
        cd = make_code_directory(final_prefix, ident=ident, pagesize=pagesize, hash_type=hash_type, **cd_kw)
        sb = make_superblob([(0, cd)])
    else:
        final_prefix = header + struct.pack("<4I", overlay.LC_CODE_SIGNATURE, 16, sig_off, len(sb)) + body_bytes
    return final_prefix + sb


def make_fat_macho(slices: list[tuple[int, int, bytes]], *, magic: int = overlay.FAT_MAGIC) -> bytes:
    """Wrap thin Mach-O slices in a 32-bit big-endian fat header."""
    offset = 8 + 20 * len(slices)
    arches = []
    blobs = []
    for cpu, subtype, data in slices:
        # Align each slice to 8 bytes for neatness.
        pad = (-offset) % 8
        if pad:
            blobs.append(b"\x00" * pad)
            offset += pad
        arches.append(struct.pack(">5I", cpu, subtype, offset, len(data), 3))
        blobs.append(data)
        offset += len(data)
    return struct.pack(">2I", magic, len(slices)) + b"".join(arches) + b"".join(blobs)


def make_v2_trustcache(entries: list[tuple[str, int]], *, ns: str = "synthetic-base:") -> bytes:
    """Build a single-module v2 trustcache binary matching image/trust_gate.py."""
    ordered = sorted(set(entries))
    raw = b"".join(bytes.fromhex(h) + bytes([t, 0, 0, 0]) for h, t in ordered)
    ident = uuid.uuid5(uuid.NAMESPACE_URL, ns + hashlib.sha256(raw).hexdigest())
    mod = struct.pack("<I16sI", 2, ident.bytes, len(ordered)) + raw
    return struct.pack("<2I", 1, 8) + mod


def write_synthetic_bundle(
    root: Path,
    *,
    pagesize: int = 4096,
    include_marker: bool = True,
    marker_as_symlink: bool = False,
    binary_bytes: bytes | None = None,
    extra_entries: list[dict] | None = None,
    mounts: list[str] | None = None,
    required_markers: list[str] | None = None,
    extra_path: str | None = None,
) -> dict:
    """Populate a temporary directory with a synthetic NativeAdrenoMetalV2 overlay."""
    bin_dir = root / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    if binary_bytes is None:
        binary_bytes = make_thin_macho64(pagesize=pagesize, body_bytes=b"NM2SYNTH" + b"\x11" * 128)
    bin_path = bin_dir / "NativeAdrenoMetalV2"
    bin_path.write_bytes(binary_bytes)
    os.chmod(bin_path, 0o755)

    plist_path = bin_dir / "Info.plist"
    plist_path.write_bytes(b"<plist></plist>\n")
    os.chmod(plist_path, 0o644)

    marker_path = bin_dir / "NativeAdrenoMetalV2.publish"
    marker_path.write_bytes(b"")
    os.chmod(marker_path, 0o644)

    entries = [
        {
            "path": extra_path
            or "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
            "source": "bin/NativeAdrenoMetalV2",
            "mode": "0755",
        },
        {
            "path": "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/Info.plist",
            "source": "bin/Info.plist",
            "mode": "0644",
        },
    ]
    if include_marker:
        if marker_as_symlink:
            entries.append(
                {
                    "path": "Library/GPUBundles/NativeAdrenoMetalV2.publish",
                    "symlink": "NativeAdrenoMetalV2.bundle",
                    "mode": "0755",
                }
            )
        else:
            entries.append(
                {
                    "path": "Library/GPUBundles/NativeAdrenoMetalV2.publish",
                    "source": "bin/NativeAdrenoMetalV2.publish",
                    "mode": "0644",
                }
            )
    if extra_entries:
        entries.extend(extra_entries)

    return {
        "schema_version": 1,
        "build_id": "synthetic-test-01",
        "pagesize": pagesize,
        "mounts": ["Library/GPUBundles"] if mounts is None else mounts,
        "required_markers": (
            ["Library/GPUBundles/NativeAdrenoMetalV2.publish"]
            if required_markers is None
            else required_markers
        ),
        "entries": entries,
    }


class ProjectOverlayTests(unittest.TestCase):
    def test_valid_thin_and_fat_macho_covered_passes_build_and_verify(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            thin = make_thin_macho64(pagesize=4096, body_bytes=b"THIN" + b"\xaa" * 200, ident="org.example.thin")
            arm64 = make_thin_macho64(
                cpu=overlay.CPU_TYPE_ARM64,
                pagesize=4096,
                hash_type=4,  # SHA-384 preferred by XNU
                body_bytes=b"ARM64" + b"\xbb" * 100,
                ident="org.example.fat",
            )
            x86_unsigned = make_thin_macho64(
                cpu=overlay.CPU_TYPE_X86_64,
                subtype=3,
                signed=False,
                body_bytes=b"X86" + b"\xcc" * 40,
            )
            fat = make_fat_macho([(overlay.CPU_TYPE_X86_64, 3, x86_unsigned), (overlay.CPU_TYPE_ARM64, 0x80000002, arm64)])
            fat_path = root / "bin/helper-fat"
            fat_path.parent.mkdir(parents=True, exist_ok=True)
            fat_path.write_bytes(fat)

            shader = make_thin_macho64(
                cpu=overlay.CPU_TYPE_APPLE_GPU,
                subtype=0,
                filetype=overlay.MH_GPU_EXECUTE,
                signed=False,
                body_bytes=b"GPU" * 20,
            )
            shader_path = root / "bin/shader.air"
            shader_path.write_bytes(shader)

            # Long nested path (>100 chars) exercises USTAR prefix splitting deterministically.
            long_rel = (
                "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/Resources/"
                "synthetic-nested-directory-for-ustar-prefix-test/data.txt"
            )
            (root / "bin/data.txt").write_bytes(b"hello overlay\n")

            manifest = write_synthetic_bundle(
                root,
                pagesize=4096,
                binary_bytes=thin,
                extra_entries=[
                    {"path": "Library/GPUBundles/bin/helper-fat", "source": "bin/helper-fat", "mode": "0755"},
                    {"path": "Library/GPUBundles/bin/shader.air", "source": "bin/shader.air", "mode": "0644"},
                    {"path": "Library/GPUBundles/current", "symlink": "NativeAdrenoMetalV2.bundle", "mode": "0755"},
                    {"path": long_rel, "source": "bin/data.txt", "mode": "0644"},
                ],
            )
            base_tc = make_v2_trustcache([("11" * 20, 2)])
            result = overlay.build_overlay(manifest, base_dir=root, pagesize=4096, base_trustcache_blob=base_tc)

            # Generated v2 trustcache must parse identically under image/trust_gate.py.
            tc_hashes = trust_gate.trusted(result.trustcache_bytes)
            self.assertIn(("11" * 20, 2), tc_hashes)
            excluded = [s for s in result.slices if s.excluded_reason is not None]
            self.assertEqual(len(excluded), 2)
            for s in result.slices:
                if s.excluded_reason is None:
                    self.assertIn((s.cdhash, s.hash_type), tc_hashes)

            archive_path = root / "out/project.tar"
            manifest_path = root / "out/overlay-manifest.json"
            tc_path = root / "out/project.trustcache"
            archive_path.parent.mkdir()
            archive_path.write_bytes(result.archive_bytes)
            manifest_path.write_bytes(result.manifest_bytes)
            tc_path.write_bytes(result.trustcache_bytes)

            report = overlay.verify_overlay_archive(
                archive_path, manifest_path, trustcache_path=tc_path, pagesize=4096
            )
            self.assertEqual(report["status"], "PASS")
            self.assertEqual(report["macho_slices"], 4)
            self.assertEqual(report["pagesize"], 4096)

    def test_missing_macho_in_trustcache_rejected_on_build_and_verify(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = write_synthetic_bundle(root, pagesize=4096)
            stale_tc = make_v2_trustcache([("aa" * 20, 2)])

            with self.assertRaisesRegex(overlay.OverlayError, "missing from trustcache"):
                overlay.build_overlay(manifest, base_dir=root, pagesize=4096, trustcache_blob=stale_tc)

            # Build validly, then verify with a trustcache missing the slice.
            built = overlay.build_overlay(manifest, base_dir=root, pagesize=4096)
            archive_path = root / "project.tar"
            manifest_path = root / "manifest.json"
            bad_tc_path = root / "bad.trustcache"
            archive_path.write_bytes(built.archive_bytes)
            manifest_path.write_bytes(built.manifest_bytes)
            bad_tc_path.write_bytes(stale_tc)
            with self.assertRaisesRegex(overlay.OverlayError, "trustcache_sha256 mismatch"):
                overlay.verify_overlay_archive(archive_path, manifest_path, trustcache_path=bad_tc_path)

            # Even if manifest trustcache_sha256 is re-signed to point at stale_tc, coverage gate rejects.
            tampered = dict(built.manifest)
            tampered["trustcache_sha256"] = hashlib.sha256(stale_tc).hexdigest()
            body = {k: v for k, v in tampered.items() if k != "manifest_sha256"}
            tampered["manifest_sha256"] = hashlib.sha256(overlay._canonical_json(body)).hexdigest()
            manifest_path.write_bytes(overlay._canonical_json(tampered))
            with self.assertRaisesRegex(overlay.OverlayError, "missing from trustcache"):
                overlay.verify_overlay_archive(archive_path, manifest_path, trustcache_path=bad_tc_path)

    def test_missing_publish_marker_and_symlink_marker_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            missing_manifest = write_synthetic_bundle(root, include_marker=False)
            with self.assertRaisesRegex(overlay.OverlayError, "missing required marker"):
                overlay.build_overlay(missing_manifest, base_dir=root, pagesize=4096)

            symlink_manifest = write_synthetic_bundle(root, include_marker=True, marker_as_symlink=True)
            with self.assertRaisesRegex(overlay.OverlayError, "missing required marker regular file"):
                overlay.build_overlay(symlink_manifest, base_dir=root, pagesize=4096)

    def test_pagesize_mismatch_and_invalid_pagesize_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bin_4k = make_thin_macho64(pagesize=4096, body_bytes=b"P4K" * 30)
            manifest_16k = write_synthetic_bundle(root, pagesize=16384, binary_bytes=bin_4k)
            with self.assertRaisesRegex(overlay.OverlayError, "page size mismatch"):
                overlay.build_overlay(manifest_16k, base_dir=root, pagesize=16384)

            bin_16k = make_thin_macho64(pagesize=16384, body_bytes=b"P16K" * 30)
            manifest_4k = write_synthetic_bundle(root, pagesize=4096, binary_bytes=bin_16k)
            with self.assertRaisesRegex(overlay.OverlayError, "page size mismatch"):
                overlay.build_overlay(manifest_4k, base_dir=root, pagesize=4096)

            # Matching 16 KiB signing passes cleanly.
            manifest_16k_ok = write_synthetic_bundle(root, pagesize=16384, binary_bytes=bin_16k)
            ok = overlay.build_overlay(manifest_16k_ok, base_dir=root, pagesize=16384)
            self.assertEqual(ok.manifest["pagesize"], 16384)
            self.assertEqual(ok.manifest["page_shift"], 14)

            # CLI vs manifest pagesize disagreement fails closed.
            with self.assertRaisesRegex(overlay.OverlayError, "pagesize mismatch"):
                overlay.build_overlay(manifest_16k_ok, base_dir=root, pagesize=4096)

            # Invalid page size rejected.
            with self.assertRaisesRegex(overlay.OverlayError, "unsupported pagesize"):
                overlay.validate_pagesize(8192)

    def test_path_traversal_and_invalid_paths_rejected(self):
        bad_paths = (
            "../evil",
            "Library/../GPUBundles/x",
            "Library/GPUBundles/../../etc/passwd",
            "/Library/GPUBundles/x",
            "Library/GPUBundles/",
            "Library//GPUBundles/x",
            "Library/./GPUBundles/x",
            "Library\\GPUBundles\\x",
            "Library/GPUBundles/x\n",
        )
        for bad in bad_paths:
            with self.subTest(bad=bad):
                with self.assertRaises(overlay.OverlayError):
                    overlay.normalize_rel_path(bad)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = write_synthetic_bundle(root, mounts=["Library/GPUBundles", "Library/../opt/muyu"])
            with self.assertRaises(overlay.OverlayError):
                overlay.build_overlay(manifest, base_dir=root, pagesize=4096)

            manifest_sym = write_synthetic_bundle(
                root,
                extra_entries=[
                    {"path": "Library/GPUBundles/escape", "symlink": "../../../etc/passwd", "mode": "0755"}
                ],
            )
            with self.assertRaisesRegex(overlay.OverlayError, "escapes volume root"):
                overlay.build_overlay(manifest_sym, base_dir=root, pagesize=4096)

    def test_duplicate_targets_and_prefix_collision_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest_dup = write_synthetic_bundle(
                root,
                extra_entries=[
                    {
                        "path": "Library/GPUBundles/NativeAdrenoMetalV2.publish",
                        "source": "bin/NativeAdrenoMetalV2.publish",
                        "mode": "0644",
                    }
                ],
            )
            with self.assertRaisesRegex(overlay.OverlayError, "duplicate overlay target"):
                overlay.build_overlay(manifest_dup, base_dir=root, pagesize=4096)

            manifest_col = write_synthetic_bundle(
                root,
                extra_entries=[
                    {
                        "path": "Library/GPUBundles/NativeAdrenoMetalV2.bundle",
                        "source": "bin/Info.plist",
                        "mode": "0644",
                    }
                ],
            )
            with self.assertRaisesRegex(overlay.OverlayError, "collides with directory prefix"):
                overlay.build_overlay(manifest_col, base_dir=root, pagesize=4096)

    def test_shared_dir_nested_mount_and_outside_mount_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            m_shared = write_synthetic_bundle(root, mounts=["Library/GPUBundles", "usr/local/bin"])
            with self.assertRaisesRegex(overlay.OverlayError, "shared directory"):
                overlay.build_overlay(m_shared, base_dir=root, pagesize=4096)

            m_nested = write_synthetic_bundle(
                root, mounts=["Library/GPUBundles", "Library/GPUBundles/NativeAdrenoMetalV2.bundle"]
            )
            with self.assertRaisesRegex(overlay.OverlayError, "contains another"):
                overlay.build_overlay(m_nested, base_dir=root, pagesize=4096)

            m_outside = write_synthetic_bundle(
                root,
                extra_entries=[{"path": "opt/muyu/tool", "source": "bin/Info.plist", "mode": "0755"}],
            )
            with self.assertRaisesRegex(overlay.OverlayError, "outside declared project mounts"):
                overlay.build_overlay(m_outside, base_dir=root, pagesize=4096)

    def test_unsigned_and_malformed_macho_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            unsigned = make_thin_macho64(signed=False, body_bytes=b"UNSIGNED" * 8)
            manifest = write_synthetic_bundle(root, binary_bytes=unsigned)
            with self.assertRaisesRegex(overlay.OverlayError, "unsigned signable Mach-O"):
                overlay.build_overlay(manifest, base_dir=root, pagesize=4096)

            bad_sb = make_thin_macho64(superblob_override=b"\xde\xad\xbe\xef" + b"\x00" * 32)
            with self.assertRaisesRegex(overlay.OverlayError, "SuperBlob magic"):
                overlay.parse_macho_bytes(bad_sb, path="x", expected_pagesize=4096)

            bad_slots_oob = make_thin_macho64(cd_kwargs={"override_n_code": 9})
            with self.assertRaisesRegex(overlay.OverlayError, "hash slots out of bounds"):
                overlay.parse_macho_bytes(bad_slots_oob, path="x", expected_pagesize=4096)

            bad_slots_mismatch = make_thin_macho64(cd_kwargs={"override_n_code": 0})
            with self.assertRaisesRegex(overlay.OverlayError, "nCodeSlots"):
                overlay.parse_macho_bytes(bad_slots_mismatch, path="x", expected_pagesize=4096)

            bad_hash_sz = make_thin_macho64(cd_kwargs={"override_hash_size": 16})
            with self.assertRaisesRegex(overlay.OverlayError, "hashSize"):
                overlay.parse_macho_bytes(bad_hash_sz, path="x", expected_pagesize=4096)

            bad_limit = make_thin_macho64(cd_kwargs={"override_code_limit": 999999})
            with self.assertRaisesRegex(overlay.OverlayError, "codeLimit"):
                overlay.parse_macho_bytes(bad_limit, path="x", expected_pagesize=4096)

            bad_fat = struct.pack(">2I5I", overlay.FAT_MAGIC, 1, overlay.CPU_TYPE_ARM64, 0, 28, 99999, 0)
            with self.assertRaisesRegex(overlay.OverlayError, "out of bounds"):
                overlay.parse_macho_bytes(bad_fat, path="fat", expected_pagesize=4096)

    def test_deterministic_archive_and_manifest_digests(self):
        with tempfile.TemporaryDirectory() as tmp1, tempfile.TemporaryDirectory() as tmp2:
            r1, r2 = Path(tmp1), Path(tmp2)
            binary = make_thin_macho64(pagesize=4096, body_bytes=b"DETERMINISM" * 20)
            m1 = write_synthetic_bundle(r1, binary_bytes=binary)
            m2 = write_synthetic_bundle(r2, binary_bytes=binary)
            # Perturb mtimes and entry ordering.
            os.utime(r1 / "bin/NativeAdrenoMetalV2", (1_600_000_000, 1_600_000_000))
            os.utime(r2 / "bin/NativeAdrenoMetalV2", (1_750_000_000, 1_750_000_000))
            m2["entries"] = list(reversed(m2["entries"]))

            res1 = overlay.build_overlay(m1, base_dir=r1, pagesize=4096)
            res2 = overlay.build_overlay(m2, base_dir=r2, pagesize=4096)
            self.assertEqual(res1.archive_sha256, res2.archive_sha256)
            self.assertEqual(res1.manifest_sha256, res2.manifest_sha256)
            self.assertEqual(res1.trustcache_sha256, res2.trustcache_sha256)
            self.assertEqual(res1.archive_bytes, res2.archive_bytes)
            self.assertEqual(res1.manifest_bytes, res2.manifest_bytes)
            self.assertEqual(res1.trustcache_bytes, res2.trustcache_bytes)

    def test_verify_detects_extra_archive_entry_and_tampered_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = write_synthetic_bundle(root, pagesize=4096)
            res = overlay.build_overlay(manifest, base_dir=root, pagesize=4096)
            archive_path = root / "project.tar"
            manifest_path = root / "manifest.json"
            manifest_path.write_bytes(res.manifest_bytes)

            # Append an unlisted file and rewrite manifest archive_sha256 to isolate unlisted check.
            buf = io.BytesIO()
            with tarfile.open(fileobj=io.BytesIO(res.archive_bytes), mode="r:") as src, tarfile.open(
                fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT
            ) as dst:
                for member in src.getmembers():
                    f = src.extractfile(member)
                    dst.addfile(member, f if f is not None else None)
                extra = tarfile.TarInfo("Library/GPUBundles/sneaky.txt")
                extra.mode = 0o644
                extra.size = 4
                dst.addfile(extra, io.BytesIO(b"oops"))
            tampered_tar = buf.getvalue()
            archive_path.write_bytes(tampered_tar)

            tampered_manifest = dict(res.manifest)
            tampered_manifest["archive_sha256"] = hashlib.sha256(tampered_tar).hexdigest()
            body = {k: v for k, v in tampered_manifest.items() if k != "manifest_sha256"}
            tampered_manifest["manifest_sha256"] = hashlib.sha256(overlay._canonical_json(body)).hexdigest()
            manifest_path.write_bytes(overlay._canonical_json(tampered_manifest))

            with self.assertRaisesRegex(overlay.OverlayError, "unlisted member"):
                overlay.verify_overlay_archive(archive_path, manifest_path)

            # Tampered manifest digest without updating manifest_sha256 fails closed.
            bad_m = dict(res.manifest)
            bad_m["build_id"] = "tampered"
            manifest_path.write_bytes(overlay._canonical_json(bad_m))
            archive_path.write_bytes(res.archive_bytes)
            with self.assertRaisesRegex(overlay.OverlayError, "manifest_sha256 mismatch"):
                overlay.verify_overlay_archive(archive_path, manifest_path)

    def test_signer_hook_and_cli_dry_run_and_apfs_stub(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            unsigned = make_thin_macho64(signed=False, body_bytes=b"SIGNME" * 16)
            signed_16k = make_thin_macho64(pagesize=16384, body_bytes=b"SIGNED16K" * 16)
            manifest = write_synthetic_bundle(root, pagesize=16384, binary_bytes=unsigned)
            calls = []

            def fake_signer(target_path: str, data: bytes, pagesize: int) -> bytes:
                calls.append((target_path, len(data), pagesize))
                return signed_16k

            res = overlay.build_overlay(manifest, base_dir=root, pagesize=16384, signer=fake_signer)
            self.assertEqual(len(calls), 1)
            self.assertEqual(calls[0][2], 16384)
            self.assertEqual(res.slices[0].page_size, 16384)

            # CLI dry-run with signed binary writes nothing and emits valid JSON summary.
            (root / "bin/NativeAdrenoMetalV2").write_bytes(signed_16k)
            manifest_path = root / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/project_overlay.py"),
                    "--manifest",
                    str(manifest_path),
                    "--pagesize",
                    "16384",
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            summary = json.loads(proc.stdout)
            self.assertEqual(summary["status"], "DRY-RUN")
            self.assertEqual(summary["pagesize"], 16384)
            self.assertEqual(summary["archive_sha256"], res.archive_sha256)

            # Requesting --backend apfs fails closed with clear prerequisite message.
            apfs_proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(REPO_ROOT / "tools/project_overlay.py"),
                    "--manifest",
                    str(manifest_path),
                    "--pagesize",
                    "16384",
                    "--backend",
                    "apfs",
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(apfs_proc.returncode, 1)
            self.assertIn("stage_project", apfs_proc.stderr)

            # Probe tools returns all expected keys without mutating state.
            probe = subprocess.run(
                [sys.executable, "-B", str(REPO_ROOT / "tools/project_overlay.py"), "--probe-tools"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(probe.returncode, 0, probe.stderr)
            tools_map = json.loads(probe.stdout)
            self.assertIn("hdiutil", tools_map)
            self.assertIn("codesign", tools_map)


def make_dbrdisk1(logical_bytes: int, extents: list[tuple[int, bytes]]) -> bytes:
    """Build a valid DBRDISK1 packed image without writing a huge sparse raw file."""
    header = struct.pack("<8sIIQQ", b"DBRDISK1", 1, packed_ramdisk.PAGE, logical_bytes, len(extents))
    table = b"".join(struct.pack("<QQ", off, len(data)) for off, data in extents)
    payload = b"".join(data for _, data in extents)
    blob = header + table + payload
    packed_ramdisk.regions(blob)
    return blob


def make_synthetic_apfs_container(
    path: Path,
    *,
    vol_uuid: str = overlay.PROJECT_VOLUME_UUID,
    total_pages: int = 8,
    include_apsb: bool = True,
    nxsb_magic: bytes = b"NXSB",
) -> None:
    """Write a minimal page-aligned synthetic APFS container with valid Fletcher-64 blocks."""
    page = packed_ramdisk.PAGE
    buf = bytearray(total_pages * page)
    # Block 0: container superblock (NXSB) with valid Fletcher-64 header checksum.
    nxsb = bytearray(page)
    nxsb[32:36] = nxsb_magic
    nxsb[:8] = apfs_macos.fletcher64(nxsb)
    buf[0:page] = nxsb
    if include_apsb:
        # Block 1: volume superblock (APSB) stamped at offset 0xF0 with volume UUID.
        apsb = bytearray(page)
        apsb[32:36] = b"APSB"
        apsb[0xF0:0x100] = uuid.UUID(vol_uuid).bytes
        apsb[:8] = apfs_macos.fletcher64(apsb)
        buf[page : 2 * page] = apsb
    path.write_bytes(buf)


def populate_overlay_dir(
    root: Path,
    *,
    pagesize: int = 4096,
    write_mounts: bool = True,
    mounts: tuple[str, ...] = ("Library/GPUBundles",),
) -> tuple[Path, bytes]:
    """Create a synthetic overlay directory containing signed ARM64 Mach-O, GPU shader, plist, and symlink."""
    overlay_dir = root / "overlay"
    bundle_dir = overlay_dir / "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents"
    macos_dir = bundle_dir / "MacOS"
    macos_dir.mkdir(parents=True)
    binary = make_thin_macho64(pagesize=pagesize, body_bytes=b"DBRDISK" + b"\x42" * 128, ident="org.example.dbdisk")
    bin_path = macos_dir / "NativeAdrenoMetalV2"
    bin_path.write_bytes(binary)
    os.chmod(bin_path, 0o755)
    plist_path = bundle_dir / "Info.plist"
    plist_path.write_bytes(b"<plist></plist>\n")
    os.chmod(plist_path, 0o644)
    shader = make_thin_macho64(
        cpu=overlay.CPU_TYPE_APPLE_GPU,
        subtype=0,
        filetype=overlay.MH_GPU_EXECUTE,
        signed=False,
        body_bytes=b"GPU" * 16,
    )
    shader_path = overlay_dir / "Library/GPUBundles/shader.air"
    shader_path.write_bytes(shader)
    os.chmod(shader_path, 0o644)
    marker = overlay_dir / "Library/GPUBundles/NativeAdrenoMetalV2.publish"
    marker.write_bytes(b"")
    os.chmod(marker, 0o644)
    os.symlink("NativeAdrenoMetalV2.bundle", overlay_dir / "Library/GPUBundles/current")
    if write_mounts:
        (overlay_dir / overlay.PROJECT_MOUNTS_FILE).write_bytes(overlay.render_project_mounts(mounts))
    return overlay_dir, binary


class ProjectOverlayDbdiskTests(unittest.TestCase):
    def test_project_uuid_and_mounts_constants_match_kernel_and_build_volumes(self):
        patch_text = (
            REPO_ROOT
            / "kernel/patches/xnu-12377.121.6/local/exec-mount-the-boot-bundle-s-project-image-over-its-own-dire.patch"
        ).read_text(encoding="utf-8")
        uuid_match = re.search(r'#define NATIVE_PROJECT_VOLUME_UUID "([^"]+)"', patch_text)
        list_match = re.search(r"#define NATIVE_PROJECT_LIST_BYTES (\d+)", patch_text)
        self.assertIsNotNone(uuid_match)
        self.assertIsNotNone(list_match)
        self.assertEqual(overlay.PROJECT_VOLUME_UUID, "5E1D2B7C-93A4-4F06-8C2E-6B0F4D9A71C3")
        self.assertEqual(overlay.PROJECT_VOLUME_UUID, uuid_match.group(1))
        self.assertEqual(overlay.PROJECT_VOLUME_UUID, build_volumes.UUID["Project"])
        self.assertEqual(overlay.PROJECT_MOUNTS_FILE, ".project-mounts")
        self.assertEqual(overlay.PROJECT_MOUNTS_FILE, build_volumes.MOUNTS)
        self.assertEqual(overlay.KERNEL_PROJECT_LIST_BYTES, int(list_match.group(1)))
        self.assertEqual(overlay.MAX_RAMDISK_FIELD_BYTES, packed_ramdisk.MAX_INPUT)

    def test_render_and_validate_project_mounts_contract(self):
        rendered = overlay.render_project_mounts(["opt/muyu", "Library/GPUBundles"])
        self.assertEqual(rendered, b"Library/GPUBundles\nopt/muyu\n")
        self.assertEqual(
            overlay.validate_project_mounts_bytes(rendered),
            ("Library/GPUBundles", "opt/muyu"),
        )
        # Single 1-byte and 200-byte lines are accepted.
        one_char = overlay.render_project_mounts(["a"])
        self.assertEqual(overlay.validate_project_mounts_bytes(one_char), ("a",))
        max_line = "d" * 200
        self.assertEqual(overlay.validate_project_mounts_bytes(overlay.render_project_mounts([max_line])), (max_line,))
        # 201-byte line rejected.
        with self.assertRaisesRegex(overlay.OverlayError, "200 bytes"):
            overlay.render_project_mounts(["d" * 201])
        with self.assertRaisesRegex(overlay.OverlayError, "200 bytes"):
            overlay.validate_project_mounts_bytes(("d" * 201 + "\n").encode("ascii"))

        # Total size boundary: exactly 4000 bytes passes; 4001 rejected; 4094 passes with explicit cap; 4095/4096 rejected.
        entries_4000 = [f"m{i:03d}/" + ("x" * 194) for i in range(20)]  # 20 * (199 + 1) = 4000 bytes
        blob_4000 = overlay.render_project_mounts(entries_4000)
        self.assertEqual(len(blob_4000), 4000)
        self.assertEqual(len(overlay.validate_project_mounts_bytes(blob_4000)), 20)
        with self.assertRaisesRegex(overlay.OverlayError, "4000-byte limit"):
            overlay.render_project_mounts([*entries_4000, "z"])
        with self.assertRaisesRegex(overlay.OverlayError, "4000-byte limit"):
            overlay.validate_project_mounts_bytes(blob_4000 + b"z\n")

        entries_4094 = [*entries_4000, "k/" + ("y" * 91)]  # 4000 + 94 = 4094 bytes
        blob_4094 = overlay.render_project_mounts(entries_4094, max_bytes=4094)
        self.assertEqual(len(blob_4094), 4094)
        self.assertEqual(len(overlay.validate_project_mounts_bytes(blob_4094, max_bytes=4094)), 21)
        with self.assertRaisesRegex(overlay.OverlayError, "4094-byte limit"):
            overlay.validate_project_mounts_bytes(blob_4094 + b"a\n", max_bytes=4094)
        with self.assertRaisesRegex(overlay.OverlayError, "kernel readable"):
            overlay.validate_project_mounts_bytes(blob_4094, max_bytes=4096)

        bad_payloads = [
            ("empty", b""),
            ("single-newline", b"\n"),
            ("leading-blank", b"\nLibrary/GPUBundles\n"),
            ("interior-blank", b"Library/GPUBundles\n\nopt/muyu\n"),
            ("trailing-blank", b"Library/GPUBundles\n\n"),
            ("missing-lf", b"Library/GPUBundles"),
            ("crlf", b"Library/GPUBundles\r\n"),
            ("nul", b"Library/GPUBundles\x00\n"),
            ("tab", b"Library/\tGPUBundles\n"),
            ("backslash", b"Library\\GPUBundles\n"),
            ("leading-space", b" Library/GPUBundles\n"),
            ("trailing-space", b"Library/GPUBundles \n"),
            ("leading-slash", b"/Library/GPUBundles\n"),
            ("trailing-slash", b"Library/GPUBundles/\n"),
            ("double-slash", b"Library//GPUBundles\n"),
            ("dotdot-segment", b"Library/../GPUBundles\n"),
            ("dotdot-substring", b"Library/gpu..bundles\n"),
            ("dot-segment", b"Library/./GPUBundles\n"),
            ("duplicate", b"Library/GPUBundles\nLibrary/GPUBundles\n"),
            ("nested", b"Library/GPUBundles\nLibrary/GPUBundles/sub\n"),
            ("shared-dir", b"usr/local/bin\n"),
            ("invalid-utf8", b"Library/\xff\xfe\n"),
        ]
        for label, payload in bad_payloads:
            with self.subTest(case=label):
                with self.assertRaises(overlay.OverlayError):
                    overlay.validate_project_mounts_bytes(payload)

        # On-disk validate_project_mounts_file rejects symlinks and accepts valid regular files.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            valid_file = root / overlay.PROJECT_MOUNTS_FILE
            valid_file.write_bytes(rendered)
            self.assertEqual(
                overlay.validate_project_mounts_file(valid_file),
                ("Library/GPUBundles", "opt/muyu"),
            )
            link = root / "mounts-link"
            os.symlink(valid_file, link)
            with self.assertRaisesRegex(overlay.OverlayError, "must not be a symlink"):
                overlay.validate_project_mounts_file(link)

    def test_end_to_end_dir_to_dbdisk_trustcache_and_boot_build_kc_contract(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            overlay_dir, _binary = populate_overlay_dir(root, pagesize=4096, write_mounts=False)

            seed_logical = 3 * 1024**3
            seed_page = b"SEEDPAGE" + bytes(packed_ramdisk.PAGE - 8)
            seed_blob = make_dbrdisk1(seed_logical, [(0, seed_page)])
            seed_path = root / "seed.img"
            seed_path.write_bytes(seed_blob)
            seed_sha_before = hashlib.sha256(seed_blob).hexdigest()

            root_img = root / "root.img"
            root_img.write_bytes(b"SYNTHROOT" + b"\x00" * 4087)
            root_hash = "11" * 20
            data_hash = "22" * 20
            base_tc = make_v2_trustcache([(root_hash, 2), (data_hash, 2)])

            seen_requests: list[overlay.ApfsBuildRequest] = []

            def synthetic_apfs_builder(req: overlay.ApfsBuildRequest) -> None:
                seen_requests.append(req)
                self.assertEqual(req.volume_uuid, overlay.PROJECT_VOLUME_UUID)
                self.assertEqual(
                    overlay.validate_project_mounts_file(req.mounts_file),
                    ("Library/GPUBundles",),
                )
                with tarfile.open(req.overlay_tar, mode="r:") as tar:
                    names = tar.getnames()
                self.assertIn(overlay.PROJECT_MOUNTS_FILE, names)
                self.assertIn("Library/GPUBundles/NativeAdrenoMetalV2.publish", names)
                make_synthetic_apfs_container(req.output_disk, vol_uuid=req.volume_uuid, total_pages=8)

            result = overlay.pack_project_dbdisk(
                overlay_dir,
                mounts=["Library/GPUBundles"],
                required_markers=["Library/GPUBundles/NativeAdrenoMetalV2.publish"],
                pagesize=4096,
                build_id="synth-dbdisk-01",
                base_trustcache_blob=base_tc,
                data_seed_path=seed_path,
                size_mib=1,
                apfs_builder=synthetic_apfs_builder,
            )

            self.assertEqual(len(seen_requests), 1)
            self.assertIsNotNone(result.dbdisk_bytes)
            assert result.dbdisk_bytes is not None
            self.assertEqual(result.budget["status"], "OK")
            self.assertEqual(result.budget["runtime_status"], overlay.SYNTHETIC_DBRDISK_RUNTIME_STATUS)
            self.assertEqual(result.budget["volume_uuid"], overlay.PROJECT_VOLUME_UUID)
            self.assertEqual(result.budget["mounts_file"], overlay.PROJECT_MOUNTS_FILE)
            self.assertTrue(result.budget["data_seed_unchanged"])
            self.assertEqual(result.budget["data_seed_sha256"], seed_sha_before)
            self.assertEqual(
                result.budget["combined_ramdisk_bytes"],
                len(seed_blob) + len(result.dbdisk_bytes),
            )
            self.assertEqual(hashlib.sha256(seed_path.read_bytes()).hexdigest(), seed_sha_before)
            # Source overlay_dir was not mutated because write_mounts_to_source defaulted to False.
            self.assertFalse((overlay_dir / overlay.PROJECT_MOUNTS_FILE).exists())

            # Real packed_ramdisk.split() yields exactly one DBRDISK1 image.
            self.assertEqual(len(packed_ramdisk.split(result.dbdisk_bytes)), 1)

            # Verify trustcache covers all signable slices and includes base entries via trust_gate.make_trust().
            tc_hashes = trust_gate.trusted(result.trustcache_bytes)
            self.assertIn((root_hash, 2), tc_hashes)
            self.assertIn((data_hash, 2), tc_hashes)
            signed_proj = [s for s in result.slices if s.excluded_reason is None]
            self.assertEqual(len(signed_proj), 1)
            self.assertIn((signed_proj[0].cdhash, signed_proj[0].hash_type), tc_hashes)

            # Feed outputs directly into tools/boot-build-kc.py contract helpers and full main() roundtrip.
            proj_path = root / "project.dbrdisk"
            proj_tc_path = root / "project.trustcache"
            proj_path.write_bytes(result.dbdisk_bytes)
            proj_tc_path.write_bytes(result.trustcache_bytes)

            kc_mod = runpy.run_path(str(REPO_ROOT / "tools/boot/boot-build-kc.py"))
            self.assertEqual(kc_mod["classify_project_image"](result.dbdisk_bytes), "dbrdisk1")
            s_out, p_out = kc_mod["load_project_image_pair"](seed_path, proj_path)
            self.assertEqual(s_out, seed_blob)
            self.assertEqual(p_out, result.dbdisk_bytes)

            inventory = {
                **trust_gate.root_binding(root_img),
                "seed_sha256": seed_sha_before,
                "project_sha256": result.dbdisk_sha256,
                "records": [
                    {"path": "/image/OS/sbin/launchd", "cpu": 0x100000C, "subtype": 0, "filetype": 2, "hash_type": 2, "cdhash": root_hash},
                    {"path": "/image/Data/bin/helper", "cpu": 0x100000C, "subtype": 0, "filetype": 2, "hash_type": 2, "cdhash": data_hash},
                    *result.project_inventory_records,
                ],
            }
            inv_path = root / "inventory.json"
            inv_path.write_text(json.dumps(inventory, indent=2), encoding="utf-8")

            # Construct synthetic boot bundle payload matching boot-build-kc.py format.
            kc_bytes = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, 0, 0, 0, 0) + b"\x00" * 32
            adt_bytes = b"ADT" * 16
            bundle_path = root / "BOOT.BIN"
            fields = [kc_bytes, adt_bytes, seed_blob + result.dbdisk_bytes, result.trustcache_bytes]
            bundle_path.write_bytes(
                struct.pack("<4I1024s", *map(len, fields), b"-v project-image=1") + b"".join(fields)
            )
            self.assertTrue(
                kc_mod["verify_boot_payload_trust"](
                    inv_path,
                    root_img,
                    seed_path,
                    bundle_path,
                    project_image=proj_path,
                    project_trustcache=proj_tc_path,
                )
            )
            self.assertTrue(trust_gate.gate(inventory, root_img, seed_path, [bundle_path], proj_path))

            # Full tools/boot-build-kc.py main() roundtrip with stubbed shim/write_v2.
            kc_file = root / "kc.bin"
            fd_file = root / "muyu.fd"
            dtb_file = root / "muyu.dtb"
            mem_file = root / "muyu-memory.json"
            out_img = root / "boot-esp.img"
            out_bin = root / "out-BOOT.BIN"
            kc_file.write_bytes(kc_bytes)
            fd_file.write_bytes(b"FD" * 2048)
            dtb_file.write_bytes(b"DTB" * 256)
            mem_file.write_text(
                json.dumps(
                    {
                        "banks": [[0x80000000, 0x100000000], [0x100000000, 0x180000000]],
                        "granted": [[0x80000000, 0xFF000000], [0x100000000, 0x180000000]],
                        "reserved": [],
                    }
                ),
                encoding="utf-8",
            )

            orig_run_path = runpy.run_path
            fake_diag = {
                "shim": lambda work, fd_size, config, args, *, main=None, appended_bytes=0: bytearray(b"SHIM" + b"\x00" * 60),
                "write_v2": lambda path, prefix, payload, dtb: Path(path).write_bytes(b"ANDROID!" + prefix + payload + dtb),
            }

            def patched_run_path(path_name, *args, **kwargs):
                if Path(path_name).name == "boot-build-diagnostics.py":
                    return fake_diag
                return orig_run_path(path_name, *args, **kwargs)

            argv = [
                "boot-build-kc.py",
                "--kc", str(kc_file),
                "--fd", str(fd_file),
                "--dtb", str(dtb_file),
                "--adt-tools", str(REPO_ROOT / "tools/k27/adt"),
                "--memory-map", str(mem_file),
                "--data-seed", str(seed_path),
                "--trust-cache", str(proj_tc_path),
                "--project-image", str(proj_path),
                "--project-trustcache", str(proj_tc_path),
                "--root-image", str(root_img),
                "--trust-inventory", str(inv_path),
                "--esp-bundle", str(out_bin),
                "--output", str(out_img),
            ]
            with (
                mock.patch.object(runpy, "run_path", side_effect=patched_run_path),
                mock.patch.object(sys, "argv", argv),
            ):
                kc_mod["main"]()
            out_parts = trust_gate.payload(out_bin)
            self.assertEqual(out_parts[2], seed_blob + result.dbdisk_bytes)
            self.assertEqual(hashlib.sha256(seed_path.read_bytes()).hexdigest(), seed_sha_before)

    def test_dbdisk_rejects_oversize_256mib_tampered_seed_and_bad_apfs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            overlay_dir, _ = populate_overlay_dir(root, pagesize=4096, write_mounts=True)
            seed_blob = make_dbrdisk1(3 * 1024**3, [(0, b"SEED" + bytes(packed_ramdisk.PAGE - 4))])
            seed_path = root / "seed.img"
            seed_path.write_bytes(seed_blob)
            seed_sha = hashlib.sha256(seed_blob).hexdigest()

            def ok_builder(req: overlay.ApfsBuildRequest) -> None:
                make_synthetic_apfs_container(req.output_disk, vol_uuid=req.volume_uuid, total_pages=4)

            ok_res = overlay.pack_project_dbdisk(
                overlay_dir,
                pagesize=4096,
                data_seed_path=seed_path,
                size_mib=1,
                apfs_builder=ok_builder,
            )
            assert ok_res.dbdisk_bytes is not None
            combined = len(seed_blob) + len(ok_res.dbdisk_bytes)

            # Exact 256 MiB boundary: combined - 1 fails closed; combined passes.
            with (
                mock.patch.object(overlay, "MAX_RAMDISK_FIELD_BYTES", combined - 1),
                mock.patch.object(packed_ramdisk, "MAX_INPUT", combined - 1),
            ):
                with self.assertRaisesRegex(overlay.OverlayError, "exceeds 256 MiB"):
                    overlay.pack_project_dbdisk(
                        overlay_dir,
                        pagesize=4096,
                        data_seed_path=seed_path,
                        size_mib=1,
                        apfs_builder=ok_builder,
                    )
            with (
                mock.patch.object(overlay, "MAX_RAMDISK_FIELD_BYTES", combined),
                mock.patch.object(packed_ramdisk, "MAX_INPUT", combined),
            ):
                exact_res = overlay.pack_project_dbdisk(
                    overlay_dir,
                    pagesize=4096,
                    data_seed_path=seed_path,
                    size_mib=1,
                    apfs_builder=ok_builder,
                )
                self.assertEqual(exact_res.budget["remaining_ramdisk_bytes"], 0)
            self.assertEqual(hashlib.sha256(seed_path.read_bytes()).hexdigest(), seed_sha)
            # Standalone trustcache (base_trustcache_blob=None) is valid under trust_gate.trusted().
            self.assertIn(
                (ok_res.slices[0].cdhash, ok_res.slices[0].hash_type),
                trust_gate.trusted(ok_res.trustcache_bytes),
            )

            # Seed mutated during callback fails closed.
            def seed_mutating_builder(req: overlay.ApfsBuildRequest) -> None:
                make_synthetic_apfs_container(req.output_disk, vol_uuid=req.volume_uuid, total_pages=4)
                tampered = bytearray(seed_path.read_bytes())
                tampered[-1] ^= 0xFF
                seed_path.write_bytes(tampered)

            with self.assertRaisesRegex(overlay.OverlayError, "SHA-256 changed"):
                overlay.pack_project_dbdisk(
                    overlay_dir,
                    pagesize=4096,
                    data_seed_path=seed_path,
                    size_mib=1,
                    apfs_builder=seed_mutating_builder,
                )
            seed_path.write_bytes(seed_blob)

            # Wrong APSB UUID rejected fail-closed.
            def wrong_uuid_builder(req: overlay.ApfsBuildRequest) -> None:
                make_synthetic_apfs_container(
                    req.output_disk, vol_uuid="00000000-0000-4000-8000-000000000000", total_pages=4
                )

            with self.assertRaisesRegex(overlay.OverlayError, "APSB volume UUID"):
                overlay.pack_project_dbdisk(
                    overlay_dir, pagesize=4096, size_mib=1, apfs_builder=wrong_uuid_builder
                )

            # Non-APFS garbage rejected fail-closed.
            def non_apfs_builder(req: overlay.ApfsBuildRequest) -> None:
                req.output_disk.write_bytes(b"NOTAPFS!" * 1024)

            with self.assertRaisesRegex(overlay.OverlayError, "NXSB"):
                overlay.pack_project_dbdisk(
                    overlay_dir, pagesize=4096, size_mib=1, apfs_builder=non_apfs_builder
                )

            # Non-DBRDISK1 data seed rejected fail-closed.
            bad_seed = root / "bad-seed.img"
            bad_seed.write_bytes(b"RAW" + bytes(4093))
            with self.assertRaisesRegex(overlay.OverlayError, "invalid DBRDISK1 Data seed"):
                overlay.pack_project_dbdisk(
                    overlay_dir, pagesize=4096, data_seed_path=bad_seed, dry_run=True
                )

    def test_missing_apfs_tools_dry_run_passes_and_real_pack_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            overlay_dir, _ = populate_overlay_dir(root, pagesize=4096, write_mounts=True)
            out_dbdisk = root / "out/project.dbrdisk"
            out_tc = root / "out/project.trustcache"
            out_budget = root / "out/budget.json"
            missing_probe = {
                "platform": "linux",
                "backend": "build_volumes",
                "available": False,
                "missing_tools": ["qemu-system-x86_64", "/dev/kvm"],
                "requires_sudo": False,
            }

            with mock.patch.object(overlay, "detect_dbdisk_backend", return_value=missing_probe):
                # Dry-run succeeds offline and reports missing tools without creating outputs.
                stdout = io.StringIO()
                with mock.patch.object(sys, "stdout", stdout):
                    rc = overlay.main([
                        "--source-dir", str(overlay_dir),
                        "--backend", "dbrdisk",
                        "--pagesize", "4096",
                        "--dry-run",
                    ])
                self.assertEqual(rc, 0)
                summary = json.loads(stdout.getvalue())
                self.assertEqual(summary["status"], "DRY-RUN")
                self.assertEqual(summary["volume_uuid"], overlay.PROJECT_VOLUME_UUID)
                self.assertFalse(summary["host_apfs_available"])
                self.assertEqual(summary["host_missing_tools"], ["qemu-system-x86_64", "/dev/kvm"])
                self.assertIsNone(summary["dbdisk_bytes"])

                # Real pack without builder fails closed and writes no fake APFS/DBRDISK1 output.
                stderr = io.StringIO()
                with mock.patch.object(sys, "stderr", stderr):
                    rc = overlay.main([
                        "--source-dir", str(overlay_dir),
                        "--backend", "dbrdisk",
                        "--pagesize", "4096",
                        "--out-dbdisk", str(out_dbdisk),
                        "--out-trustcache", str(out_tc),
                        "--out-budget", str(out_budget),
                    ])
                self.assertEqual(rc, 1)
                self.assertIn("missing APFS build prerequisite", stderr.getvalue())
                self.assertIn("--dry-run", stderr.getvalue())
                self.assertFalse(out_dbdisk.exists())
                self.assertFalse(out_tc.exists())
                self.assertFalse(out_budget.exists())

                # Programmatic pack_project_dbdisk() dry-run passes while real pack fails closed.
                dry = overlay.pack_project_dbdisk(overlay_dir, pagesize=4096, dry_run=True)
                self.assertIsNone(dry.dbdisk_bytes)
                self.assertEqual(dry.budget["status"], "DRY-RUN")
                with self.assertRaisesRegex(overlay.OverlayError, "missing APFS build prerequisite"):
                    overlay.pack_project_dbdisk(overlay_dir, pagesize=4096)

            # --manifest + --backend dbrdisk --dry-run also validates contracts offline.
            manifest = write_synthetic_bundle(root / "m", pagesize=4096)
            mpath = root / "m/manifest.json"
            mpath.write_text(json.dumps(manifest), encoding="utf-8")
            with mock.patch.object(overlay, "detect_dbdisk_backend", return_value=missing_probe):
                stdout = io.StringIO()
                with mock.patch.object(sys, "stdout", stdout):
                    rc = overlay.main([
                        "--manifest", str(mpath),
                        "--backend", "dbrdisk",
                        "--pagesize", "4096",
                        "--dry-run",
                    ])
                self.assertEqual(rc, 0)
                self.assertEqual(json.loads(stdout.getvalue())["status"], "DRY-RUN")

            # CLI flag guards reject invalid combinations.
            for bad_args in (
                ["--source-dir", str(overlay_dir), "--backend", "tar", "--dry-run"],
                ["--source-dir", str(overlay_dir), "--backend", "dbrdisk", "--out-dbdisk", str(out_dbdisk), "--dry-run"],
                ["--manifest", str(mpath), "--backend", "tar", "--out-dbdisk", str(out_dbdisk)],
            ):
                with self.subTest(bad_args=bad_args), self.assertRaises(SystemExit) as ctx:
                    with mock.patch.object(sys, "stderr", io.StringIO()):
                        overlay.main(bad_args)
                self.assertEqual(ctx.exception.code, 2)

    def test_default_apfs_builder_dispatches_to_apfs_macos_and_build_volumes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            overlay_dir, _ = populate_overlay_dir(root, pagesize=4096, write_mounts=True)
            overlay_tar = root / "overlay.tar"
            overlay_tar.write_bytes(b"tar")
            output_disk = root / "project.img"
            req = overlay.ApfsBuildRequest(
                overlay_dir=overlay_dir,
                overlay_tar=overlay_tar,
                mounts_file=overlay_dir / overlay.PROJECT_MOUNTS_FILE,
                output_disk=output_disk,
                volume_label="Project",
                volume_uuid=overlay.PROJECT_VOLUME_UUID,
                size_mib=64,
                log_path=root / "Project.log",
                mounts=("Library/GPUBundles",),
                recipe={
                    "base": overlay_dir,
                    "project_mounts": ["Library/GPUBundles"],
                    "file": [
                        {
                            "volume": "Project",
                            "path": "Library/GPUBundles/NativeAdrenoMetalV2.publish",
                            "source": "Library/GPUBundles/NativeAdrenoMetalV2.publish",
                            "uid": 0,
                            "gid": 0,
                            "mode": 0o644,
                        }
                    ],
                },
            )
            calls = []
            darwin_probe = {
                "platform": "darwin",
                "backend": "apfs_macos",
                "available": True,
                "missing_tools": [],
                "requires_sudo": True,
            }
            fake_bv = mock.Mock()
            fake_bv.project_mounts.return_value = b"Library/GPUBundles\n"
            fake_mac = mock.Mock()
            fake_mac.format_volume.side_effect = lambda *a: calls.append(("format_volume", a))
            fake_mac.stage_project.side_effect = lambda *a: calls.append(("stage_project", a))
            with (
                mock.patch.object(overlay, "detect_dbdisk_backend", return_value=darwin_probe),
                mock.patch.object(sys, "platform", "darwin"),
                mock.patch.object(
                    overlay,
                    "_import_image_module",
                    side_effect=lambda name: fake_bv if name == "build_volumes" else fake_mac,
                ),
            ):
                overlay._default_apfs_builder(req)
            self.assertEqual(calls[0][0], "format_volume")
            self.assertEqual(calls[0][1], (output_disk, "Project", overlay.PROJECT_VOLUME_UUID))
            self.assertEqual(calls[1][0], "stage_project")
            self.assertEqual(calls[1][1], (output_disk, overlay_tar, overlay.PROJECT_MOUNTS_FILE, req.log_path))

            linux_calls = []
            linux_probe = {
                "platform": "linux",
                "backend": "build_volumes",
                "available": True,
                "missing_tools": [],
                "requires_sudo": False,
            }
            fake_tools = mock.Mock()
            fake_tools.mkapfs.return_value = Path("/fake/mkapfs")
            fake_vm = mock.Mock()
            fake_vm.Tools.return_value = fake_tools
            fake_vm.run.side_effect = lambda cmd: linux_calls.append(("run", cmd))
            fake_bv_linux = mock.Mock()
            fake_bv_linux.project_mounts.return_value = b"Library/GPUBundles\n"
            fake_bv_linux.project.side_effect = lambda tools, disk, tmpd, recipe: linux_calls.append(("project", disk, recipe))
            with (
                mock.patch.object(overlay, "detect_dbdisk_backend", return_value=linux_probe),
                mock.patch.object(sys, "platform", "linux"),
                mock.patch.object(
                    overlay,
                    "_import_image_module",
                    side_effect=lambda name: fake_bv_linux if name == "build_volumes" else fake_vm,
                ),
            ):
                overlay._default_apfs_builder(req, release="6.12.0")
            self.assertEqual(linux_calls[0][0], "run")
            self.assertEqual(
                linux_calls[0][1],
                [Path("/fake/mkapfs"), "-L", "Project", "-u", overlay.PROJECT_VOLUME_UUID, output_disk],
            )
            self.assertEqual(linux_calls[1][0], "project")
            self.assertEqual(linux_calls[1][1], output_disk)

    def test_daily_driver_overlay_manifest_16k_and_mounts(self):
        manifest = overlay.build_daily_driver_overlay_manifest(
            Path("/artifacts/daily-driver"),
            pagesize=16384,
            build_id="z40-16k-daily",
        )
        self.assertEqual(manifest["pagesize"], 16384)
        self.assertEqual(manifest["build_id"], "z40-16k-daily")
        self.assertEqual(
            manifest["components"],
            [
                "muyu-osk",
                "MuyuControl",
                "muyu-battery-limit",
                "PianoMicNS.driver",
                "airplay-config",
                "securetoken-disable",
                "muyu-rotate",
                "boot-switch",
                "nvram-persist",
                "state-watch",
                "piano-wifi-supplicant",
                "muyu-cdsp-npu",
                "PianoVideoService.bundle",
            ],
        )
        self.assertEqual(
            manifest["mounts"],
            [
                "Library/Application Support/Muyu",
                "Library/Audio/Plug-Ins/HAL",
                "System/Library/Video/Plug-Ins",
            ],
        )
        paths = {e["path"] for e in manifest["entries"]}
        self.assertIn("Library/Application Support/Muyu/libexec/muyu-osk", paths)
        self.assertIn("Library/Application Support/Muyu/libexec/muyu-rotate", paths)
        self.assertIn("Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist", paths)
        self.assertEqual(
            manifest["runtime_links"]["/usr/local/libexec/muyu-rotate"],
            "/Library/Application Support/Muyu/libexec/muyu-rotate",
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchAgents/org.muyu.rotate.plist"],
            "/Library/Application Support/Muyu/LaunchAgents/org.muyu.rotate.plist",
        )
        self.assertIn("Library/Application Support/Muyu/Applications/MuyuControl.app/Contents/MacOS/MuyuControl", paths)
        self.assertIn(
            "Library/Application Support/Muyu/Applications/MuyuControl.app/Contents/_CodeSignature/CodeResources",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/Applications/MuyuControl.app"],
            "/Library/Application Support/Muyu/Applications/MuyuControl.app",
        )
        self.assertIn("Library/Application Support/Muyu/bin/muyu-battery-limit", paths)
        self.assertIn("Library/Audio/Plug-Ins/HAL/PianoMicNS.driver/Contents/MacOS/PianoMicNS", paths)
        self.assertIn(
            "System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/Info.plist",
            paths,
        )
        self.assertIn(
            "System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/MacOS/PianoVideoService",
            paths,
        )
        self.assertIn(
            "System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/_CodeSignature/CodeResources",
            paths,
        )
        self.assertIn("Library/Application Support/Muyu/share/preferences/com.apple.airplay.plist", paths)
        self.assertIn("Library/Application Support/Muyu/share/preferences/com.apple.coremedia.plist", paths)
        self.assertIn(
            "Library/Application Support/Muyu/LaunchDaemons/org.unixnu.securetoken-disable.plist",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist"],
            "/Library/Application Support/Muyu/LaunchDaemons/org.unixnu.securetoken-disable.plist",
        )
        self.assertIn("Library/Application Support/Muyu/bin/boot-switch", paths)
        self.assertIn("Library/Application Support/Muyu/bin/boot-healthy.sh", paths)
        self.assertIn(
            "Library/Application Support/Muyu/LaunchDaemons/org.muyu.boot-healthy.plist",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/usr/local/bin/boot-switch"],
            "/Library/Application Support/Muyu/bin/boot-switch",
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.boot-healthy.plist"],
            "/Library/Application Support/Muyu/LaunchDaemons/org.muyu.boot-healthy.plist",
        )
        self.assertIn("Library/Application Support/Muyu/bin/muyu-nvram-persist.sh", paths)
        self.assertIn(
            "Library/Application Support/Muyu/LaunchDaemons/org.muyu.nvram-persist.plist",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.nvram-persist.plist"],
            "/Library/Application Support/Muyu/LaunchDaemons/org.muyu.nvram-persist.plist",
        )
        self.assertIn("Library/Application Support/Muyu/bin/muyu-state.sh", paths)
        self.assertIn(
            "Library/Application Support/Muyu/LaunchDaemons/org.muyu.state-watch.plist",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.state-watch.plist"],
            "/Library/Application Support/Muyu/LaunchDaemons/org.muyu.state-watch.plist",
        )
        self.assertIn("Library/Application Support/Muyu/libexec/piano-wifi-supplicant", paths)
        self.assertIn("Library/Application Support/Muyu/bin/muyu-npud", paths)
        self.assertIn("Library/Application Support/Muyu/lib/libcdsprpc.dylib", paths)
        self.assertIn("Library/Application Support/Muyu/bin/muyu-npu-probe", paths)
        self.assertIn("Library/Application Support/Muyu/LaunchDaemons/org.muyu.npud.plist", paths)
        self.assertIn(
            "Library/Application Support/Muyu/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/usr/local/libexec/piano-wifi-supplicant"],
            "/Library/Application Support/Muyu/libexec/piano-wifi-supplicant",
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist"],
            "/Library/Application Support/Muyu/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist",
        )
        self.assertNotIn("Library/Input Methods", manifest["mounts"])
        self.assertIn(
            "Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app/Contents/MacOS/MuyuTouchKeyboard",
            paths,
        )
        self.assertIn(
            "Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app/Contents/Info.plist",
            paths,
        )
        self.assertIn(
            "Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app/Contents/_CodeSignature/CodeResources",
            paths,
        )
        self.assertEqual(
            manifest["runtime_links"]["/Library/Input Methods/MuyuTouchKeyboard.app"],
            "/Library/Application Support/Muyu/Input Methods/MuyuTouchKeyboard.app",
        )
        for entry in manifest["entries"]:
            if entry["mode"] == "0755":
                if entry["path"].endswith(".sh"):
                    self.assertNotIn("codesign_pagesize", entry)
                else:
                    self.assertEqual(entry.get("codesign_pagesize"), 16384)
        with self.assertRaises(overlay.OverlayError):
            overlay.build_daily_driver_overlay_manifest(Path("/artifacts"), pagesize=8192)
        with tempfile.TemporaryDirectory() as tmp:
            out_path = Path(tmp) / "daily.json"
            rc = overlay.main([
                "--emit-daily-driver-manifest", "/artifacts/daily-driver",
                "--pagesize", "16384",
                "--build-id", "z40-cli",
                "--out-manifest", str(out_path),
            ])
            self.assertEqual(rc, 0)
            loaded = json.loads(out_path.read_text(encoding="utf-8"))
            self.assertEqual(loaded["pagesize"], 16384)
            self.assertEqual(loaded["build_id"], "z40-cli")


PROJECT_LINKS_SCRIPT = REPO_ROOT / "image" / "bringup" / "project-links.sh"
PROJECT_LINKS_PLIST = REPO_ROOT / "image" / "bringup" / "org.muyu.project-links.plist"


class ProjectLinksFreshSeedTests(unittest.TestCase):
    """Contract and sandboxed execution tests for fresh-Data self-healing in project-links.sh."""

    def _make_stub_exe(self, path: Path, body: str) -> Path:
        path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
        path.chmod(0o755)
        return path

    def _run_sandbox(
        self,
        root: Path,
        *,
        disabled_jobs: Path,
        launchctl: Path,
        killall: Path,
        ssh_keygen: Path,
        sys_root: Path | None = None,
        data_root: Path | None = None,
        ssh_marker: Path | None = None,
    ) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        env["MUYU_SYS_ROOT"] = str(sys_root if sys_root is not None else root / "sys")
        env["MUYU_DATA_ROOT"] = str(data_root if data_root is not None else root / "data")
        env["MUYU_LAUNCHCTL"] = str(launchctl)
        env["MUYU_KILLALL"] = str(killall)
        env["MUYU_SSH_KEYGEN"] = str(ssh_keygen)
        env["MUYU_GUI_UIDS"] = "501"
        env.pop("MUYU_DISABLED_JOBS_STATE_DIR", None)
        if ssh_marker is not None:
            env["MUYU_SSH_MARKER"] = str(ssh_marker)
        else:
            env.pop("MUYU_SSH_MARKER", None)
        return subprocess.run(
            ["/bin/sh", str(PROJECT_LINKS_SCRIPT), str(disabled_jobs)],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_project_links_syntax_contract_and_plist(self) -> None:
        subprocess.run(["/bin/sh", "-n", str(PROJECT_LINKS_SCRIPT)], check=True)
        script_text = PROJECT_LINKS_SCRIPT.read_text(encoding="utf-8")
        self.assertIn("BSD-2-Clause-Patent", script_text)
        self.assertNotIn("/Users/", script_text)

        code_lines = [
            line for line in script_text.splitlines()
            if not line.lstrip().startswith("#")
        ]
        code_body = "\n".join(code_lines)
        for forbidden in ("python3", "python ", "kickstart"):
            self.assertNotIn(forbidden, code_body, f"forbidden token in project-links.sh: {forbidden!r}")
        self.assertIn("system/com.apple.watchdogd", code_body)
        self.assertIn('*"state = running"*', code_body)

        for required in (
            "/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
            "/Library/GPUBundles",
            ".legacy-seed-retired",
            "/usr/bin/killall",
            "-TERM WindowServer",
            "/private/var/db",
            ".muyu-ssh-bootstrapped",
            "/private/etc/ssh",
            "ssh_host_ed25519_key",
            "/usr/bin/ssh-keygen",
            "system/com.openssh.sshd",
            "/System/Library/LaunchDaemons/ssh.plist",
            "bootstrap system",
        ):
            self.assertIn(required, code_body)

        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(PROJECT_LINKS_PLIST)], check=True, capture_output=True)
        plist_data = plistlib.loads(PROJECT_LINKS_PLIST.read_bytes())
        self.assertEqual(plist_data["Label"], "org.muyu.project-links")
        self.assertEqual(
            plist_data["ProgramArguments"],
            ["/bin/sh", "/Library/Application Support/Muyu/bin/project-links.sh"],
        )
        self.assertTrue(plist_data["RunAtLoad"])
        self.assertTrue(plist_data["LaunchOnlyOnce"])
        self.assertNotIn("UserName", plist_data)

    def test_step_a_retires_stale_bundle_preserves_cache_handles_collision_and_idempotency(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sys_root = root / "sys"
            data_root = root / "data"
            bins = root / "bin"
            bins.mkdir()

            lctl_log = root / "launchctl.log"
            kill_log = root / "killall.log"
            keygen_log = root / "keygen.log"
            lctl_log.write_text("")
            kill_log.write_text("")
            keygen_log.write_text("")

            lctl = self._make_stub_exe(bins / "launchctl", f'printf "%s\\n" "$*" >> "{lctl_log}"\nexit 0\n')
            killall = self._make_stub_exe(bins / "killall", f'printf "%s\\n" "$*" >> "{kill_log}"\nexit 0\n')
            keygen = self._make_stub_exe(bins / "ssh-keygen", f'printf "%s\\n" "$*" >> "{keygen_log}"\nexit 0\n')

            # Pre-seed SSH marker so Step B does not run in this test.
            ssh_marker = data_root / "private/var/db/.muyu-ssh-bootstrapped"
            ssh_marker.parent.mkdir(parents=True)
            ssh_marker.write_text("")

            # Populate stale 4K seed bundle, publish marker, and NativeAdrenoMetal.cache.
            gpu_dir = data_root / "Library/GPUBundles"
            stale_bin = gpu_dir / "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"
            stale_bin.parent.mkdir(parents=True)
            stale_bin.write_bytes(b"STALE4K")
            stale_pub = gpu_dir / "NativeAdrenoMetalV2.publish"
            stale_pub.write_bytes(b"")
            cache_file = gpu_dir / "NativeAdrenoMetal.cache/shader0.nmac"
            cache_file.parent.mkdir(parents=True)
            cache_file.write_bytes(b"CACHE-KEEP")

            empty_jobs = root / "empty-disabled-jobs"
            empty_jobs.write_text("")

            # 1) Guard: when /System/Library/Extensions binary is missing, do nothing.
            (sys_root / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS").mkdir(parents=True)
            res_guard = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl, killall=killall, ssh_keygen=keygen
            )
            self.assertEqual(res_guard.returncode, 0, res_guard.stderr)
            self.assertTrue(stale_bin.is_file())
            self.assertTrue(stale_pub.is_file())
            self.assertFalse((gpu_dir / ".legacy-seed-retired").exists())
            self.assertEqual(kill_log.read_text(), "")
            self.assertEqual(cache_file.read_bytes(), b"CACHE-KEEP")

            # 2) Mount valid SLE binary -> retires both bundle and publish, preserves cache, signals WS once.
            sle_bin = sys_root / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"
            sle_bin.write_bytes(b"VALID16K")
            res1 = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl, killall=killall, ssh_keygen=keygen
            )
            self.assertEqual(res1.returncode, 0, res1.stderr)
            self.assertFalse((gpu_dir / "NativeAdrenoMetalV2.bundle").exists())
            self.assertFalse(stale_pub.exists())
            retired_dir = gpu_dir / ".legacy-seed-retired"
            self.assertEqual(
                (retired_dir / "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2").read_bytes(),
                b"STALE4K",
            )
            self.assertTrue((retired_dir / "NativeAdrenoMetalV2.publish").is_file())
            self.assertEqual(cache_file.read_bytes(), b"CACHE-KEEP")
            self.assertEqual(kill_log.read_text().splitlines(), ["-TERM WindowServer"])

            # 3) Second run is an idempotent no-op (no WindowServer restart).
            kill_log.write_text("")
            res2 = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl, killall=killall, ssh_keygen=keygen
            )
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertEqual(kill_log.read_text(), "")
            self.assertEqual(cache_file.read_bytes(), b"CACHE-KEEP")

            # 4) Pre-existing retired copy collides safely via suffix (never nested into subdirectory).
            stale_bin.parent.mkdir(parents=True)
            stale_bin.write_bytes(b"STALE4K-SECOND")
            stale_pub.write_bytes(b"pub2")
            res3 = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl, killall=killall, ssh_keygen=keygen
            )
            self.assertEqual(res3.returncode, 0, res3.stderr)
            self.assertFalse((gpu_dir / "NativeAdrenoMetalV2.bundle").exists())
            self.assertFalse(stale_pub.exists())
            self.assertFalse((retired_dir / "NativeAdrenoMetalV2.bundle/NativeAdrenoMetalV2.bundle").exists())
            self.assertEqual(
                (retired_dir / "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2").read_bytes(),
                b"STALE4K",
            )
            self.assertEqual(
                (retired_dir / "NativeAdrenoMetalV2.bundle.1/Contents/MacOS/NativeAdrenoMetalV2").read_bytes(),
                b"STALE4K-SECOND",
            )
            self.assertEqual((retired_dir / "NativeAdrenoMetalV2.publish.1").read_bytes(), b"pub2")
            self.assertEqual(cache_file.read_bytes(), b"CACHE-KEEP")
            self.assertEqual(kill_log.read_text().splitlines(), ["-TERM WindowServer"])

    def test_step_b_one_shot_ssh_bootstrap_retries_failures_and_respects_marker(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sys_root = root / "sys"
            data_root = root / "data"
            bins = root / "bin"
            bins.mkdir()

            ssh_plist = sys_root / "System/Library/LaunchDaemons/ssh.plist"
            ssh_plist.parent.mkdir(parents=True)
            ssh_plist.write_text("<plist/>")
            ssh_dir = data_root / "private/etc/ssh"
            ssh_dir.mkdir(parents=True)

            lctl_log = root / "launchctl.log"
            kill_log = root / "killall.log"
            keygen_log = root / "keygen.log"
            lctl_log.write_text("")
            kill_log.write_text("")
            keygen_log.write_text("")

            killall = self._make_stub_exe(bins / "killall", f'printf "%s\\n" "$*" >> "{kill_log}"\nexit 0\n')
            keygen_fail = self._make_stub_exe(
                bins / "ssh-keygen-fail", f'printf "%s\\n" "$*" >> "{keygen_log}"\nexit 1\n'
            )
            keygen_ok = self._make_stub_exe(
                bins / "ssh-keygen-ok",
                f'printf "%s\\n" "$*" >> "{keygen_log}"\n'
                f'mkdir -p "{ssh_dir}"\n'
                f'printf "FAKEKEY\\n" > "{ssh_dir}/ssh_host_ed25519_key"\n'
                "exit 0\n",
            )
            lctl_fail_enable = self._make_stub_exe(
                bins / "launchctl-fail-enable",
                f'printf "%s\\n" "$*" >> "{lctl_log}"\n'
                'if [ "$1" = "enable" ] && [ "$2" = "system/com.openssh.sshd" ]; then exit 1; fi\n'
                "exit 0\n",
            )
            lctl_fail_bootstrap = self._make_stub_exe(
                bins / "launchctl-fail-bootstrap",
                f'printf "%s\\n" "$*" >> "{lctl_log}"\n'
                'if [ "$1" = "bootstrap" ]; then exit 5; fi\n'
                "exit 0\n",
            )
            lctl_ok = self._make_stub_exe(bins / "launchctl-ok", f'printf "%s\\n" "$*" >> "{lctl_log}"\nexit 0\n')

            empty_jobs = root / "empty-disabled-jobs"
            empty_jobs.write_text("")
            marker = data_root / "private/var/db/.muyu-ssh-bootstrapped"

            # 1) If ssh-keygen fails and ed25519 key is absent, marker must NOT be written.
            res_nokey = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl_ok, killall=killall, ssh_keygen=keygen_fail
            )
            self.assertEqual(res_nokey.returncode, 0, res_nokey.stderr)
            self.assertFalse(marker.exists())
            self.assertEqual(len(keygen_log.read_text().splitlines()), 1)

            legacy_reenable = [
                "enable system/com.apple.PerfPowerServices",
                "enable system/com.apple.PerfPowerServicesExtended",
                "enable system/com.apple.powerlogHelperd",
            ]

            # 2) If launchctl enable fails (even after keygen creates key), marker must NOT be written.
            lctl_log.write_text("")
            keygen_log.write_text("")
            res_noen = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl_fail_enable, killall=killall, ssh_keygen=keygen_ok
            )
            self.assertEqual(res_noen.returncode, 0, res_noen.stderr)
            self.assertTrue((ssh_dir / "ssh_host_ed25519_key").is_file())
            self.assertFalse(marker.exists())
            self.assertEqual(
                lctl_log.read_text().splitlines(),
                ["enable system/com.openssh.sshd", *legacy_reenable],
            )
            self.assertEqual(keygen_log.read_text().splitlines(), [f"-A -f {data_root}"])

            # 3) Retry when enable succeeds (even if bootstrap returns rc=5 already-loaded):
            #    keygen is skipped (key exists), enable + bootstrap run, marker IS written.
            lctl_log.write_text("")
            keygen_log.write_text("")
            res_ok = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl_fail_bootstrap, killall=killall, ssh_keygen=keygen_ok
            )
            self.assertEqual(res_ok.returncode, 0, res_ok.stderr)
            self.assertTrue(marker.is_file())
            self.assertEqual(keygen_log.read_text(), "")
            self.assertEqual(
                lctl_log.read_text().splitlines(),
                [
                    "enable system/com.openssh.sshd",
                    f"bootstrap system {ssh_plist}",
                    *legacy_reenable,
                ],
            )
            for call in lctl_log.read_text().splitlines():
                self.assertNotIn("kickstart", call)

            # 4) Subsequent run with marker present does NOT re-enable/bootstrap sshd
            #    (respects user toggling Remote Login off; only unconditional legacy system re-enables run).
            lctl_log.write_text("")
            keygen_log.write_text("")
            res_noop = self._run_sandbox(
                root, disabled_jobs=empty_jobs, launchctl=lctl_ok, killall=killall, ssh_keygen=keygen_ok
            )
            self.assertEqual(res_noop.returncode, 0, res_noop.stderr)
            self.assertEqual(lctl_log.read_text().splitlines(), legacy_reenable)
            self.assertEqual(keygen_log.read_text(), "")

    def test_fresh_seed_boot1_completes_gpu_retire_and_ssh_even_if_gui_job_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sys_root = root / "sys"
            data_root = root / "data"
            bins = root / "bin"
            bins.mkdir()

            sle_bin = sys_root / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"
            sle_bin.parent.mkdir(parents=True)
            sle_bin.write_bytes(b"VALID16K")
            ssh_plist = sys_root / "System/Library/LaunchDaemons/ssh.plist"
            ssh_plist.parent.mkdir(parents=True)
            ssh_plist.write_text("<plist/>")

            gpu_dir = data_root / "Library/GPUBundles"
            stale_bin = gpu_dir / "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"
            stale_bin.parent.mkdir(parents=True)
            stale_bin.write_bytes(b"STALE4K")
            (gpu_dir / "NativeAdrenoMetalV2.publish").write_bytes(b"")
            cache_file = gpu_dir / "NativeAdrenoMetal.cache/pack.nmac"
            cache_file.parent.mkdir(parents=True)
            cache_file.write_bytes(b"PACK")

            ssh_dir = data_root / "private/etc/ssh"
            ssh_dir.mkdir(parents=True)

            lctl_log = root / "launchctl.log"
            kill_log = root / "killall.log"
            lctl_log.write_text("")
            kill_log.write_text("")

            killall = self._make_stub_exe(bins / "killall", f'printf "%s\\n" "$*" >> "{kill_log}"\nexit 0\n')
            keygen = self._make_stub_exe(
                bins / "ssh-keygen",
                f'printf "ED25519\\n" > "{ssh_dir}/ssh_host_ed25519_key"\nexit 0\n',
            )
            lctl = self._make_stub_exe(
                bins / "launchctl",
                f'printf "%s\\n" "$*" >> "{lctl_log}"\n'
                'case "$2" in gui/*) exit 113 ;; esac\n'
                "exit 0\n",
            )

            jobs = root / "disabled-jobs"
            jobs.write_text("com.apple.watchdogd\ngui/com.apple.ModelCatalogAgent\n")

            # Early boot when gui/501 does not exist yet: PlistBuddy writes disabled.501.plist
            # directly so disabled-jobs succeeds cleanly while Step A and Step B both complete!
            res = self._run_sandbox(
                root, disabled_jobs=jobs, launchctl=lctl, killall=killall, ssh_keygen=keygen
            )
            if Path("/usr/libexec/PlistBuddy").is_file():
                self.assertEqual(res.returncode, 0, res.stderr)
                d501 = data_root / "private/var/db/com.apple.xpc.launchd/disabled.501.plist"
                self.assertTrue(d501.is_file())
                self.assertIs(plistlib.loads(d501.read_bytes())["com.apple.ModelCatalogAgent"], True)
            else:
                self.assertNotEqual(res.returncode, 0)
            self.assertFalse((gpu_dir / "NativeAdrenoMetalV2.bundle").exists())
            self.assertTrue((gpu_dir / ".legacy-seed-retired/NativeAdrenoMetalV2.bundle").is_dir())
            self.assertEqual(cache_file.read_bytes(), b"PACK")
            self.assertEqual(kill_log.read_text().splitlines(), ["-TERM WindowServer"])
            self.assertTrue((ssh_dir / "ssh_host_ed25519_key").is_file())
            self.assertTrue((data_root / "private/var/db/.muyu-ssh-bootstrapped").is_file())
            calls = lctl_log.read_text().splitlines()
            self.assertEqual(calls[0], "enable system/com.openssh.sshd")
            self.assertEqual(calls[1], f"bootstrap system {ssh_plist}")
            self.assertIn("disable system/com.apple.watchdogd", calls)


class DualBundleTurnipOverlayTests(unittest.TestCase):
    @staticmethod
    def _load_packer_module():
        import importlib.util

        tool_path = REPO_ROOT / "tools" / "pack-air-cache-overlay.py"
        spec = importlib.util.spec_from_file_location("pack_air_cache_overlay_dual_test", tool_path)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)
        return mod

    @staticmethod
    def _make_turnip_bundle(
        root: Path,
        *,
        plugin_pagesize: int = 16384,
        compiler_pagesize: int = 16384,
        compiler_signed: bool = True,
    ) -> tuple[Path, bytes, bytes]:
        bundle = root / "TurnipMetal.bundle"
        (bundle / "Contents/MacOS").mkdir(parents=True)
        (bundle / "Contents/Resources").mkdir(parents=True)
        (bundle / "Contents/_CodeSignature").mkdir(parents=True)

        plugin_bin = make_thin_macho64(
            filetype=8,  # MH_BUNDLE
            pagesize=plugin_pagesize,
            body_bytes=b"TURNIPBUNDLE" + b"\x55" * 128,
            ident="com.unixnu.TurnipMetal",
        )
        compiler_bin = make_thin_macho64(
            filetype=6,  # MH_DYLIB
            signed=compiler_signed,
            pagesize=compiler_pagesize,
            body_bytes=b"ADRENOCOMPILER" + b"\x77" * 128,
            ident="libAdrenoCompiler",
        )
        (bundle / "Contents/MacOS/TurnipMetal").write_bytes(plugin_bin)
        os.chmod(bundle / "Contents/MacOS/TurnipMetal", 0o700)
        (bundle / "Contents/Resources/libAdrenoCompiler.dylib").write_bytes(compiler_bin)
        os.chmod(bundle / "Contents/Resources/libAdrenoCompiler.dylib", 0o700)
        (bundle / "Contents/Resources/compiler.identity").write_text("turnip-a735-synthetic-id\n", encoding="utf-8")
        os.chmod(bundle / "Contents/Resources/compiler.identity", 0o600)
        (bundle / "Contents/Info.plist").write_text("<plist><dict/></plist>\n", encoding="utf-8")
        os.chmod(bundle / "Contents/Info.plist", 0o600)
        (bundle / "Contents/_CodeSignature/CodeResources").write_text("<plist><dict/></plist>\n", encoding="utf-8")
        os.chmod(bundle / "Contents/_CodeSignature/CodeResources", 0o600)
        return bundle, plugin_bin, compiler_bin

    @staticmethod
    def _make_nmv2_bundle(root: Path, *, pagesize: int = 16384) -> tuple[Path, bytes]:
        bundle = root / "NativeAdrenoMetalV2.bundle"
        (bundle / "Contents/MacOS").mkdir(parents=True)
        nmv2_bin = make_thin_macho64(
            filetype=8,  # MH_BUNDLE
            pagesize=pagesize,
            body_bytes=b"NMV2BUNDLE" + b"\x33" * 128,
            ident="com.unixnu.NativeAdrenoMetalV2",
        )
        (bundle / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(nmv2_bin)
        os.chmod(bundle / "Contents/MacOS/NativeAdrenoMetalV2", 0o755)
        (bundle / "Contents/Info.plist").write_text("<plist><dict/></plist>\n", encoding="utf-8")
        os.chmod(bundle / "Contents/Info.plist", 0o644)
        return bundle, nmv2_bin

    def test_dual_bundle_staging_and_trustcache_emits_both_turnip_cdhashes(self) -> None:
        import stat as stat_mod

        packer = self._load_packer_module()
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nmv2_src, nmv2_bin = self._make_nmv2_bundle(root, pagesize=16384)
            turnip_src, turnip_bin, compiler_bin = self._make_turnip_bundle(
                root, plugin_pagesize=16384, compiler_pagesize=16384
            )
            overlay_dir = root / "staged-overlay"
            marker_rel, shader_count = packer.stage_bundle_overlay_dir(
                nmv2_src,
                overlay_dir,
                stage_dir="System/Library/Extensions",
                turnip_bundle=turnip_src,
            )
            self.assertEqual(marker_rel, "System/Library/Extensions/NativeAdrenoMetalV2.publish")
            self.assertEqual(shader_count, 0)

            # Verify side-by-side layout and exact enforced modes on TurnipMetal.bundle files.
            self.assertTrue(
                (overlay_dir / "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2").is_file()
            )
            expected_modes = {
                "System/Library/Extensions/TurnipMetal.bundle/Contents/MacOS/TurnipMetal": 0o755,
                "System/Library/Extensions/TurnipMetal.bundle/Contents/Resources/libAdrenoCompiler.dylib": 0o755,
                "System/Library/Extensions/TurnipMetal.bundle/Contents/Resources/compiler.identity": 0o644,
                "System/Library/Extensions/TurnipMetal.bundle/Contents/Info.plist": 0o644,
                "System/Library/Extensions/TurnipMetal.bundle/Contents/_CodeSignature/CodeResources": 0o644,
            }
            for rel, mode in expected_modes.items():
                p = overlay_dir / rel
                self.assertTrue(p.is_file(), f"missing staged file: {rel}")
                self.assertEqual(stat_mod.S_IMODE(p.stat().st_mode), mode, f"wrong mode on {rel}")

            base_tc = make_v2_trustcache([("12" * 20, 2)])
            res = overlay.pack_project_dbdisk(
                overlay_dir,
                mounts=["System/Library/Extensions"],
                required_markers=[marker_rel],
                pagesize=16384,
                build_id="dual-bundle-16k-test",
                base_trustcache_blob=base_tc,
                apfs_builder=lambda req: make_synthetic_apfs_container(req.output_disk),
            )
            self.assertIsNotNone(res.dbdisk_bytes)

            slices_by_path = {s.path: s for s in res.slices}
            nmv2_rel = "System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"
            turnip_rel = "System/Library/Extensions/TurnipMetal.bundle/Contents/MacOS/TurnipMetal"
            compiler_rel = "System/Library/Extensions/TurnipMetal.bundle/Contents/Resources/libAdrenoCompiler.dylib"
            self.assertEqual(set(slices_by_path), {nmv2_rel, turnip_rel, compiler_rel})

            # Compare emitted slices against direct Mach-O parsing and verify all 3 CDHashes are in TrustCache.
            expected_nmv2 = overlay.parse_macho_bytes(nmv2_bin, path=nmv2_rel, expected_pagesize=16384)[0]
            expected_turnip = overlay.parse_macho_bytes(turnip_bin, path=turnip_rel, expected_pagesize=16384)[0]
            expected_compiler = overlay.parse_macho_bytes(compiler_bin, path=compiler_rel, expected_pagesize=16384)[0]
            self.assertEqual(slices_by_path[nmv2_rel].cdhash, expected_nmv2.cdhash)
            self.assertEqual(slices_by_path[turnip_rel].cdhash, expected_turnip.cdhash)
            self.assertEqual(slices_by_path[compiler_rel].cdhash, expected_compiler.cdhash)
            self.assertEqual(slices_by_path[turnip_rel].page_size, 16384)
            self.assertEqual(slices_by_path[compiler_rel].page_size, 16384)

            trusted = trust_gate.trusted(res.trustcache_bytes)
            self.assertIn(("12" * 20, 2), trusted)
            self.assertIn((expected_nmv2.cdhash, expected_nmv2.hash_type), trusted)
            self.assertIn((expected_turnip.cdhash, expected_turnip.hash_type), trusted)
            self.assertIn((expected_compiler.cdhash, expected_compiler.hash_type), trusted)

            inv_paths = {rec["path"] for rec in res.project_inventory_records}
            self.assertIn(overlay.PROJECT_INVENTORY_PREFIX + turnip_rel, inv_paths)
            self.assertIn(overlay.PROJECT_INVENTORY_PREFIX + compiler_rel, inv_paths)

    def test_dual_bundle_rejects_4k_compiler_dylib_or_4k_turnip_or_unsigned_dylib(self) -> None:
        packer = self._load_packer_module()
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nmv2_src, _ = self._make_nmv2_bundle(root, pagesize=16384)
            base_tc = make_v2_trustcache([("12" * 20, 2)])

            # 1) 4K-signed libAdrenoCompiler.dylib MUST fail closed under --pagesize 16384.
            turnip_4k_dylib, _, _ = self._make_turnip_bundle(
                root / "case_4k_dylib", plugin_pagesize=16384, compiler_pagesize=4096
            )
            ov1 = root / "ov1"
            marker1, _ = packer.stage_bundle_overlay_dir(
                nmv2_src, ov1, stage_dir="System/Library/Extensions", turnip_bundle=turnip_4k_dylib
            )
            with self.assertRaisesRegex(overlay.OverlayError, "libAdrenoCompiler.dylib.*page size mismatch"):
                overlay.pack_project_dbdisk(
                    ov1,
                    mounts=["System/Library/Extensions"],
                    required_markers=[marker1],
                    pagesize=16384,
                    base_trustcache_blob=base_tc,
                    dry_run=True,
                )

            # 2) 4K-signed TurnipMetal plugin MUST fail closed under --pagesize 16384.
            turnip_4k_plugin, _, _ = self._make_turnip_bundle(
                root / "case_4k_plugin", plugin_pagesize=4096, compiler_pagesize=16384
            )
            ov2 = root / "ov2"
            marker2, _ = packer.stage_bundle_overlay_dir(
                nmv2_src, ov2, stage_dir="System/Library/Extensions", turnip_bundle=turnip_4k_plugin
            )
            with self.assertRaisesRegex(overlay.OverlayError, "TurnipMetal\\[0\\].*page size mismatch"):
                overlay.pack_project_dbdisk(
                    ov2,
                    mounts=["System/Library/Extensions"],
                    required_markers=[marker2],
                    pagesize=16384,
                    base_trustcache_blob=base_tc,
                    dry_run=True,
                )

            # 3) Unsigned libAdrenoCompiler.dylib MUST fail closed.
            turnip_unsigned_dylib, _, _ = self._make_turnip_bundle(
                root / "case_unsigned_dylib", plugin_pagesize=16384, compiler_signed=False
            )
            ov3 = root / "ov3"
            marker3, _ = packer.stage_bundle_overlay_dir(
                nmv2_src, ov3, stage_dir="System/Library/Extensions", turnip_bundle=turnip_unsigned_dylib
            )
            with self.assertRaisesRegex(overlay.OverlayError, "Unsigned Mach-O files.*libAdrenoCompiler.dylib"):
                overlay.pack_project_dbdisk(
                    ov3,
                    mounts=["System/Library/Extensions"],
                    required_markers=[marker3],
                    pagesize=16384,
                    base_trustcache_blob=base_tc,
                    dry_run=True,
                )


if __name__ == "__main__":
    unittest.main()
