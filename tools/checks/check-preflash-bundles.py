#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only pre-flash verification for external BOOT-27ff.BIN / BOOT.BIN bundles."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import sys

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_EXTERNAL_DIR = Path.home() / "muyu-build/latest"
HEX64_RE = re.compile(r"^[0-9a-fA-F]{64}$")
DRAM_GIB_CHOICES = (8, 12, 16)
UNIVERSAL_STAGING_MODE = "universal-staging"


def resolve_external_dir(explicit: Path | None = None) -> Path:
    if explicit is not None:
        return explicit.expanduser()
    env = os.environ.get("MUYU_PREFLASH_DIR") or os.environ.get("MUYU_BUILD_DIR")
    if env:
        return Path(env).expanduser()
    return DEFAULT_EXTERNAL_DIR


def _resolve_dtb(external_dir: Path, explicit_dtb: Path | None) -> Path | None:
    if explicit_dtb is not None:
        return explicit_dtb.expanduser()
    for rel in ("boot-inputs/muyu-abl.dtb", "inputs/muyu-stock-abl.dtb"):
        candidate = external_dir / rel
        if candidate.is_file():
            return candidate
    return None


def _sha256_file(path: Path) -> str:
    with path.open("rb") as fh:
        return hashlib.file_digest(fh, "sha256").hexdigest()


def _resolve_manifest_input_path(raw: str, external_dir: Path, *, prefer_repo: bool = False) -> Path:
    candidate = Path(raw).expanduser()
    if candidate.is_absolute():
        return candidate
    roots = (ROOT, external_dir) if prefer_repo else (external_dir, ROOT)
    for base in roots:
        resolved = base / candidate
        if resolved.exists():
            return resolved
    return roots[0] / candidate


def _select_boot_bins(
    external_dir: Path,
    boot_bin: Path | None,
    negative_boot_bin: Path | None,
    listed_names: set[str] | None = None,
) -> tuple[Path, Path | None, str, list[Path]]:
    missing: list[Path] = []
    neg_bin: Path | None = negative_boot_bin.expanduser() if negative_boot_bin is not None else None
    if boot_bin is not None:
        pos_bin = boot_bin.expanduser()
        if not pos_bin.is_file():
            missing.append(pos_bin)
        if neg_bin is not None and not neg_bin.is_file():
            missing.append(neg_bin)
        mode = "dual" if neg_bin is not None else "single"
        return pos_bin, neg_bin, mode, missing

    if listed_names is not None:
        has_golden = "BOOT-27ff.BIN" in listed_names
        has_default = "BOOT.BIN" in listed_names
        has_16k = "BOOT-16k.BIN" in listed_names
        if has_golden and has_default:
            pos_bin = external_dir / "BOOT-27ff.BIN"
            if neg_bin is None:
                neg_bin = external_dir / "BOOT.BIN"
            mode = "dual"
        elif has_default:
            pos_bin = external_dir / "BOOT.BIN"
            mode = "single"
        elif has_golden:
            pos_bin = external_dir / "BOOT-27ff.BIN"
            mode = "single"
        elif has_16k:
            pos_bin = external_dir / "BOOT-16k.BIN"
            mode = "single"
        else:
            pos_bin = external_dir / "BOOT.BIN"
            missing.append(pos_bin)
            mode = "single"
        if not pos_bin.is_file() and pos_bin not in missing:
            missing.append(pos_bin)
        if neg_bin is not None and not neg_bin.is_file():
            missing.append(neg_bin)
        return pos_bin, neg_bin, mode, missing

    golden_bin = external_dir / "BOOT-27ff.BIN"
    default_bin = external_dir / "BOOT.BIN"
    if golden_bin.is_file() and default_bin.is_file():
        pos_bin = golden_bin
        if neg_bin is None:
            neg_bin = default_bin
        mode = "dual"
    elif default_bin.is_file():
        pos_bin = default_bin
        mode = "single"
    elif golden_bin.is_file():
        pos_bin = golden_bin
        mode = "single"
    else:
        pos_bin = default_bin
        missing.append(pos_bin)
        mode = "single"
    if neg_bin is not None and not neg_bin.is_file():
        missing.append(neg_bin)
    return pos_bin, neg_bin, mode, missing


