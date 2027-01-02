#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Three-way per-file upstream sync engine for xiaomipad7pro-macos.

For each path present in any of (base, theirs, ours):
  - Excluded paths (SoC-specific dirs / config globs) -> skipped
  - ours unchanged (ours == base)   -> take theirs (add/modify/delete)
  - theirs unchanged (theirs == base) -> keep ours
  - both changed identically (ours == theirs) -> keep ours (already converged)
  - both changed differently -> run `git merge-file` (3-way text merge)
      * clean exit (0) -> write merged output
      * conflict (>0)  -> record conflict cleanly and optionally write markers
  - binary files changed on both sides -> record binary conflict

Usage:
  python3 tools/upstream-sync/sync.py --base DIR --theirs DIR --ours DIR \
      [--exclude GLOB ...] [--config TOML] [--dry-run | --apply] [--json]
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import fnmatch
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib


@dataclass
class SyncAction:
    path: str
    kind: str  # take_theirs | keep_ours | converged | merged | conflict | delete_theirs | excluded
    detail: str = ""


@dataclass
class SyncReport:
    actions: list[SyncAction] = field(default_factory=list)

    @property
    def conflicts(self) -> list[SyncAction]:
        return [a for a in self.actions if a.kind == "conflict"]

    def summary(self) -> dict[str, int]:
        counts: dict[str, int] = {}
        for a in self.actions:
            counts[a.kind] = counts.get(a.kind, 0) + 1
        return counts

    def to_dict(self) -> dict:
        return {
            "summary": self.summary(),
            "conflicts": [{"path": c.path, "detail": c.detail} for c in self.conflicts],
            "actions": [{"path": a.path, "kind": a.kind, "detail": a.detail} for a in self.actions],
        }


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def is_binary(data: bytes) -> bool:
    return b"\x00" in data[:8192]


def is_excluded(rel: str, patterns: list[str]) -> bool:
    for pat in patterns:
        if pat.endswith("/**"):
            prefix = pat[:-3]
            if rel == prefix or rel.startswith(prefix + "/"):
                return True
        elif fnmatch.fnmatchcase(rel, pat):
            return True
    return False


def collect_files(root: Path) -> set[str]:
    if not root.is_dir():
        return set()
    files: set[str] = set()
    for p in root.rglob("*"):
        if not p.is_symlink() and p.is_file() and ".git" not in p.parts:
            files.add(p.relative_to(root).as_posix())
    return files


def merge_three_way_bytes(ours: bytes, base: bytes, theirs: bytes, label_ours: str, label_base: str, label_theirs: str) -> tuple[bool, bytes]:
    """Run git merge-file on raw byte buffers. Returns (is_clean, merged_bytes)."""
    with tempfile.TemporaryDirectory() as td:
        tdir = Path(td)
        p_ours = tdir / "ours"
        p_base = tdir / "base"
        p_theirs = tdir / "theirs"
        p_ours.write_bytes(ours)
        p_base.write_bytes(base)
        p_theirs.write_bytes(theirs)
        res = subprocess.run(
            [
                "git",
                "merge-file",
                "-p",
                "-L",
                label_ours,
                "-L",
                label_base,
                "-L",
                label_theirs,
                str(p_ours),
                str(p_base),
                str(p_theirs),
            ],
            capture_output=True,
        )
        if res.returncode == 0:
            return True, res.stdout
        if res.returncode > 0 and res.returncode < 128:
            return False, res.stdout
        raise RuntimeError(f"git merge-file failed ({res.returncode}): {res.stderr.decode(errors='replace')}")


