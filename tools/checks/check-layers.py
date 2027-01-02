#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate layers.toml classification coverage and optionally check L0 drift against upstream clones.

Usage:
  python3 tools/checks/check-layers.py [--info | --strict] [--refs-dir DIR] [--json]

By default (--info), reports layer counts and L0 upstream-vs-local drift without failing on drift
(allowing incremental migration while W2 renames L0 paths back). Unclassified tracked files always fail
in --strict mode and warn in --info mode.
"""
from __future__ import annotations

import argparse
from collections import Counter
import fnmatch
import json
import os
from pathlib import Path
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]


def git_ls_files(root: Path) -> list[str]:
    out = subprocess.check_output(["git", "-C", str(root), "ls-files"], text=True)
    return [line for line in out.splitlines() if line]


def git_ls_blobs(root: Path) -> dict[str, str]:
    out = subprocess.check_output(["git", "-C", str(root), "ls-files", "-s"], text=True)
    blobs: dict[str, str] = {}
    for line in out.splitlines():
        meta, path = line.split("\t", 1)
        blobs[path] = meta.split()[1]
    return blobs


def match_glob(path: str, pattern: str) -> bool:
    if pattern.endswith("/**"):
        prefix = pattern[:-3]
        return path == prefix or path.startswith(prefix + "/")
    return fnmatch.fnmatchcase(path, pattern)


def classify_paths(paths: list[str], rules: list[dict]) -> tuple[dict[str, dict], list[str]]:
    classified: dict[str, dict] = {}
    unclassified: list[str] = []
    for path in paths:
        matched = None
        for rule in rules:
            if any(match_glob(path, g) for g in rule.get("globs", [])):
                matched = rule
                break
        if matched is None:
            unclassified.append(path)
        else:
            classified[path] = matched
    return classified, unclassified


def check_l0_drift(root: Path, manifest: dict, classified: dict[str, dict], refs_dir: Path | None) -> list[dict]:
    """Compare L0 rules against pinned upstream commits when local clones exist."""
    results: list[dict] = []
    if refs_dir is None or not refs_dir.is_dir():
        return results
    upstreams = manifest.get("upstreams", {})
    our_blobs = git_ls_blobs(root)
    for rule in manifest.get("rules", []):
        if rule.get("layer") != "L0":
            continue
        up_key = rule.get("upstream")
        up_info = upstreams.get(up_key, {}) if up_key else {}
        local_ref = up_info.get("local_ref")
        if not local_ref:
            continue
        up_path = refs_dir / local_ref
        if not up_path.is_dir():
            results.append({"rule": rule["id"], "status": "ref-missing", "ref": local_ref})
            continue
        commit = rule.get("upstream_commit")
        if not commit:
            results.append({"rule": rule["id"], "status": "no-pin"})
            continue
        try:
            tree_out = subprocess.check_output(
                ["git", "-C", str(up_path), "ls-tree", "-r", commit],
                text=True,
                stderr=subprocess.DEVNULL,
            )
        except subprocess.CalledProcessError:
            results.append({"rule": rule["id"], "status": "commit-missing", "commit": commit})
            continue
        up_blobs = {}
        for line in tree_out.splitlines():
            meta, p = line.split("\t", 1)
            up_blobs[p] = meta.split()[2]
        rule_files = [p for p, r in classified.items() if r["id"] == rule["id"]]
        exact = 0
        drifted = 0
        local_only = 0
        prefix = ""
        if rule["id"] == "l0-adreno740-kmd":
            prefix = "drivers/soc/gpu/drivers/Adreno740/"
        for p in rule_files:
            rel = p[len(prefix):] if prefix and p.startswith(prefix) else p
            if rel in up_blobs:
                if up_blobs[rel] == our_blobs.get(p):
                    exact += 1
                else:
                    drifted += 1
            else:
                local_only += 1
        results.append({
            "rule": rule["id"],
            "upstream": up_key,
            "commit": commit[:12],
            "files": len(rule_files),
            "exact": exact,
            "drifted": drifted,
            "local_only": local_only,
            "has_patch_queue": bool(rule.get("patch_queue")),
            "status": "ok" if drifted == 0 else "drift",
        })
    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, default=ROOT / "layers.toml")
    parser.add_argument("--refs-dir", type=Path, default=None, help="Directory holding local upstream clones")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--info", action="store_true", help="Non-blocking report (default)")
    mode.add_argument("--strict", action="store_true", help="Fail on unclassified files or L0 drift")
    parser.add_argument("--json", action="store_true", help="Emit JSON summary")
    args = parser.parse_args()

    refs_dir = args.refs_dir
    if refs_dir is None and os.environ.get("MUYU_REFS_DIR"):
        refs_dir = Path(os.environ["MUYU_REFS_DIR"]).expanduser()

    manifest = tomllib.loads(args.manifest.read_text(encoding="utf-8"))
    rules = manifest.get("rules", [])
    if not rules:
        print("layers.toml has no [[rules]]", file=sys.stderr)
        return 1

    tracked = git_ls_files(ROOT)
    classified, unclassified = classify_paths(tracked, rules)
    counts = Counter(r["layer"] for r in classified.values())
    drift = check_l0_drift(ROOT, manifest, classified, refs_dir)
    refs = manifest.get("references", {})

    summary = {
        "total_tracked": len(tracked),
        "counts": {"L0": counts["L0"], "L1": counts["L1"], "L2": counts["L2"]},
        "unclassified": unclassified,
        "references": sorted(refs.keys()),
        "l0_drift": drift,
    }

    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print(
            f"layers: total={len(tracked)} L0={counts['L0']} L1={counts['L1']} L2={counts['L2']} "
            f"unclassified={len(unclassified)} refs={len(refs)}"
        )
        if unclassified:
            sample = ", ".join(unclassified[:10])
            print(f"layers: unclassified sample: {sample}", file=sys.stderr)
        for item in drift:
            if item["status"] in ("ok", "drift"):
                print(
                    f"  L0 {item['rule']} ({item['upstream']}@{item['commit']}): "
                    f"exact={item['exact']} drifted={item['drifted']} local_only={item['local_only']} "
                    f"patch_queue={item['has_patch_queue']}"
                )
            else:
                print(f"  L0 {item['rule']}: {item['status']}")

    if unclassified:
        return 1 if args.strict else 0
    if args.strict and any(item["status"] == "drift" and not item.get("has_patch_queue") for item in drift):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
