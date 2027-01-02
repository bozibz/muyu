#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Deploy NativeAdrenoMetalV2.bundle (+ optional clean air-cache.nmpack) over USB-NCM SSH.

Host-side guarantees:
  - Verifies local binary SHA-256 against optional --expected-sha and refuses unchanged --old-sha.
  - Verifies macOS host codesign Page size (default: 16384 for mixed16k) and signature integrity.
  - Validates optional --nmpack (NMAIRPK1 structure + optional --require-nmpack-revision).

Tablet-side guarantees:
  - Uses ONLY /bin/sh builtins plus shasum, tar, mv, cp, rm, sync (ZERO python3 or CLT shims!).
  - Stages inside a hidden sibling directory on the target filesystem, verifies staged SHA-256,
    backs up the previous bundle outside System/Library/Extensions, swaps atomically with
    automatic rollback on mv failure, and hard-verifies final tablet shasum -a 256 == host SHA-256.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile

BUNDLE_NAME = "NativeAdrenoMetalV2.bundle"
BIN_REL = Path("Contents/MacOS/NativeAdrenoMetalV2")
NMPACK_REL = Path("Contents/Resources/air-cache.nmpack")
DEFAULT_INSTALL_DIR = "/System/Library/Extensions"
DEFAULT_STAGE_PARENT = "/tmp"
DEFAULT_BACKUP_PATH = "/private/var/tmp/NativeAdrenoMetalV2.backup"
ALLOWED_PAGESIZES = (4096, 16384)

NMAC_MAGIC = 0x43414D4E
NMAC_HEADER_BYTES = 128
NMAC_REV_LEN_OFFSET = 20
NMAC_MAX_REV_LEN = 256
PACK_MAGIC = b"NMAIRPK1"
K_PACK_MAX_ENTRIES = 1 << 20

FORBIDDEN_REMOTE_TOKENS = (
    "python3",
    "python",
    "strings",
    "clang",
    "xcodebuild",
    "xcrun",
    "codesign",
    "otool",
    "nm ",
    "git ",
    "awk",
    "sed",
    "perl",
)

HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def normalize_sha256(value: str, flag: str) -> str:
    norm = value.strip().lower()
    if not HEX64_RE.fullmatch(norm):
        raise ValueError(f"{flag} must be a 64-character hex SHA-256 digest, got {value!r}")
    return norm


def validate_nmpack_file(pack_path: Path, *, require_revision: str | None = None) -> tuple[int, str]:
    """Validate NMAIRPK1 structure and optional required revision tag on every entry."""
    data = pack_path.read_bytes()
    if len(data) < 16 or data[:8] != PACK_MAGIC:
        raise ValueError(f"{pack_path}: bad NMAIRPK1 header")
    count, reserved = struct.unpack_from("<II", data, 8)
    if reserved != 0 or count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"{pack_path}: invalid NMAIRPK1 count={count} reserved={reserved}")
    table_end = 16 + count * 48
    if table_end > len(data):
        raise ValueError(f"{pack_path}: NMAIRPK1 index table truncated")

    prev_key: bytes | None = None
    for i in range(count):
        key = data[16 + i * 48 : 16 + i * 48 + 32]
        off, sz = struct.unpack_from("<QQ", data, 16 + i * 48 + 32)
        if prev_key is not None and key <= prev_key:
            raise ValueError(f"{pack_path}: NMAIRPK1 keys not strictly sorted at index {i}")
        prev_key = key
        if off < table_end or sz < NMAC_HEADER_BYTES or off + sz > len(data):
            raise ValueError(f"{pack_path}: NMAIRPK1 entry {i} out of bounds (off={off}, sz={sz})")
        magic = struct.unpack_from("<I", data, off)[0]
        if magic != NMAC_MAGIC:
            raise ValueError(f"{pack_path}: NMAIRPK1 entry {i} bad NMAC magic 0x{magic:08x}")
        if data[off + 64 : off + 96] != key:
            raise ValueError(f"{pack_path}: NMAIRPK1 entry {i} embedded key mismatch")
        if require_revision is not None:
            rev_len = struct.unpack_from("<I", data, off + NMAC_REV_LEN_OFFSET)[0]
            if rev_len == 0 or rev_len > NMAC_MAX_REV_LEN or off + NMAC_HEADER_BYTES + rev_len > off + sz:
                raise ValueError(f"{pack_path}: entry {i} missing compiler revision (required {require_revision!r})")
            raw_rev = data[off + NMAC_HEADER_BYTES : off + NMAC_HEADER_BYTES + rev_len]
            if b"\x00" in raw_rev:
                raise ValueError(f"{pack_path}: entry {i} compiler revision contains NUL byte")
            try:
                rev = raw_rev.decode("ascii")
            except UnicodeDecodeError as exc:
                raise ValueError(f"{pack_path}: entry {i} has non-ASCII compiler revision") from exc
            if not all(32 <= ord(ch) < 127 for ch in rev):
                raise ValueError(f"{pack_path}: entry {i} compiler revision contains non-printable ASCII")
            if require_revision not in rev:
                raise ValueError(
                    f"{pack_path}: entry {i} revision {rev!r} does not contain required {require_revision!r}"
                )

    return count, hashlib.sha256(data).hexdigest()