def _verify_manifest_bundle(
    external_dir: Path,
    manifest_path: Path,
    *,
    require_external: bool,
    boot_bin: Path | None,
    negative_boot_bin: Path | None,
    expected_dram_gib: int | None = None,
) -> tuple[bool, list[str]]:
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return False, [f"FAIL reading {manifest_path}: {exc}"]
    if not isinstance(manifest, dict):
        return False, [f"FAIL invalid {manifest_path}: top-level JSON must be an object"]

    errors: list[str] = []
    missing: list[str] = []
    verified_count = 0

    git_head = manifest.get("git_head")
    if not isinstance(git_head, str) or not git_head.strip():
        errors.append("FAIL bundle-manifest.json missing non-empty 'git_head'")
    retroactive = manifest.get("retroactive")
    if not isinstance(retroactive, bool):
        errors.append("FAIL bundle-manifest.json missing boolean 'retroactive'")
    memory_mode = manifest.get("memory_mode")
    manifest_dram_gib = manifest.get("dram_gib")
    manifest_dram_size = manifest.get("dram_size")
    if expected_dram_gib is not None and memory_mode != UNIVERSAL_STAGING_MODE:
        if manifest_dram_gib is not None:
            if (
                isinstance(manifest_dram_gib, bool)
                or not isinstance(manifest_dram_gib, int)
                or manifest_dram_gib != expected_dram_gib
            ):
                errors.append(
                    f"FAIL manifest dram_gib mismatch: expected={expected_dram_gib} "
                    f"actual={manifest_dram_gib!r} (memory_mode={memory_mode!r})"
                )
        elif manifest_dram_size is not None:
            expected_bytes = expected_dram_gib * (1 << 30)
            if (
                isinstance(manifest_dram_size, bool)
                or not isinstance(manifest_dram_size, int)
                or manifest_dram_size != expected_bytes
            ):
                errors.append(
                    f"FAIL manifest dram_size mismatch: expected={expected_bytes:#x} ({expected_dram_gib} GiB) "
                    f"actual={manifest_dram_size!r} (memory_mode={memory_mode!r})"
                )

    resolved_inputs: dict[str, Path] = {}
    for key in ("memory_map", "stock_dtb", "boot_args_golden"):
        entry = manifest.get(key)
        if not isinstance(entry, dict):
            errors.append(f"FAIL bundle-manifest.json missing object '{key}'")
            continue
        raw_path = entry.get("path")
        expected_sha = entry.get("sha256")
        if not isinstance(raw_path, str) or not raw_path:
            errors.append(f"FAIL bundle-manifest.json {key} missing 'path'")
            continue
        if not isinstance(expected_sha, str) or not HEX64_RE.fullmatch(expected_sha):
            errors.append(f"FAIL bundle-manifest.json {key} has invalid 'sha256'")
            continue
        resolved = _resolve_manifest_input_path(raw_path, external_dir, prefer_repo=(key == "boot_args_golden"))
        resolved_inputs[key] = resolved
        if not resolved.is_file():
            missing.append(f"{key}:{resolved}")
            continue
        actual_sha = _sha256_file(resolved)
        if actual_sha.lower() != expected_sha.lower():
            errors.append(
                f"FAIL manifest {key} SHA-256 mismatch ({resolved}): "
                f"expected={expected_sha.lower()} actual={actual_sha.lower()}"
            )
        else:
            verified_count += 1

    raw_artifacts = manifest.get("artifacts")
    artifact_entries: list[dict] = []
    if isinstance(raw_artifacts, list):
        artifact_entries = raw_artifacts
    elif isinstance(raw_artifacts, dict):
        artifact_entries = list(raw_artifacts.values())
    else:
        errors.append("FAIL bundle-manifest.json missing 'artifacts' list")

    if not artifact_entries and isinstance(raw_artifacts, (list, dict)):
        errors.append("FAIL bundle-manifest.json 'artifacts' must not be empty")

    listed_names: set[str] = set()
    for idx, entry in enumerate(artifact_entries):
        if not isinstance(entry, dict):
            errors.append(f"FAIL bundle-manifest.json artifacts[{idx}] must be an object")
            continue
        filename = entry.get("filename")
        expected_sha = entry.get("sha256")
        if not isinstance(filename, str) or not filename:
            errors.append(f"FAIL bundle-manifest.json artifacts[{idx}] missing 'filename'")
            continue
        rel = Path(filename)
        if rel.is_absolute() or ".." in rel.parts:
            errors.append(f"FAIL bundle-manifest.json artifacts[{idx}] has unsafe filename {filename!r}")
            continue
        if not isinstance(expected_sha, str) or not HEX64_RE.fullmatch(expected_sha):
            errors.append(f"FAIL bundle-manifest.json artifact {filename!r} has invalid 'sha256'")
            continue
        listed_names.add(filename)
        artifact_path = external_dir / rel
        if not artifact_path.is_file():
            missing.append(f"artifact:{artifact_path}")
            continue
        actual_sha = _sha256_file(artifact_path)
        if actual_sha.lower() != expected_sha.lower():
            errors.append(
                f"FAIL manifest artifact {filename} SHA-256 mismatch: "
                f"expected={expected_sha.lower()} actual={actual_sha.lower()}"
            )
        else:
            verified_count += 1

    pos_bin, neg_bin, mode, boot_missing = _select_boot_bins(
        external_dir,
        boot_bin,
        negative_boot_bin,
        listed_names=None if boot_bin is not None else listed_names,
    )
    for path in boot_missing:
        tag = f"artifact:{path}"
        if tag not in missing:
            missing.append(tag)

    if errors:
        if missing and require_external:
            errors.append(f"FAIL missing required preflash file(s): {', '.join(missing)}")
        return False, errors

    if missing:
        names = ", ".join(missing)
        if require_external:
            return False, [f"FAIL missing required preflash file(s): {names}"]
        return True, [f"SKIP external preflash bundle check (missing: {names})"]

    mem_json_path = resolved_inputs["memory_map"]
    dyn = runpy.run_path(str(ROOT / "tools/muyu_memory_dynamic.py"))
    mem = runpy.run_path(str(ROOT / "tools/muyu-memory.py"))
    notes: list[str] = []
    ok = True

    try:
        # Derive expected layout from manifest's memory_map JSON (no live DTB required).
        _, layout = dyn["load_json_layout"](
            mem_json_path,
            board_dts=None,
            board_reserved=mem["board_reserved"](),
            sku_top_reserve="auto",
        )
    except (dyn["MemoryLayoutError"], OSError, json.JSONDecodeError) as exc:
        return False, [f"FAIL loading manifest memory_map {mem_json_path}: {exc}"]

    if (
        expected_dram_gib is not None
        and memory_mode != UNIVERSAL_STAGING_MODE
        and manifest_dram_gib is None
        and manifest_dram_size is None
    ):
        derived_size = layout.get("dram_size")
        expected_bytes = expected_dram_gib * (1 << 30)
        if derived_size != expected_bytes:
            actual_desc = (
                f"{derived_size // (1 << 30)} GiB"
                if isinstance(derived_size, int) and derived_size % (1 << 30) == 0
                else repr(derived_size)
            )
            return False, [
                f"FAIL legacy manifest memory_map DRAM mismatch: expected={expected_dram_gib} GiB "
                f"actual={actual_desc} (memory_mode={memory_mode!r})"
            ]

    try:
        report = dyn["verify_boot_bundle_memory"](pos_bin.read_bytes(), layout)
        dram_note = ""
        if memory_mode is not None:
            dram_note += f", memory_mode={memory_mode}"
        if manifest_dram_gib is not None:
            dram_note += f", dram_gib={manifest_dram_gib}"
        notes.append(
            f"PASS external {pos_bin.name} verified via bundle-manifest.json "
            f"(mode={mode}, retroactive={retroactive}, verified_files={verified_count}, "
            f"main_span={report['main_span']}, sku_top_reserved={report['sku_top_reserved']}{dram_note})"
        )
    except (dyn["MemoryLayoutError"], OSError) as exc:
        ok = False
        notes.append(f"FAIL external {pos_bin.name}: {exc}")

    if neg_bin is not None:
        try:
            dyn["verify_boot_bundle_memory"](neg_bin.read_bytes(), layout)
        except dyn["LayoutMismatchError"] as exc:
            notes.append(f"PASS external negative {neg_bin.name} rejected as expected: {exc}")
        except (dyn["MemoryLayoutError"], OSError) as exc:
            ok = False
            notes.append(f"FAIL external negative {neg_bin.name} unexpected error: {exc}")
        else:
            ok = False
            notes.append(f"FAIL external negative {neg_bin.name} unexpectedly passed memory verification")

    return ok, notes