def run_sync(
    base_dir: Path,
    theirs_dir: Path,
    ours_dir: Path,
    *,
    excludes: list[str] | None = None,
    apply_changes: bool = False,
    write_conflict_markers: bool = False,
) -> SyncReport:
    patterns = list(excludes or [])
    all_paths = sorted(collect_files(base_dir) | collect_files(theirs_dir) | collect_files(ours_dir))
    report = SyncReport()

    for rel in all_paths:
        if is_excluded(rel, patterns):
            report.actions.append(SyncAction(rel, "excluded", "matched exclude rule"))
            continue

        p_base = base_dir / rel
        p_theirs = theirs_dir / rel
        p_ours = ours_dir / rel

        d_base = p_base.read_bytes() if p_base.is_file() else None
        d_theirs = p_theirs.read_bytes() if p_theirs.is_file() else None
        d_ours = p_ours.read_bytes() if p_ours.is_file() else None

        h_base = sha256_bytes(d_base) if d_base is not None else None
        h_theirs = sha256_bytes(d_theirs) if d_theirs is not None else None
        h_ours = sha256_bytes(d_ours) if d_ours is not None else None

        if h_ours == h_theirs:
            if h_ours != h_base:
                report.actions.append(SyncAction(rel, "converged", "ours and theirs match"))
            else:
                report.actions.append(SyncAction(rel, "keep_ours", "unchanged everywhere"))
            continue

        if h_theirs == h_base:
            report.actions.append(SyncAction(rel, "keep_ours", "theirs unchanged"))
            continue

        if h_ours == h_base:
            if d_theirs is None:
                report.actions.append(SyncAction(rel, "delete_theirs", "deleted upstream; ours unchanged"))
                if apply_changes and p_ours.exists():
                    p_ours.unlink()
            else:
                report.actions.append(SyncAction(rel, "take_theirs", "ours unchanged"))
                if apply_changes:
                    p_ours.parent.mkdir(parents=True, exist_ok=True)
                    p_ours.write_bytes(d_theirs)
            continue

        # Both sides diverged relative to base.
        if d_ours is None or d_theirs is None:
            report.actions.append(SyncAction(rel, "conflict", "modify/delete conflict"))
            continue

        if is_binary(d_ours) or is_binary(d_theirs) or (d_base is not None and is_binary(d_base)):
            report.actions.append(SyncAction(rel, "conflict", "binary conflict"))
            continue

        clean, merged = merge_three_way_bytes(
            d_ours,
            d_base if d_base is not None else b"",
            d_theirs,
            "ours",
            "base",
            "theirs",
        )
        if clean:
            report.actions.append(SyncAction(rel, "merged", "clean 3-way merge"))
            if apply_changes:
                p_ours.parent.mkdir(parents=True, exist_ok=True)
                p_ours.write_bytes(merged)
        else:
            report.actions.append(SyncAction(rel, "conflict", "text merge conflict"))
            if apply_changes and write_conflict_markers:
                p_ours.parent.mkdir(parents=True, exist_ok=True)
                p_ours.write_bytes(merged)

    return report


def load_config_excludes(config_path: Path | None) -> list[str]:
    if config_path is None:
        return []
    data = tomllib.loads(config_path.read_text(encoding="utf-8"))
    excludes = data.get("exclude", [])
    if not isinstance(excludes, list) or not all(isinstance(x, str) for x in excludes):
        raise ValueError(f"{config_path}: 'exclude' must be a list of glob strings")
    return excludes


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, required=True, help="Fork-point base tree")
    parser.add_argument("--theirs", type=Path, required=True, help="New upstream tree")
    parser.add_argument("--ours", type=Path, required=True, help="Local repository tree")
    parser.add_argument("--exclude", action="append", default=[], help="Glob pattern to exclude (repeatable)")
    parser.add_argument("--config", type=Path, default=None, help="Optional TOML config with exclude = [...]")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="Plan only without writing files (default)")
    mode.add_argument("--apply", action="store_true", help="Write merged changes into --ours")
    parser.add_argument("--write-markers", action="store_true", help="With --apply, write conflict markers")
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    args = parser.parse_args()

    excludes = load_config_excludes(args.config) + list(args.exclude)
    report = run_sync(
        args.base,
        args.theirs,
        args.ours,
        excludes=excludes,
        apply_changes=args.apply,
        write_conflict_markers=args.write_markers,
    )

    if args.json:
        print(json.dumps(report.to_dict(), indent=2))
    else:
        print(f"upstream-sync summary: {report.summary()}")
        for c in report.conflicts:
            print(f"  CONFLICT {c.path}: {c.detail}")
    return 1 if report.conflicts else 0


if __name__ == "__main__":
    sys.exit(main())