def _validate_stage_name(stage_name: str) -> None:
    if (
        not stage_name
        or stage_name in (".", "..")
        or "/" in stage_name
        or "\\" in stage_name
        or any(ch.isspace() for ch in stage_name)
    ):
        raise ValueError(f"Invalid stage_name: {stage_name!r}")


def verify_host_codesign(bundle_dir: Path, pagesize: int = 16384) -> str:
    """Verify codesign integrity and Page size on the macOS host (NEVER on the tablet).

    Returns the extracted CDHash string.
    """
    if pagesize not in ALLOWED_PAGESIZES:
        raise ValueError(f"Unsupported pagesize {pagesize}; expected one of {ALLOWED_PAGESIZES}")
    bin_path = bundle_dir / BIN_REL
    if not bin_path.is_file():
        raise FileNotFoundError(f"Missing bundle executable: {bin_path}")

    expected_page = f"Page size={pagesize}"
    cdhash = ""
    for target in (bin_path, bundle_dir):
        desc = subprocess.run(
            ["codesign", "-d", "--verbose=4", str(target)],
            capture_output=True,
            text=True,
            check=False,
        )
        combined = desc.stderr + "\n" + desc.stdout
        if desc.returncode != 0:
            raise RuntimeError(f"Host codesign inspect failed for {target}:\n{combined.strip()}")
        lines = [ln.strip() for ln in combined.splitlines()]
        if expected_page not in lines:
            raise ValueError(f"Expected exact line {expected_page!r} on {target}, got:\n{combined.strip()}")
        if target == bundle_dir:
            for ln in lines:
                if ln.startswith("CDHash="):
                    cdhash = ln.split("=", 1)[1].strip()
                    break

    verify = subprocess.run(
        ["codesign", "--verify", "--deep", "--strict", str(bundle_dir)],
        capture_output=True,
        text=True,
        check=False,
    )
    if verify.returncode != 0:
        raise RuntimeError(
            f"Host codesign --verify --deep --strict failed for {bundle_dir}:\n"
            f"{(verify.stderr + verify.stdout).strip()}"
        )

    return cdhash


def stage_and_resign_bundle_with_nmpack(
    bundle_dir: Path,
    nmpack_path: Path,
    stage_root: Path,
    *,
    pagesize: int = 16384,
) -> tuple[Path, str]:
    """Copy bundle_dir into stage_root, embed air-cache.nmpack, re-sign, and re-verify."""
    staged_bundle = stage_root / BUNDLE_NAME
    if staged_bundle.exists():
        shutil.rmtree(staged_bundle)
    shutil.copytree(bundle_dir, staged_bundle, symlinks=True)
    res_dir = staged_bundle / "Contents" / "Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    dst_nmpack = staged_bundle / NMPACK_REL
    shutil.copy2(nmpack_path, dst_nmpack)
    os.chmod(dst_nmpack, 0o644)

    sign = subprocess.run(
        ["codesign", "--force", "--sign", "-", "--pagesize", str(pagesize), str(staged_bundle)],
        capture_output=True,
        text=True,
        check=False,
    )
    if sign.returncode != 0:
        raise RuntimeError(
            f"Host codesign re-sign failed for {staged_bundle}:\n"
            f"{(sign.stderr + sign.stdout).strip()}"
        )
    new_cdhash = verify_host_codesign(staged_bundle, pagesize=pagesize)
    return staged_bundle, new_cdhash