def check_preflash_bundles(
    external_dir: Path,
    *,
    require_external: bool = False,
    boot_bin: Path | None = None,
    negative_boot_bin: Path | None = None,
    dtb_path: Path | None = None,
    expected_dram_gib: int | None = None,
) -> tuple[bool, list[str]]:
    """Verify BOOT bundle(s) via bundle-manifest.json (preferred) or DTB fallback.

    Modes:
      - Manifest mode: <external_dir>/bundle-manifest.json exists and --dtb is not passed.
      - Dual mode: directory contains both BOOT-27ff.BIN (positive) and BOOT.BIN (negative).
      - Single mode: directory contains only BOOT.BIN (or --boot-bin is given); negative is optional.
    """
    manifest_path = external_dir / "bundle-manifest.json"
    if dtb_path is None and manifest_path.is_file():
        return _verify_manifest_bundle(
            external_dir,
            manifest_path,
            require_external=require_external,
            boot_bin=boot_bin,
            negative_boot_bin=negative_boot_bin,
            expected_dram_gib=expected_dram_gib,
        )

    resolved_dtb = _resolve_dtb(external_dir, dtb_path)
    pos_bin, neg_bin, mode, missing = _select_boot_bins(external_dir, boot_bin, negative_boot_bin)

    if resolved_dtb is None or not resolved_dtb.is_file():
        missing.append(
            resolved_dtb
            if resolved_dtb is not None
            else external_dir / "boot-inputs/muyu-abl.dtb"
        )

    if missing:
        names = ", ".join(str(p) for p in missing)
        if require_external:
            return False, [f"FAIL missing required preflash file(s): {names}"]
        return True, [f"SKIP external preflash bundle check (missing: {names})"]

    assert resolved_dtb is not None
    dyn = runpy.run_path(str(ROOT / "tools/muyu_memory_dynamic.py"))
    mem = runpy.run_path(str(ROOT / "tools/muyu-memory.py"))
    notes: list[str] = []
    ok = True

    try:
        # Match DarwinLoader.c / MuyuMemoryFdt.c default: apply SM8635 12 GiB top 1 MiB guard.
        _, layout, _ = dyn["extract_from_fdt"](
            resolved_dtb.read_bytes(),
            board_dts=None,
            board_reserved=mem["board_reserved"](),
            sku_top_reserve="auto",
        )
    except (dyn["MemoryLayoutError"], OSError) as exc:
        return False, [f"FAIL parsing {resolved_dtb}: {exc}"]

    if expected_dram_gib is not None and layout.get("dram_size") != expected_dram_gib * (1 << 30):
        derived_size = layout.get("dram_size")
        actual_desc = (
            f"{derived_size // (1 << 30)} GiB"
            if isinstance(derived_size, int) and derived_size % (1 << 30) == 0
            else repr(derived_size)
        )
        return False, [
            f"FAIL DTB DRAM mismatch: expected={expected_dram_gib} GiB actual={actual_desc}"
        ]

    try:
        report = dyn["verify_boot_bundle_memory"](pos_bin.read_bytes(), layout)
        notes.append(
            f"PASS external {pos_bin.name} verified (mode={mode}, "
            f"main_span={report['main_span']}, sku_top_reserved={report['sku_top_reserved']})"
        )
    except (dyn["MemoryLayoutError"], OSError) as exc:
        ok = False
        notes.append(f"FAIL external {pos_bin.name}: {exc}")

    if neg_bin is not None:
        try:
            dyn["verify_boot_bundle_memory"](neg_bin.read_bytes(), layout)
        except dyn["LayoutMismatchError"] as exc:
            notes.append(f"PASS external negative {neg_bin.name} rejected as expected: {exc}")
        except (dyn["MemoryLayoutError"], OSError) as exc:
            ok = False
            notes.append(f"FAIL external negative {neg_bin.name} unexpected error: {exc}")
        else:
            ok = False
            notes.append(f"FAIL external negative {neg_bin.name} unexpectedly passed memory verification")

    return ok, notes


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--external-dir",
        type=Path,
        default=None,
        help="directory holding BOOT.BIN (single mode) or BOOT-27ff.BIN + BOOT.BIN (dual mode), "
             "plus boot-inputs/muyu-abl.dtb or inputs/muyu-stock-abl.dtb "
             "(default: $MUYU_PREFLASH_DIR, $MUYU_BUILD_DIR or ~/muyu-build/latest)",
    )
    parser.add_argument(
        "--boot-bin",
        type=Path,
        default=None,
        help="explicit BOOT.BIN to verify positively (enables single-bundle mode unless --negative-boot-bin is set)",
    )
    parser.add_argument(
        "--negative-boot-bin",
        type=Path,
        default=None,
        help="optional negative-control BOOT.BIN expected to fail memory verification",
    )
    parser.add_argument(
        "--dtb",
        type=Path,
        default=None,
        help="explicit DTB path overriding boot-inputs/muyu-abl.dtb / inputs/muyu-stock-abl.dtb",
    )
    parser.add_argument(
        "--require-external",
        action="store_true",
        help="fail instead of skipping when any external bundle/DTB file is missing",
    )
    parser.add_argument(
        "--expected-dram-gib",
        type=int,
        choices=DRAM_GIB_CHOICES,
        default=None,
        help="reject non-universal-staging manifests whose DRAM size does not match this SKU (8, 12, or 16 GiB)",
    )
    args = parser.parse_args(argv)

    ext_dir = resolve_external_dir(args.external_dir)
    ok, notes = check_preflash_bundles(
        ext_dir,
        require_external=args.require_external,
        boot_bin=args.boot_bin,
        negative_boot_bin=args.negative_boot_bin,
        dtb_path=args.dtb,
        expected_dram_gib=args.expected_dram_gib,
    )
    for line in notes:
        stream = sys.stdout if ok else sys.stderr
        print(line, file=stream)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
