#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reproducibly pack NativeAdrenoMetalV2.bundle (+ optional NMAIRPK1 shader cache) into a Project Overlay.

Defaults to staging under System/Library/Extensions (Plan A, matching upstream Apple Silicon Metal
discovery and WebKit.GPUProcess.sb's existing file-map-executable rule) with a sibling
NativeAdrenoMetalV2.publish marker, leaving the base data seed byte-for-byte untouched.
"""
from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import os
from pathlib import Path
import shutil
import stat
import struct
import sys
import tarfile
import tempfile
import subprocess

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))
if str(REPO_ROOT / "image") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "image"))

import project_overlay

NMAC_MAGIC = 0x43414D4E
NMAC_HEADER_BYTES = 128
NMAC_REV_LEN_OFFSET = 20
NMAC_MAX_REV_LEN = 256
PACK_MAGIC = b"NMAIRPK1"
K_PACK_MAX_ENTRIES = 1 << 20
K_MAX_CACHE_FILE_BYTES = 64 * 1024 * 1024
K_PACK_MAX_FILE_BYTES = 256 * 1024 * 1024

ALLOWED_STAGE_DIRS = ("System/Library/Extensions", "Library/GPUBundles")
# Safe mount prefixes for --extra-file / --extra-dir:
# - System/* entries are union-mounted read-only (MNT_RDONLY | MNT_UNION) over the sealed system.
# - Library/GPUBundles and Library/Application Support/Muyu are project-owned Data dirs (MNT_RDONLY).
# Writable shared Data dirs (project_overlay.DISALLOWED_SHARED_DIRS: usr/local/bin, usr/local/libexec,
# Library/LaunchAgents, Library/LaunchDaemons, Applications, etc.) and Library/Preferences (which has
# NO MNT_UNION in kern_exec.c:native_project_view() and would replace/hide base-data-seed.img prefs
# such as com.apple.loginwindow.plist) are strictly rejected.
ALLOWED_EXTRA_MOUNT_PREFIXES = (
    "System/Library/Extensions",
    "Library/GPUBundles",
    "System/Library/LaunchAgents",
    "System/Library/LaunchDaemons",
    "Library/Application Support/Muyu",
)
DISALLOWED_NON_UNION_DATA_DIRS = ("Library/Preferences",)
ALLOWED_PAGESIZES = (4096, 16384)
BUNDLE_NAME = "NativeAdrenoMetalV2.bundle"
PUBLISH_MARKER_NAME = "NativeAdrenoMetalV2.publish"
TURNIP_STAGE_DIR = "System/Library/Extensions"
TURNIP_BUNDLE_NAME = "TurnipMetal.bundle"
TURNIP_BUNDLE_REQUIRED_MODES: dict[str, int] = {
    "Contents/MacOS/TurnipMetal": 0o755,
    "Contents/Resources/libAdrenoCompiler.dylib": 0o755,
    "Contents/Resources/compiler.identity": 0o644,
    "Contents/Info.plist": 0o644,
    "Contents/_CodeSignature/CodeResources": 0o644,
}
DEFAULT_DISABLED_JOBS_SRC = REPO_ROOT / "image" / "disabled-jobs"
DEFAULT_PROJECT_LINKS_SCRIPT_SRC = REPO_ROOT / "image" / "bringup" / "project-links.sh"
DEFAULT_PROJECT_LINKS_PLIST_SRC = REPO_ROOT / "image" / "bringup" / "org.muyu.project-links.plist"
OVERLAY_DISABLED_JOBS_DEST = "Library/Application Support/Muyu/share/disabled-jobs"
OVERLAY_PROJECT_LINKS_SCRIPT_DEST = "Library/Application Support/Muyu/bin/project-links.sh"
OVERLAY_PROJECT_LINKS_PLIST_DEST = "System/Library/LaunchDaemons/org.muyu.project-links.plist"


def build_disabled_jobs_extra_files(
    disabled_jobs_path: Path | None = None,
    *,
    script_path: Path | None = None,
    plist_path: Path | None = None,
) -> list[str]:
    """Return --extra-file specs staging disabled-jobs and org.muyu.project-links into the overlay."""
    jobs_src = disabled_jobs_path if disabled_jobs_path is not None else DEFAULT_DISABLED_JOBS_SRC
    sh_src = script_path if script_path is not None else DEFAULT_PROJECT_LINKS_SCRIPT_SRC
    pl_src = plist_path if plist_path is not None else DEFAULT_PROJECT_LINKS_PLIST_SRC
    for src in (jobs_src, sh_src, pl_src):
        if not src.is_file() or src.is_symlink():
            raise ValueError(f"disabled-jobs sync source must be a regular file: {src}")
    return [
        f"{jobs_src}:{OVERLAY_DISABLED_JOBS_DEST}:0644",
        f"{sh_src}:{OVERLAY_PROJECT_LINKS_SCRIPT_DEST}:0755",
        f"{pl_src}:{OVERLAY_PROJECT_LINKS_PLIST_DEST}:0644",
    ]


def extract_nmac_revision(blob: bytes) -> str | None:
    """Return the embedded nm_air_compiler_revision() string from an NMAC blob, or None.

    Matches NativeMetal's cpp/air-to-nir/src/air_cache.cpp v3 layout:
    offset 20 (uint32 LE) is rev_len, and bytes [128 : 128 + rev_len] hold the revision tag.
    """
    if len(blob) < NMAC_HEADER_BYTES:
        return None
    magic = struct.unpack_from("<I", blob, 0)[0]
    if magic != NMAC_MAGIC:
        return None
    rev_len = struct.unpack_from("<I", blob, NMAC_REV_LEN_OFFSET)[0]
    if rev_len == 0 or rev_len > NMAC_MAX_REV_LEN:
        return None
    if NMAC_HEADER_BYTES + rev_len > len(blob):
        return None
    raw = blob[NMAC_HEADER_BYTES : NMAC_HEADER_BYTES + rev_len]
    if b"\x00" in raw:
        return None
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError:
        return None
    if not all(32 <= ord(ch) < 127 for ch in text):
        return None
    return text


def matches_revision_filter(blob: bytes, keep_revision: str) -> bool:
    """Return True iff blob carries a valid compiler revision containing keep_revision."""
    if not keep_revision:
        raise ValueError("keep_revision must be non-empty")
    rev = extract_nmac_revision(blob)
    return rev is not None and keep_revision in rev


def write_air_cache_pack(entries: dict[bytes, bytes], out_path: Path) -> tuple[int, int, str]:
    """Atomically write validated {32-byte key: NMAC blob} entries as a sorted NMAIRPK1 pack."""
    keys = sorted(entries.keys())
    count = len(keys)
    if count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"Invalid .nmir3 entry count {count} (max {K_PACK_MAX_ENTRIES})")

    table_end = 16 + count * 48
    total_bytes = table_end + sum(len(entries[k]) for k in keys)
    if total_bytes > K_PACK_MAX_FILE_BYTES:
        raise ValueError(f"Pack size {total_bytes} exceeds limit {K_PACK_MAX_FILE_BYTES}")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + f".tmp.{os.getpid()}")
    h = hashlib.sha256()
    try:
        with tmp_path.open("wb") as f:
            hdr = PACK_MAGIC + struct.pack("<II", count, 0)
            f.write(hdr)
            h.update(hdr)
            offset = table_end
            for key in keys:
                sz = len(entries[key])
                rec = key + struct.pack("<QQ", offset, sz)
                f.write(rec)
                h.update(rec)
                offset += sz
            for key in keys:
                blob = entries[key]
                f.write(blob)
                h.update(blob)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, out_path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise
    return count, out_path.stat().st_size, h.hexdigest()


def pack_air_cache_dir(
    cache_dir: Path,
    out_path: Path,
    *,
    keep_revision: str | None = None,
) -> tuple[int, int, str]:
    """Deterministically pack *.nmir3 blobs under cache_dir into a sorted NMAIRPK1 pack file.

    Matches NativeMetal's cpp/air-to-nir/tools/pack_air_cache.py format byte-for-byte.
    When keep_revision is set (e.g. "-v124-z31"), entries lacking a matching compiler
    revision string are dropped before packing.
    """
    entries: dict[bytes, bytes] = {}
    dropped = 0
    for p in sorted(cache_dir.rglob("*.nmir3")):
        if not p.is_file():
            continue
        blob = p.read_bytes()
        if len(blob) < NMAC_HEADER_BYTES or len(blob) > K_MAX_CACHE_FILE_BYTES:
            raise ValueError(f"Out-of-range .nmir3 entry: {p} ({len(blob)} bytes)")
        magic = struct.unpack_from("<I", blob, 0)[0]
        if magic != NMAC_MAGIC:
            raise ValueError(f"Bad NMAC magic in {p}: 0x{magic:08x}")
        if keep_revision is not None and not matches_revision_filter(blob, keep_revision):
            dropped += 1
            continue
        key = blob[64:96]
        if key in entries:
            if entries[key] != blob:
                raise ValueError(f"Conflicting duplicate key for {p}")
            continue
        entries[key] = blob

    if not entries:
        if keep_revision is not None:
            raise ValueError(
                f"No .nmir3 entries under {cache_dir} matched keep_revision={keep_revision!r} "
                f"(dropped={dropped})"
            )
        raise ValueError(f"Invalid .nmir3 entry count 0 under {cache_dir} (max {K_PACK_MAX_ENTRIES})")

    return write_air_cache_pack(entries, out_path)


def filter_air_cache_pack(
    in_pack: Path,
    out_pack: Path,
    *,
    keep_revision: str,
) -> tuple[int, int, int, str, dict[str, int]]:
    """Filter an existing NMAIRPK1 pack to keep only entries matching keep_revision.

    Returns (kept_count, dropped_count, out_bytes, out_sha256, dropped_revisions).
    """
    if not keep_revision:
        raise ValueError("keep_revision must be non-empty")
    raw_entries = _read_air_cache_pack_entries(in_pack)
    kept: dict[bytes, bytes] = {}
    dropped_revs: Counter[str] = Counter()
    for key, blob in raw_entries.items():
        rev = extract_nmac_revision(blob)
        if rev is not None and keep_revision in rev:
            kept[key] = blob
        else:
            dropped_revs[rev if rev is not None else "<unknown>"] += 1
    dropped = sum(dropped_revs.values())
    if not kept:
        raise ValueError(
            f"No NMAIRPK1 entries in {in_pack} matched keep_revision={keep_revision!r} "
            f"(dropped={dropped})"
        )
    count, out_bytes, out_sha = write_air_cache_pack(kept, out_pack)
    return count, dropped, out_bytes, out_sha, dict(sorted(dropped_revs.items()))


def summarize_pack_revisions(pack_path: Path) -> dict[str, int]:
    """Return {revision_string_or_<unknown>: count} for all entries in an NMAIRPK1 pack."""
    counts: Counter[str] = Counter()
    for blob in _read_air_cache_pack_entries(pack_path).values():
        rev = extract_nmac_revision(blob)
        counts[rev if rev is not None else "<unknown>"] += 1
    return dict(sorted(counts.items()))


def _read_air_cache_pack_entries(pack_path: Path) -> dict[bytes, bytes]:
    """Validate an NMAIRPK1 file and return {32-byte key: NMAC blob}."""
    data = pack_path.read_bytes()
    if len(data) < 16 or data[:8] != PACK_MAGIC:
        raise ValueError(f"Bad NMAIRPK1 header in {pack_path}")
    count, reserved = struct.unpack_from("<II", data, 8)
    if reserved != 0 or count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"Invalid NMAIRPK1 header count={count} reserved={reserved}")
    table_end = 16 + count * 48
    if table_end > len(data):
        raise ValueError("NMAIRPK1 index table truncated")
    entries: dict[bytes, bytes] = {}
    prev_key: bytes | None = None
    for i in range(count):
        key = data[16 + i * 48 : 16 + i * 48 + 32]
        off, sz = struct.unpack_from("<QQ", data, 16 + i * 48 + 32)
        if prev_key is not None and key <= prev_key:
            raise ValueError(f"NMAIRPK1 keys not strictly sorted at index {i}")
        prev_key = key
        if off < table_end or sz < NMAC_HEADER_BYTES or off + sz > len(data):
            raise ValueError(f"NMAIRPK1 entry {i} out of bounds (off={off}, sz={sz})")
        magic = struct.unpack_from("<I", data, off)[0]
        if magic != NMAC_MAGIC:
            raise ValueError(f"NMAIRPK1 entry {i} has bad NMAC magic 0x{magic:08x}")
        if data[off + 64 : off + 96] != key:
            raise ValueError(f"NMAIRPK1 entry {i} embedded key mismatch")
        entries[key] = data[off : off + sz]
    return entries


def verify_air_cache_pack(pack_path: Path) -> int:
    """Validate an NMAIRPK1 file header, sorted keys, bounds, and NMAC entry magic."""
    return len(_read_air_cache_pack_entries(pack_path))


def _parse_extra_mode(raw: str) -> int:
    text = raw.strip()
    if not text or text.startswith(("0x", "0X")):
        raise ValueError(f"Invalid octal mode {raw!r} in --extra-file")
    try:
        mode = int(text, 8)
    except ValueError as exc:
        raise ValueError(f"Invalid octal mode {raw!r} in --extra-file") from exc
    if not 0 <= mode <= 0o7777:
        raise ValueError(f"Mode {mode:#o} out of range (0000..7777)")
    return mode


def parse_extra_file_spec(spec: str) -> tuple[Path, str, int | None]:
    """Parse SRC:DEST_REL[:MODE] for --extra-file."""
    parts = spec.split(":")
    if len(parts) not in (2, 3) or not parts[0] or not parts[1]:
        raise ValueError(f"Invalid --extra-file spec {spec!r}; expected SRC:DEST_REL[:MODE]")
    src = Path(parts[0])
    dest_rel = project_overlay.normalize_rel_path(parts[1], label="extra-file destination")
    mode = _parse_extra_mode(parts[2]) if len(parts) == 3 else None
    return src, dest_rel, mode


def parse_extra_dir_spec(spec: str) -> tuple[Path, str]:
    """Parse SRC:DEST_REL for --extra-dir."""
    parts = spec.split(":")
    if len(parts) != 2 or not parts[0] or not parts[1]:
        raise ValueError(f"Invalid --extra-dir spec {spec!r}; expected SRC:DEST_REL")
    src = Path(parts[0])
    dest_rel = project_overlay.normalize_rel_path(parts[1], label="extra-dir destination")
    return src, dest_rel


def resolve_extra_mount_dir(dest_rel: str, *, is_dir: bool = False) -> str:
    """Validate an extra destination path against kernel/project_overlay mount rules and return its mount dir."""
    norm = project_overlay.normalize_rel_path(dest_rel, label="extra destination")
    if ".." in norm:
        raise ValueError(f"Forbidden '..' in extra destination: {norm!r}")
    for blocked in project_overlay.DISALLOWED_SHARED_DIRS:
        if norm == blocked or norm.startswith(blocked + "/") or blocked.startswith(norm + "/"):
            raise ValueError(
                f"Refusing extra destination {norm!r}: overlaps DISALLOWED_SHARED_DIRS entry {blocked!r} "
                "(writable Data directory must not be bindfs-mounted read-only; seed it in Data or use "
                f"one of {ALLOWED_EXTRA_MOUNT_PREFIXES})"
            )
    for blocked in DISALLOWED_NON_UNION_DATA_DIRS:
        if norm == blocked or norm.startswith(blocked + "/") or blocked.startswith(norm + "/"):
            raise ValueError(
                f"Refusing extra destination {norm!r}: overlaps {blocked!r}; non-System/ project mounts use "
                "MNT_RDONLY without MNT_UNION in kern_exec.c:native_project_view(), which would hide "
                "base-data-seed.img preferences and make system preferences read-only"
            )
    for prefix in ALLOWED_EXTRA_MOUNT_PREFIXES:
        if is_dir and norm == prefix:
            return prefix
        if norm.startswith(prefix + "/"):
            return prefix
    raise ValueError(
        f"Refusing extra destination {norm!r}: must lie beneath one of {ALLOWED_EXTRA_MOUNT_PREFIXES}"
    )


def stage_extra_entries(
    overlay_root: Path,
    *,
    extra_files: list[str] | tuple[str, ...] = (),
    extra_dirs: list[str] | tuple[str, ...] = (),
    reserved_paths: set[str] | None = None,
) -> list[str]:
    """Validate and copy --extra-file / --extra-dir payloads into overlay_root, returning extra mount dirs."""
    reserved = set(reserved_paths or ())
    staged_dests: set[str] = set()
    mounts: set[str] = set()

    def _check_collision(rel: str) -> None:
        if rel in reserved or any(r.startswith(rel + "/") or rel.startswith(r + "/") for r in reserved):
            raise ValueError(f"Extra destination {rel!r} collides with staged bundle/marker path")
        if rel in staged_dests:
            raise ValueError(f"Duplicate extra destination: {rel!r}")

    for spec in extra_files:
        src, dest_rel, mode = parse_extra_file_spec(spec)
        mount_dir = resolve_extra_mount_dir(dest_rel, is_dir=False)
        if not src.is_file() or src.is_symlink():
            raise ValueError(f"--extra-file source must be a regular file: {src}")
        _check_collision(dest_rel)
        dst = overlay_root / dest_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        os.chmod(dst, mode if mode is not None else (stat.S_IMODE(src.stat().st_mode) & 0o777))
        staged_dests.add(dest_rel)
        mounts.add(mount_dir)

    for spec in extra_dirs:
        src, dest_rel = parse_extra_dir_spec(spec)
        mount_dir = resolve_extra_mount_dir(dest_rel, is_dir=True)
        if not src.is_dir() or src.is_symlink():
            raise ValueError(f"--extra-dir source must be a directory: {src}")
        for item in sorted(src.rglob("*")):
            rel_sub = item.relative_to(src).as_posix()
            target_rel = project_overlay.normalize_rel_path(f"{dest_rel}/{rel_sub}", label="extra-dir entry")
            if item.is_dir() and not item.is_symlink():
                (overlay_root / target_rel).mkdir(parents=True, exist_ok=True)
                continue
            _check_collision(target_rel)
            dst = overlay_root / target_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            if item.is_symlink():
                link_target = os.readlink(item)
                project_overlay.validate_symlink_target(link_target, target_rel)
                if dst.exists() or dst.is_symlink():
                    dst.unlink()
                os.symlink(link_target, dst)
            elif item.is_file():
                shutil.copyfile(item, dst)
                os.chmod(dst, stat.S_IMODE(item.stat().st_mode) & 0o777)
            else:
                raise ValueError(f"Unsupported special file in --extra-dir: {item}")
            staged_dests.add(target_rel)
        mounts.add(mount_dir)

    return sorted(mounts)


def stage_turnip_bundle(
    turnip_bundle: Path,
    overlay_root: Path,
    *,
    stage_dir: str = TURNIP_STAGE_DIR,
) -> str:
    """Validate and stage TurnipMetal.bundle into overlay_root/System/Library/Extensions/TurnipMetal.bundle.

    Enforces that all required TurnipMetal bundle files exist as regular non-symlink files,
    that compiler.identity is non-empty, and preserves exact executable/data permissions
    (0755 for TurnipMetal and libAdrenoCompiler.dylib; 0644 for compiler.identity,
    Info.plist, and CodeResources).
    """
    if stage_dir != TURNIP_STAGE_DIR:
        raise ValueError(f"Unsupported turnip stage_dir {stage_dir!r}; expected {TURNIP_STAGE_DIR!r}")
    if not turnip_bundle.is_dir() or turnip_bundle.is_symlink():
        raise ValueError(f"--turnip-bundle source must be a real directory: {turnip_bundle}")

    for rel_req in TURNIP_BUNDLE_REQUIRED_MODES:
        req_path = turnip_bundle / rel_req
        if req_path.is_symlink() or not req_path.is_file():
            raise ValueError(f"TurnipMetal.bundle missing required regular file: {rel_req}")
    identity_bytes = (turnip_bundle / "Contents/Resources/compiler.identity").read_bytes()
    if not identity_bytes.strip():
        raise ValueError("TurnipMetal.bundle Contents/Resources/compiler.identity must not be empty")

    dest_rel_root = f"{stage_dir}/{TURNIP_BUNDLE_NAME}"
    dst_bundle = overlay_root / dest_rel_root
    if dst_bundle.exists() or dst_bundle.is_symlink():
        if dst_bundle.is_dir() and not dst_bundle.is_symlink():
            shutil.rmtree(dst_bundle)
        else:
            dst_bundle.unlink()
    dst_bundle.mkdir(parents=True, exist_ok=True)

    for item in sorted(turnip_bundle.rglob("*")):
        rel_sub = item.relative_to(turnip_bundle).as_posix()
        target_rel = project_overlay.normalize_rel_path(
            f"{dest_rel_root}/{rel_sub}", label="turnip-bundle entry"
        )
        dst = overlay_root / target_rel
        if item.is_dir() and not item.is_symlink():
            dst.mkdir(parents=True, exist_ok=True)
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        if item.is_symlink():
            link_target = os.readlink(item)
            project_overlay.validate_symlink_target(link_target, target_rel)
            if dst.exists() or dst.is_symlink():
                dst.unlink()
            os.symlink(link_target, dst)
        elif item.is_file():
            shutil.copyfile(item, dst)
            mode = TURNIP_BUNDLE_REQUIRED_MODES.get(
                rel_sub, stat.S_IMODE(item.stat().st_mode) & 0o777
            )
            os.chmod(dst, mode)
        else:
            raise ValueError(f"Unsupported special file in --turnip-bundle: {item}")

    return dest_rel_root


def stage_bundle_overlay_dir(
    bundle_src: Path,
    overlay_root: Path,
    *,
    stage_dir: str = "System/Library/Extensions",
    turnip_bundle: Path | None = None,
    air_cache_dir: Path | None = None,
    air_cache_pack: Path | None = None,
    provenance_json: Path | None = None,
    keep_revision: str | None = None,
) -> tuple[str, int]:
    """Populate overlay_root with the bundle, optional TurnipMetal.bundle, optional air-cache.nmpack, and .publish marker.

    When keep_revision is set (e.g. "-v124-z31"), stale entries from air_cache_dir or
    air_cache_pack whose embedded compiler revision does not match are dropped.

    Returns (marker_rel_path, packed_shader_count).
    """
    if stage_dir not in ALLOWED_STAGE_DIRS:
        raise ValueError(f"Unsupported stage_dir {stage_dir!r}; expected one of {ALLOWED_STAGE_DIRS}")
    if air_cache_dir is not None and air_cache_pack is not None:
        raise ValueError("Specify at most one of air_cache_dir or air_cache_pack")

    if overlay_root.exists():
        shutil.rmtree(overlay_root)
    parent = overlay_root / stage_dir
    parent.mkdir(parents=True, exist_ok=True)

    dst_bundle = parent / BUNDLE_NAME
    shutil.copytree(bundle_src, dst_bundle, symlinks=True)

    shader_count = 0
    if air_cache_dir is not None or air_cache_pack is not None:
        res_dir = dst_bundle / "Contents" / "Resources"
        res_dir.mkdir(parents=True, exist_ok=True)
        pack_dst = res_dir / "air-cache.nmpack"
        if air_cache_dir is not None:
            shader_count, _, _ = pack_air_cache_dir(
                air_cache_dir, pack_dst, keep_revision=keep_revision
            )
        else:
            assert air_cache_pack is not None
            if keep_revision is not None:
                shader_count, _, _, _, _ = filter_air_cache_pack(
                    air_cache_pack, pack_dst, keep_revision=keep_revision
                )
            else:
                shader_count = verify_air_cache_pack(air_cache_pack)
                shutil.copy2(air_cache_pack, pack_dst)
        os.chmod(pack_dst, 0o644)
        if provenance_json is not None:
            prov_dst = res_dir / "air-cache.provenance.json"
            shutil.copy2(provenance_json, prov_dst)
            os.chmod(prov_dst, 0o644)

    marker = parent / PUBLISH_MARKER_NAME
    marker.write_bytes(b"")
    os.chmod(marker, 0o644)

    if turnip_bundle is not None:
        stage_turnip_bundle(turnip_bundle, overlay_root)

    return f"{stage_dir}/{PUBLISH_MARKER_NAME}", shader_count


def _no_sudo_apfs_builder(req: project_overlay.ApfsBuildRequest) -> None:
    import apfs_macos
    import build_volumes

    build_volumes.project_mounts(req.recipe)
    build_volumes.empty(req.output_disk, req.size_mib << 20)
    apfs_macos.format_volume(req.output_disk, req.volume_label, req.volume_uuid)
    with apfs_macos.attach_raw(req.output_disk, readonly=False) as (_, _, vol_dev):
        if not vol_dev:
            raise RuntimeError(f"{req.output_disk}: no APFS volume device after format")
        with tempfile.TemporaryDirectory(prefix="muyu-proj-mnt-") as td:
            mnt = Path(td) / "m"
            mnt.mkdir()
            subprocess.run(["diskutil", "mount", "-mountPoint", str(mnt), vol_dev], check=True)
            try:
                subprocess.run(
                    ["tar", "-C", str(mnt), "-p", "--no-mac-metadata", "--xattrs", "--no-fflags", "-xf", str(req.overlay_tar)],
                    check=True,
                )
                for name in apfs_macos.APFS["cleanup"]:
                    clutter = mnt / name
                    if clutter.is_symlink() or clutter.is_file():
                        clutter.unlink(missing_ok=True)
                    elif clutter.is_dir():
                        shutil.rmtree(clutter, ignore_errors=True)
            finally:
                subprocess.run(["diskutil", "unmount", str(mnt)], check=True)
    apfs_macos.check_volume(req.output_disk)
    with apfs_macos.attach_raw(req.output_disk, readonly=True) as (_, _, vol_dev):
        with tempfile.TemporaryDirectory(prefix="muyu-proj-verify-") as td:
            mnt = Path(td) / "m"
            mnt.mkdir()
            subprocess.run(["diskutil", "mount", "-mountPoint", str(mnt), vol_dev], check=True)
            try:
                with tarfile.open(req.overlay_tar) as tar:
                    for member in tar.getmembers():
                        rel = member.name.removeprefix("./").lstrip("/")
                        if not rel:
                            continue
                        target = mnt / rel
                        st = target.lstat()
                        if member.issym():
                            if not stat.S_ISLNK(st.st_mode) or os.readlink(target) != member.linkname:
                                raise RuntimeError(f"verify: symlink mismatch at {rel}")
                        elif member.isfile():
                            if not stat.S_ISREG(st.st_mode):
                                raise RuntimeError(f"verify: expected regular file at {rel}")
                            extracted = tar.extractfile(member)
                            if extracted is None or target.read_bytes() != extracted.read():
                                raise RuntimeError(f"verify: content mismatch at {rel}")
                            if stat.S_IMODE(st.st_mode) != (member.mode & 0o7777):
                                raise RuntimeError(f"verify: mode mismatch at {rel}")
                if not (mnt / project_overlay.PROJECT_MOUNTS_FILE).is_file():
                    raise RuntimeError("verify: missing .project-mounts")
            finally:
                subprocess.run(["diskutil", "unmount", str(mnt)], check=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bundle", type=Path, default=None)
    ap.add_argument(
        "--turnip-bundle",
        type=Path,
        default=None,
        help=(
            "Optional TurnipMetal.bundle directory to stage side-by-side at "
            "System/Library/Extensions/TurnipMetal.bundle"
        ),
    )
    ap.add_argument("--build-id", default=None)
    ap.add_argument("--seed", type=Path, default=None)
    ap.add_argument("--base-trustcache", type=Path, default=None)
    ap.add_argument("--out-dir", type=Path, default=None)
    ap.add_argument("--tag", default=None)
    ap.add_argument(
        "--stage-dir",
        choices=ALLOWED_STAGE_DIRS,
        default="System/Library/Extensions",
        help="Target mount dir in project overlay (default: System/Library/Extensions for Plan A)",
    )
    ap.add_argument(
        "--pagesize",
        type=int,
        choices=ALLOWED_PAGESIZES,
        default=16384,
        help="Project overlay CodeDirectory page size enforcement (default: 16384; use 4096 for legacy 4k)",
    )
    ap.add_argument(
        "--extra-file",
        action="append",
        default=[],
        metavar="SRC:DEST_REL[:MODE]",
        help=(
            "Repeatable extra regular file to stage beneath an allowed overlay mount prefix "
            f"({', '.join(ALLOWED_EXTRA_MOUNT_PREFIXES)}). Rejects DISALLOWED_SHARED_DIRS and Library/Preferences."
        ),
    )
    ap.add_argument(
        "--extra-dir",
        action="append",
        default=[],
        metavar="SRC:DEST_REL",
        help=(
            "Repeatable extra directory tree to stage beneath an allowed overlay mount prefix "
            f"({', '.join(ALLOWED_EXTRA_MOUNT_PREFIXES)}). Rejects DISALLOWED_SHARED_DIRS and Library/Preferences."
        ),
    )
    ap.add_argument(
        "--sync-disabled-jobs",
        action="store_true",
        help=(
            "Stage image/disabled-jobs, image/bringup/project-links.sh, and "
            "System/Library/LaunchDaemons/org.muyu.project-links.plist into the read-only Project Overlay "
            "so live macos_data volumes disable crash-looping daemons without altering SHNGSEED2"
        ),
    )
    ap.add_argument(
        "--disabled-jobs",
        type=Path,
        default=None,
        help="Custom disabled-jobs manifest path (implies --sync-disabled-jobs)",
    )
    ap.add_argument("--air-cache-dir", type=Path, default=None, help="Directory of *.nmir3 blobs to pack into air-cache.nmpack")
    ap.add_argument("--air-cache-pack", type=Path, default=None, help="Pre-packed NMAIRPK1 file to embed or filter into air-cache.nmpack")
    ap.add_argument("--provenance-json", type=Path, default=None, help="Optional provenance.json placed next to air-cache.nmpack")
    ap.add_argument(
        "--keep-revision",
        "--revision-filter",
        dest="keep_revision",
        default=None,
        help="Keep only NMAC entries whose compiler revision contains this tag (e.g. -v124-z31); drops stale entries",
    )
    ap.add_argument(
        "--pack-only-out",
        type=Path,
        default=None,
        help="Write a standalone filtered/packed NMAIRPK1 file without building a full project overlay image",
    )
    args = ap.parse_args()

    if args.air_cache_dir is not None and args.air_cache_pack is not None:
        ap.error("Specify at most one of --air-cache-dir or --air-cache-pack")

    if args.pack_only_out is not None:
        out_pack = args.pack_only_out.resolve()
        if args.air_cache_pack is not None:
            if args.keep_revision is not None:
                kept, dropped, out_bytes, out_sha, dropped_revs = filter_air_cache_pack(
                    args.air_cache_pack, out_pack, keep_revision=args.keep_revision
                )
                print(f"keepRevision={args.keep_revision}")
                print(f"kept={kept} dropped={dropped} bytes={out_bytes} sha256={out_sha}")
                if dropped_revs:
                    print(f"droppedRevisions={dropped_revs}")
            else:
                kept = verify_air_cache_pack(args.air_cache_pack)
                out_pack.parent.mkdir(parents=True, exist_ok=True)
                if args.air_cache_pack.resolve() != out_pack:
                    try:
                        shutil.copy2(args.air_cache_pack, out_pack)
                    except shutil.SameFileError:
                        pass
                out_sha = hashlib.sha256(out_pack.read_bytes()).hexdigest()
                print(f"kept={kept} dropped=0 bytes={out_pack.stat().st_size} sha256={out_sha}")
        elif args.air_cache_dir is not None:
            kept, out_bytes, out_sha = pack_air_cache_dir(
                args.air_cache_dir, out_pack, keep_revision=args.keep_revision
            )
            if args.keep_revision is not None:
                print(f"keepRevision={args.keep_revision}")
            print(f"kept={kept} bytes={out_bytes} sha256={out_sha}")
        else:
            ap.error("--pack-only-out requires --air-cache-dir or --air-cache-pack")
        return 0

    missing = [
        flag for flag, val in (
            ("--bundle", args.bundle),
            ("--build-id", args.build_id),
            ("--seed", args.seed),
            ("--base-trustcache", args.base_trustcache),
            ("--out-dir", args.out_dir),
            ("--tag", args.tag),
        )
        if val is None
    ]
    if missing:
        ap.error(f"Missing required arguments for overlay build: {', '.join(missing)}")

    import packed_ramdisk

    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    src_dir = out_dir / f"overlay-{args.tag}-src"
    marker_rel, shader_count = stage_bundle_overlay_dir(
        args.bundle,
        src_dir,
        stage_dir=args.stage_dir,
        turnip_bundle=args.turnip_bundle,
        air_cache_dir=args.air_cache_dir,
        air_cache_pack=args.air_cache_pack,
        provenance_json=args.provenance_json,
        keep_revision=args.keep_revision,
    )
    extra_files = list(args.extra_file)
    if args.sync_disabled_jobs or args.disabled_jobs is not None:
        extra_files.extend(build_disabled_jobs_extra_files(args.disabled_jobs))
    reserved_paths = {f"{args.stage_dir}/{BUNDLE_NAME}", marker_rel}
    base_mounts = [args.stage_dir]
    if args.turnip_bundle is not None:
        reserved_paths.add(f"{TURNIP_STAGE_DIR}/{TURNIP_BUNDLE_NAME}")
        base_mounts.append(TURNIP_STAGE_DIR)
    extra_mounts = stage_extra_entries(
        src_dir,
        extra_files=extra_files,
        extra_dirs=args.extra_dir,
        reserved_paths=reserved_paths,
    )
    all_mounts = sorted(set([*base_mounts, *extra_mounts]))

    res = project_overlay.pack_project_dbdisk(
        src_dir,
        mounts=all_mounts,
        required_markers=[marker_rel],
        pagesize=args.pagesize,
        build_id=args.build_id,
        base_trustcache_blob=args.base_trustcache.read_bytes(),
        data_seed_path=args.seed,
        apfs_builder=_no_sudo_apfs_builder,
    )
    assert res.dbdisk_bytes is not None
    proj_img = out_dir / f"scratch-project-{args.tag}.img"
    proj_img.write_bytes(res.dbdisk_bytes)
    tc_path = out_dir / f"apple-gpu-nmv2-{args.tag}.trustcache"
    tc_path.write_bytes(res.trustcache_bytes)
    (out_dir / f"manifest-{args.tag}.json").write_bytes(res.manifest_bytes)
    (out_dir / f"budget-{args.tag}.json").write_bytes(res.budget_bytes)

    comb_img = out_dir / f"combined-{args.tag}.img"
    seed_bytes = args.seed.read_bytes()
    comb_img.write_bytes(seed_bytes + res.dbdisk_bytes)

    parts = packed_ramdisk.split(comb_img.read_bytes())
    assert len(parts) == 2
    assert parts[0] == seed_bytes, "Seed bytes mutated!"
    l0, e0 = packed_ramdisk.regions(parts[0])
    print(f"stageDir={args.stage_dir}")
    if args.turnip_bundle is not None:
        print(f"turnipBundle={TURNIP_STAGE_DIR}/{TURNIP_BUNDLE_NAME}")
    print(f"mounts={','.join(all_mounts)}")
    print(f"pagesize={args.pagesize}")
    print(f"airCacheEntries={shader_count}")
    if args.keep_revision is not None:
        print(f"keepRevision={args.keep_revision}")
    print(f"seedIdentity={packed_ramdisk.seed_identity(l0, e0)}")
    print(f"combined={comb_img} ({comb_img.stat().st_size} bytes)")
    print(f"trustcache={tc_path} ({tc_path.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