def verify_local_inputs(
    bundle_dir: Path,
    *,
    expected_sha: str | None = None,
    old_sha: str | None = None,
    nmpack_path: Path | None = None,
    resign_with_nmpack: bool = False,
    pagesize: int = 16384,
    require_nmpack_revision: str | None = None,
    skip_codesign: bool = False,
) -> dict[str, object]:
    """Validate local bundle, binary SHA-256, host codesign pagesize, and optional nmpack.

    Refuses to inject an external --nmpack post-codesign unless resign_with_nmpack=True,
    preventing broken sealed bundle signatures on the tablet.
    """
    bundle_dir = bundle_dir.resolve()
    bin_path = bundle_dir / BIN_REL
    if not bin_path.is_file():
        raise FileNotFoundError(f"Missing bundle executable: {bin_path}")

    host_sha = sha256_file(bin_path)
    norm_expected = normalize_sha256(expected_sha, "--expected-sha") if expected_sha else None
    norm_old = normalize_sha256(old_sha, "--old-sha") if old_sha else None

    if norm_expected is not None and host_sha != norm_expected:
        raise ValueError(f"Host binary SHA-256 {host_sha} != --expected-sha {norm_expected}")
    if norm_old is not None and host_sha == norm_old:
        raise ValueError(f"Host binary SHA-256 {host_sha} matches --old-sha (refusing no-op deploy)")

    cdhash = ""
    if not skip_codesign:
        cdhash = verify_host_codesign(bundle_dir, pagesize=pagesize)

    nmpack_sha: str | None = None
    nmpack_entries = 0
    if nmpack_path is not None:
        if not resign_with_nmpack:
            raise ValueError(
                "Refusing to inject --nmpack post-codesign (would break sealed bundle signature). "
                "Either embed air-cache.nmpack and re-sign the bundle first, or pass --resign-with-nmpack."
            )
        nmpack_path = nmpack_path.resolve()
        if not nmpack_path.is_file():
            raise FileNotFoundError(f"Missing nmpack file: {nmpack_path}")
        nmpack_entries, nmpack_sha = validate_nmpack_file(
            nmpack_path, require_revision=require_nmpack_revision
        )
    else:
        embedded = bundle_dir / NMPACK_REL
        if embedded.is_file():
            nmpack_entries, nmpack_sha = validate_nmpack_file(
                embedded, require_revision=require_nmpack_revision
            )

    return {
        "bundle_dir": bundle_dir,
        "bin_path": bin_path,
        "host_sha": host_sha,
        "expected_sha": norm_expected,
        "old_sha": norm_old,
        "pagesize": pagesize,
        "cdhash": cdhash,
        "nmpack_path": nmpack_path.resolve() if nmpack_path is not None else None,
        "nmpack_entries": nmpack_entries,
        "nmpack_sha": nmpack_sha,
    }


def build_bundle_tar_bytes(
    bundle_dir: Path,
    stage_name: str,
) -> bytes:
    """Build a deterministic POSIX tar stream from an already-signed bundle directory.

    Excludes AppleDouble (._*) and .DS_Store clutter. Does not mutate bundle contents
    post-codesign.
    """
    _validate_stage_name(stage_name)

    buf = io.BytesIO()
    bundle_root_arc = f"{stage_name}/{BUNDLE_NAME}"
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        def _add_dir(arcname: str) -> None:
            ti = tarfile.TarInfo(arcname)
            ti.type = tarfile.DIRTYPE
            ti.mode = 0o755
            ti.uid = 0
            ti.gid = 0
            ti.mtime = 0
            tf.addfile(ti)

        def _add_file(arcname: str, data: bytes, mode: int) -> None:
            ti = tarfile.TarInfo(arcname)
            ti.type = tarfile.REGTYPE
            ti.size = len(data)
            ti.mode = mode
            ti.uid = 0
            ti.gid = 0
            ti.mtime = 0
            tf.addfile(ti, io.BytesIO(data))

        _add_dir(stage_name)
        _add_dir(bundle_root_arc)

        added_dirs = {stage_name, bundle_root_arc}

        for root, dirs, files in os.walk(bundle_dir):
            dirs[:] = sorted(d for d in dirs if not d.startswith("._"))
            rel_root = Path(root).relative_to(bundle_dir)
            for d in dirs:
                arc_d = f"{bundle_root_arc}/{(rel_root / d).as_posix()}"
                if arc_d not in added_dirs:
                    _add_dir(arc_d)
                    added_dirs.add(arc_d)
            for fname in sorted(files):
                if fname.startswith("._") or fname == ".DS_Store":
                    continue
                src_p = Path(root) / fname
                rel_p = (rel_root / fname).as_posix()
                arc_f = f"{bundle_root_arc}/{rel_p}"
                st = src_p.lstat()
                if stat.S_ISLNK(st.st_mode):
                    ti = tarfile.TarInfo(arc_f)
                    ti.type = tarfile.SYMTYPE
                    ti.linkname = os.readlink(src_p)
                    ti.mode = 0o777
                    ti.uid = 0
                    ti.gid = 0
                    ti.mtime = 0
                    tf.addfile(ti)
                elif stat.S_ISREG(st.st_mode):
                    mode = 0o755 if (rel_p == BIN_REL.as_posix() or (st.st_mode & 0o111)) else 0o644
                    _add_file(arc_f, src_p.read_bytes(), mode)

    return buf.getvalue()


def assert_remote_script_clean(script: str) -> None:
    """Reject any Xcode CLT shim or interpreter invocation in the tablet-side script."""
    lower = script.lower()
    for line in lower.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        for token in FORBIDDEN_REMOTE_TOKENS:
            if token.endswith(" "):
                if re.search(rf"(?<![\w/.-]){re.escape(token.strip())}(?![\w.-])", stripped):
                    raise AssertionError(f"Forbidden tablet command {token.strip()!r} in line: {line}")
            elif re.search(rf"(?<![\w/.-]){re.escape(token)}(?![\w.-])", stripped):
                raise AssertionError(f"Forbidden tablet command {token!r} in line: {line}")


def build_remote_install_script(
    *,
    stage_parent: str,
    stage_name: str,
    install_dir: str,
    backup_path: str,
    host_sha: str,
    old_sha: str | None = None,
    nmpack_sha: str | None = None,
    use_sudo: bool = False,
) -> str:
    """Build a POSIX /bin/sh remote install script using zero CLT shims or python3."""
    _validate_stage_name(stage_name)
    p = "sudo " if use_sudo else ""
    q_stage_parent = shlex.quote(stage_parent)
    q_stage_dir = shlex.quote(f"{stage_parent.rstrip('/')}/{stage_name}")
    q_stage_bundle = shlex.quote(f"{stage_parent.rstrip('/')}/{stage_name}/{BUNDLE_NAME}")
    q_install_dir = shlex.quote(install_dir.rstrip("/"))
    q_live_bundle = shlex.quote(f"{install_dir.rstrip('/')}/{BUNDLE_NAME}")
    q_live_bin = shlex.quote(f"{install_dir.rstrip('/')}/{BUNDLE_NAME}/{BIN_REL.as_posix()}")
    q_new_bundle = shlex.quote(f"{install_dir.rstrip('/')}/.{BUNDLE_NAME}.new.{stage_name}")
    q_new_bin = shlex.quote(f"{install_dir.rstrip('/')}/.{BUNDLE_NAME}.new.{stage_name}/{BIN_REL.as_posix()}")
    q_new_nmpack = shlex.quote(f"{install_dir.rstrip('/')}/.{BUNDLE_NAME}.new.{stage_name}/{NMPACK_REL.as_posix()}")
    q_prev_slot = shlex.quote(f"{install_dir.rstrip('/')}/.{BUNDLE_NAME}.prev.{stage_name}")
    q_backup = shlex.quote(backup_path)
    q_host_sha = shlex.quote(host_sha)
    q_old_sha = shlex.quote(old_sha or "")
    q_nmpack_sha = shlex.quote(nmpack_sha or "")
    q_stage_nmpack = shlex.quote(f"{stage_parent.rstrip('/')}/{stage_name}/{BUNDLE_NAME}/{NMPACK_REL.as_posix()}")
    q_live_nmpack = shlex.quote(f"{install_dir.rstrip('/')}/{BUNDLE_NAME}/{NMPACK_REL.as_posix()}")

    lines = [
        "set -eu",
        f"STAGE_PARENT={q_stage_parent}",
        f"STAGE_DIR={q_stage_dir}",
        f"STAGE_BUNDLE={q_stage_bundle}",
        f"INSTALL_DIR={q_install_dir}",
        f"LIVE_BUNDLE={q_live_bundle}",
        f"LIVE_BIN={q_live_bin}",
        f"NEW_BUNDLE={q_new_bundle}",
        f"NEW_BIN={q_new_bin}",
        f"NEW_NMPACK={q_new_nmpack}",
        f"PREV_SLOT={q_prev_slot}",
        f"BACKUP_PATH={q_backup}",
        f"HOST_SHA={q_host_sha}",
        f"OLD_SHA={q_old_sha}",
        f"NMPACK_SHA={q_nmpack_sha}",
        "SWAPPED_OLD=0",
        "rollback_and_exit() {",
        '  _code="$1"',
        '  _msg="$2"',
        '  echo "ERROR=$_msg"',
        '  if [ "$SWAPPED_OLD" = "1" ] && [ -d "$PREV_SLOT" ]; then',
        f'    {p}rm -rf "$LIVE_BUNDLE"',
        f'    {p}mv "$PREV_SLOT" "$LIVE_BUNDLE"',
        '    sync',
        '    echo "ROLLED_BACK=1"',
        '  fi',
        f'  {p}rm -rf "$STAGE_DIR"',
        '  exit "$_code"',
        "}",
        'CUR_SHA=""',
        'if [ -f "$LIVE_BIN" ]; then',
        f'  set -- $({p}shasum -a 256 "$LIVE_BIN")',
        '  CUR_SHA="$1"',
        '  echo "TABLET_OLD_SHA=$CUR_SHA"',
        '  if [ -n "$OLD_SHA" ] && [ "$CUR_SHA" != "$OLD_SHA" ]; then',
        '    echo "ERROR=old_sha_mismatch expected=$OLD_SHA actual=$CUR_SHA"',
        '    exit 11',
        '  fi',
        'elif [ -n "$OLD_SHA" ]; then',
        '  echo "ERROR=live_binary_missing path=$LIVE_BIN"',
        '  exit 12',
        'fi',
        f'{p}rm -rf "$STAGE_DIR"',
        f'{p}tar -xf - -C "$STAGE_PARENT"',
        'if [ ! -f "$STAGE_BUNDLE/Contents/MacOS/NativeAdrenoMetalV2" ]; then',
        '  echo "ERROR=staged_binary_missing"',
        f'  {p}rm -rf "$STAGE_DIR"',
        '  exit 13',
        'fi',
        f'set -- $({p}shasum -a 256 "$STAGE_BUNDLE/Contents/MacOS/NativeAdrenoMetalV2")',
        'STAGE_SHA="$1"',
        'if [ "$STAGE_SHA" != "$HOST_SHA" ]; then',
        '  echo "ERROR=staged_sha_mismatch expected=$HOST_SHA actual=$STAGE_SHA"',
        f'  {p}rm -rf "$STAGE_DIR"',
        '  exit 14',
        'fi',
        'if [ -n "$NMPACK_SHA" ]; then',
        f'  if [ ! -f {q_stage_nmpack} ]; then',
        '    echo "ERROR=staged_nmpack_missing"',
        f'    {p}rm -rf "$STAGE_DIR"',
        '    exit 15',
        '  fi',
        f'  set -- $({p}shasum -a 256 {q_stage_nmpack})',
        '  STAGE_NP_SHA="$1"',
        '  if [ "$STAGE_NP_SHA" != "$NMPACK_SHA" ]; then',
        '    echo "ERROR=staged_nmpack_sha_mismatch expected=$NMPACK_SHA actual=$STAGE_NP_SHA"',
        f'    {p}rm -rf "$STAGE_DIR"',
        '    exit 16',
        '  fi',
        'fi',
        f'{p}rm -rf "$NEW_BUNDLE" "$PREV_SLOT"',
        f'{p}cp -R "$STAGE_BUNDLE" "$NEW_BUNDLE"',
        f'set -- $({p}shasum -a 256 "$NEW_BIN")',
        'NEW_SHA="$1"',
        'if [ "$NEW_SHA" != "$HOST_SHA" ]; then',
        '  echo "ERROR=target_stage_sha_mismatch expected=$HOST_SHA actual=$NEW_SHA"',
        f'  {p}rm -rf "$NEW_BUNDLE" "$STAGE_DIR"',
        '  exit 17',
        'fi',
        'if [ -n "$NMPACK_SHA" ]; then',
        '  if [ ! -f "$NEW_NMPACK" ]; then',
        '    echo "ERROR=target_stage_nmpack_missing"',
        f'    {p}rm -rf "$NEW_BUNDLE" "$STAGE_DIR"',
        '    exit 22',
        '  fi',
        f'  set -- $({p}shasum -a 256 "$NEW_NMPACK")',
        '  NEW_NP_SHA="$1"',
        '  if [ "$NEW_NP_SHA" != "$NMPACK_SHA" ]; then',
        '    echo "ERROR=target_stage_nmpack_sha_mismatch expected=$NMPACK_SHA actual=$NEW_NP_SHA"',
        f'    {p}rm -rf "$NEW_BUNDLE" "$STAGE_DIR"',
        '    exit 23',
        '  fi',
        'fi',
        'if [ -d "$LIVE_BUNDLE" ]; then',
        f'  {p}rm -rf "$BACKUP_PATH"',
        f'  {p}cp -R "$LIVE_BUNDLE" "$BACKUP_PATH"',
        '  sync',
        f'  {p}mv "$LIVE_BUNDLE" "$PREV_SLOT"',
        '  SWAPPED_OLD=1',
        f'  if ! {p}mv "$NEW_BUNDLE" "$LIVE_BUNDLE"; then',
        f'    {p}mv "$PREV_SLOT" "$LIVE_BUNDLE"',
        f'    {p}rm -rf "$NEW_BUNDLE" "$STAGE_DIR"',
        '    echo "ERROR=atomic_swap_failed_rolled_back"',
        '    exit 18',
        '  fi',
        'else',
        f'  {p}mv "$NEW_BUNDLE" "$LIVE_BUNDLE"',
        'fi',
        'sync',
        f'set -- $({p}shasum -a 256 "$LIVE_BIN")',
        'FINAL_SHA="$1"',
        'if [ "$FINAL_SHA" != "$HOST_SHA" ]; then',
        '  rollback_and_exit 19 "final_sha_mismatch expected=$HOST_SHA actual=$FINAL_SHA"',
        'fi',
        'if [ -n "$OLD_SHA" ] && [ "$FINAL_SHA" = "$OLD_SHA" ]; then',
        '  rollback_and_exit 20 "final_sha_unchanged sha=$FINAL_SHA"',
        'fi',
        'if [ -n "$NMPACK_SHA" ]; then',
        f'  if [ ! -f {q_live_nmpack} ]; then',
        '    rollback_and_exit 21 "final_nmpack_missing"',
        '  fi',
        f'  set -- $({p}shasum -a 256 {q_live_nmpack})',
        '  FINAL_NP_SHA="$1"',
        '  if [ "$FINAL_NP_SHA" != "$NMPACK_SHA" ]; then',
        '    rollback_and_exit 21 "final_nmpack_sha_mismatch expected=$NMPACK_SHA actual=$FINAL_NP_SHA"',
        '  fi',
        '  echo "TABLET_NMPACK_SHA=$FINAL_NP_SHA"',
        'fi',
        'if [ "$SWAPPED_OLD" = "1" ]; then',
        f'  {p}rm -rf "$PREV_SLOT"',
        'fi',
        f'{p}rm -rf "$STAGE_DIR"',
        'echo "TABLET_NEW_SHA=$FINAL_SHA"',
        'echo "BACKUP_PATH=$BACKUP_PATH"',
        'echo "DEPLOY_NMV2_OK=1"',
    ]
    script = "\n".join(lines) + "\n"
    assert_remote_script_clean(script)
    return script


def build_ssh_command(
    target: str,
    remote_script: str,
    *,
    port: int | None = None,
    identity: Path | None = None,
    ssh_opts: list[str] | None = None,
) -> list[str]:
    if not target or target.startswith("-") or any(ch.isspace() for ch in target):
        raise ValueError(f"Invalid SSH target: {target!r}")
    cmd = ["ssh", "-o", "BatchMode=no", "-o", "StrictHostKeyChecking=accept-new"]
    if port is not None:
        cmd.extend(["-p", str(port)])
    if identity is not None:
        cmd.extend(["-i", str(identity)])
    for opt in ssh_opts or ():
        cmd.extend(["-o", opt])
    cmd.append(target)
    cmd.append(f"/bin/sh -c {shlex.quote(remote_script)}")
    return cmd


def _make_synthetic_nmpack(path: Path, rev: str) -> str:
    rev_b = rev.encode("ascii")
    payload = rev_b + b"ir3data"
    hdr = bytearray(128)
    struct.pack_into("<I", hdr, 0, NMAC_MAGIC)
    struct.pack_into("<I", hdr, 16, len(payload))
    struct.pack_into("<I", hdr, 20, len(rev_b))
    key = hashlib.sha256(rev_b).digest()
    hdr[64:96] = key
    blob = bytes(hdr) + payload
    table_end = 16 + 48
    out = PACK_MAGIC + struct.pack("<II", 1, 0) + key + struct.pack("<QQ", table_end, len(blob)) + blob
    path.write_bytes(out)
    return hashlib.sha256(out).hexdigest()


def run_self_test() -> int:
    """Offline self-test covering SHA gates, tar stream, nmpack validation, and CLT-free script."""
    with tempfile.TemporaryDirectory(prefix="deploy-nmv2-selftest-") as td:
        root = Path(td)
        bundle = root / BUNDLE_NAME
        (bundle / "Contents/MacOS").mkdir(parents=True)
        (bundle / "Contents/Info.plist").write_text("<plist/>", encoding="utf-8")
        (bundle / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(b"new-nmv2-binary-v124-z31")
        (bundle / "Contents/._Info.plist").write_bytes(b"junk")

        old_sha = hashlib.sha256(b"old-nmv2-binary-v122").hexdigest()
        new_sha = hashlib.sha256(b"new-nmv2-binary-v124-z31").hexdigest()

        # 1. Valid local verification (codesign mocked via skip_codesign in offline self-test).
        info = verify_local_inputs(
            bundle,
            expected_sha=new_sha,
            old_sha=old_sha,
            pagesize=16384,
            skip_codesign=True,
        )
        assert info["host_sha"] == new_sha

        # 2. Mismatched --expected-sha must fail.
        try:
            verify_local_inputs(bundle, expected_sha=old_sha, skip_codesign=True)
        except ValueError:
            pass
        else:
            raise AssertionError("expected_sha mismatch was accepted")

        # 3. Unchanged --old-sha must fail.
        try:
            verify_local_inputs(bundle, old_sha=new_sha, skip_codesign=True)
        except ValueError:
            pass
        else:
            raise AssertionError("unchanged old_sha was accepted")

        # 4. nmpack injection refused without --resign-with-nmpack; validated when enabled.
        nmpack = root / "air-cache.nmpack"
        nmpack_sha = _make_synthetic_nmpack(nmpack, "air-to-nir-v124-z31-ns2-tc0")
        try:
            verify_local_inputs(
                bundle,
                expected_sha=new_sha,
                old_sha=old_sha,
                nmpack_path=nmpack,
                require_nmpack_revision="-v124-z31",
                skip_codesign=True,
            )
        except ValueError:
            pass
        else:
            raise AssertionError("post-codesign nmpack injection without --resign-with-nmpack was accepted")

        info_np = verify_local_inputs(
            bundle,
            expected_sha=new_sha,
            old_sha=old_sha,
            nmpack_path=nmpack,
            resign_with_nmpack=True,
            require_nmpack_revision="-v124-z31",
            skip_codesign=True,
        )
        assert info_np["nmpack_sha"] == nmpack_sha
        stale_pack = root / "stale.nmpack"
        _make_synthetic_nmpack(stale_pack, "air-to-nir-v122-ns2-tc0")
        try:
            verify_local_inputs(
                bundle,
                nmpack_path=stale_pack,
                resign_with_nmpack=True,
                require_nmpack_revision="-v124-z31",
                skip_codesign=True,
            )
        except ValueError:
            pass
        else:
            raise AssertionError("stale nmpack revision was accepted")

        # 5. Tar stream excludes ._ AppleDouble files and preserves bundle layout cleanly.
        (bundle / "Contents/Resources").mkdir(parents=True, exist_ok=True)
        (bundle / "Contents/Resources/air-cache.nmpack").write_bytes(nmpack.read_bytes())
        stage_name = "nmv2-stage-selftest"
        tar_bytes = build_bundle_tar_bytes(bundle, stage_name)
        with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:") as tf:
            names = tf.getnames()
            assert f"{stage_name}/{BUNDLE_NAME}/Contents/MacOS/NativeAdrenoMetalV2" in names
            assert f"{stage_name}/{BUNDLE_NAME}/Contents/Resources/air-cache.nmpack" in names
            assert not any("/._" in n for n in names), f"AppleDouble leaked into tar: {names}"

        # 6. Remote /bin/sh script contains zero CLT shims or python3 and keeps PREV_SLOT until verified.
        script = build_remote_install_script(
            stage_parent=DEFAULT_STAGE_PARENT,
            stage_name=stage_name,
            install_dir=DEFAULT_INSTALL_DIR,
            backup_path=DEFAULT_BACKUP_PATH,
            host_sha=new_sha,
            old_sha=old_sha,
            nmpack_sha=nmpack_sha,
            use_sudo=True,
        )
        assert_remote_script_clean(script)
        assert "sudo shasum -a 256" in script
        assert script.index("FINAL_NP_SHA=") < script.index('rm -rf "$PREV_SLOT"')

        # 7. assert_remote_script_clean rejects python3 and strings; target rejects leading '-'.
        for bad in ("python3 -c 'print(1)'", "strings /tmp/bin"):
            try:
                assert_remote_script_clean(bad)
            except AssertionError:
                pass
            else:
                raise AssertionError(f"forbidden command accepted: {bad}")
        try:
            build_ssh_command("-oProxyCommand=bad", script)
        except ValueError:
            pass
        else:
            raise AssertionError("target starting with '-' was accepted")
        try:
            build_remote_install_script(
                stage_parent=DEFAULT_STAGE_PARENT,
                stage_name="../escape",
                install_dir=DEFAULT_INSTALL_DIR,
                backup_path=DEFAULT_BACKUP_PATH,
                host_sha=new_sha,
            )
        except ValueError:
            pass
        else:
            raise AssertionError("invalid stage_name was accepted")

        # 8. IPv6 link-local and IPv4 SSH command formatting.
        cmd_v6 = build_ssh_command("root@fe80::1%en5", script)
        assert "root@fe80::1%en5" in cmd_v6
        cmd_v4 = build_ssh_command("root@169.254.77.2", script, port=22)
        assert "root@169.254.77.2" in cmd_v4 and "-p" in cmd_v4

    print("deploy-nmv2-usb self-test PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="Run offline unit self-test and exit")
    ap.add_argument("--dry-run", action="store_true", help="Validate locally and print SSH plan without connecting")
    ap.add_argument("--target", default=None, help="SSH target, e.g. root@fe80::...%%en5 or root@169.254.77.2")
    ap.add_argument("--bundle", type=Path, default=None, help="Path to signed NativeAdrenoMetalV2.bundle")
    ap.add_argument(
        "--nmpack",
        type=Path,
        default=None,
        help="Optional clean NMAIRPK1 air-cache.nmpack (requires --resign-with-nmpack to preserve codesign seal)",
    )
    ap.add_argument(
        "--resign-with-nmpack",
        action="store_true",
        help="Copy --bundle to a temp dir, embed --nmpack, re-sign with --pagesize, and re-verify before streaming",
    )
    ap.add_argument(
        "--require-nmpack-revision",
        default=None,
        help="Fail locally if any nmpack entry lacks this compiler revision substring (e.g. -v124-z31)",
    )
    ap.add_argument("--expected-sha", default=None, help="Required SHA-256 of local NativeAdrenoMetalV2 binary")
    ap.add_argument("--old-sha", default=None, help="Expected previous tablet SHA-256 (deploy verifies it changes)")
    ap.add_argument(
        "--pagesize",
        type=int,
        choices=ALLOWED_PAGESIZES,
        default=16384,
        help="Required macOS host codesign Page size (default: 16384 for mixed16k)",
    )
    ap.add_argument("--install-dir", default=DEFAULT_INSTALL_DIR, help=f"Tablet parent dir (default: {DEFAULT_INSTALL_DIR})")
    ap.add_argument("--stage-parent", default=DEFAULT_STAGE_PARENT, help=f"Tablet staging parent dir (default: {DEFAULT_STAGE_PARENT})")
    ap.add_argument("--backup-path", default=DEFAULT_BACKUP_PATH, help=f"Tablet backup bundle path (default: {DEFAULT_BACKUP_PATH})")
    ap.add_argument("--port", type=int, default=None, help="Optional SSH port")
    ap.add_argument("--identity", type=Path, default=None, help="Optional SSH identity file")
    ap.add_argument("--ssh-opt", action="append", default=[], help="Extra ssh -o KEY=VAL option (repeatable)")
    ap.add_argument("--sudo", action="store_true", help="Prefix tablet-side mutating commands with sudo")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.bundle is None or args.target is None:
        ap.error("--target and --bundle are required (unless --self-test is used)")

    info = verify_local_inputs(
        args.bundle,
        expected_sha=args.expected_sha,
        old_sha=args.old_sha,
        nmpack_path=args.nmpack,
        resign_with_nmpack=args.resign_with_nmpack,
        pagesize=args.pagesize,
        require_nmpack_revision=args.require_nmpack_revision,
    )
    pre_resign_sha = str(info["host_sha"])
    host_sha = pre_resign_sha
    old_sha = info["old_sha"]
    nmpack_sha = info["nmpack_sha"]
    old_cdhash = str(info["cdhash"])
    cdhash = old_cdhash
    resigned = info["nmpack_path"] is not None

    if resigned:
        with tempfile.TemporaryDirectory(prefix="nmv2-resign-") as td:
            staged_bundle, cdhash = stage_and_resign_bundle_with_nmpack(
                Path(str(info["bundle_dir"])),
                info["nmpack_path"],  # type: ignore[arg-type]
                Path(td),
                pagesize=args.pagesize,
            )
            host_sha = sha256_file(staged_bundle / BIN_REL)
            if old_sha and host_sha == old_sha:
                raise ValueError(
                    f"Post-resign binary SHA-256 {host_sha} matches --old-sha (refusing no-op deploy)"
                )
            stage_name = f"nmv2-stage-{host_sha[:12]}-{os.getpid()}"
            tar_bytes = build_bundle_tar_bytes(staged_bundle, stage_name)
    else:
        stage_name = f"nmv2-stage-{host_sha[:12]}-{os.getpid()}"
        tar_bytes = build_bundle_tar_bytes(Path(str(info["bundle_dir"])), stage_name)

    remote_script = build_remote_install_script(
        stage_parent=args.stage_parent,
        stage_name=stage_name,
        install_dir=args.install_dir,
        backup_path=args.backup_path,
        host_sha=host_sha,
        old_sha=str(old_sha) if old_sha else None,
        nmpack_sha=str(nmpack_sha) if nmpack_sha else None,
        use_sudo=args.sudo,
    )
    ssh_cmd = build_ssh_command(
        args.target,
        remote_script,
        port=args.port,
        identity=args.identity,
        ssh_opts=args.ssh_opt,
    )

    if resigned:
        print(f"HOST_PRE_RESIGN_SHA={pre_resign_sha}")
    print(f"HOST_SHA={host_sha}")
    print(f"HOST_CODESIGN_PAGESIZE={info['pagesize']}")
    if resigned and old_cdhash:
        print(f"HOST_OLD_CDHASH={old_cdhash}")
    if cdhash:
        print(f"HOST_CDHASH={cdhash}")
    if resigned:
        print("WARNING=bundle_resigned_for_nmpack_update_trustcache_if_enforced")
    if info["nmpack_sha"]:
        print(f"HOST_NMPACK_SHA={info['nmpack_sha']} entries={info['nmpack_entries']}")
    print(f"TAR_BYTES={len(tar_bytes)}")
    print(f"TARGET={args.target}")
    print(f"INSTALL_PATH={args.install_dir.rstrip('/')}/{BUNDLE_NAME}")
    print(f"BACKUP_PATH={args.backup_path}")
    print("REMOTE_CLT_SHIMS=none")

    if args.dry_run:
        print("DRY_RUN=1")
        print("--- remote /bin/sh script ---")
        print(remote_script, end="")
        return 0

    proc = subprocess.run(
        ssh_cmd,
        input=tar_bytes,
        capture_output=True,
        check=False,
    )
    stdout_text = proc.stdout.decode("utf-8", errors="replace")
    stderr_text = proc.stderr.decode("utf-8", errors="replace")
    if stdout_text:
        print(stdout_text, end="")
    if stderr_text:
        print(stderr_text, file=sys.stderr, end="")
    if proc.returncode != 0:
        print(f"ERROR=ssh_deploy_failed rc={proc.returncode}", file=sys.stderr)
        return proc.returncode

    if f"TABLET_NEW_SHA={host_sha}" not in stdout_text or "DEPLOY_NMV2_OK=1" not in stdout_text:
        print(f"ERROR=missing_tablet_sha_confirmation expected={host_sha}", file=sys.stderr)
        return 30
    if old_sha and f"TABLET_NEW_SHA={old_sha}" in stdout_text:
        print(f"ERROR=tablet_sha_unchanged sha={old_sha}", file=sys.stderr)
        return 31
    if nmpack_sha and f"TABLET_NMPACK_SHA={nmpack_sha}" not in stdout_text:
        print(f"ERROR=missing_tablet_nmpack_confirmation expected={nmpack_sha}", file=sys.stderr)
        return 32
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
