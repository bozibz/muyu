#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Record reproducible build provenance JSON for a xiaomipad7pro-macos build.

Ported and adapted from UniXNU local-tools/record-build-provenance.py (commit 733ec93),
aligned with bundle-manifest.json (tools/build) and air-cache.provenance.json (commit 2b166e8).

Usage:
    tools/record-build-provenance.py LABEL --output DIR [--repo DIR]
        [--extra-repo NAME=PATH ...] [--artifact PATH ...]
        [--air-cache-provenance PATH] [--mirror DIR] [--no-toolchain] [--print]
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tomllib
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]

KNOWN_OUTPUTS = (
    "BOOT.BIN",
    "BOOT-16k.BIN",
    "muyu.fd",
    "muyu-esp.fd",
    "boot.img",
    "boot-esp.img",
    "boot-persistent.img",
    "boot-esp-persistent.img",
    "boot-16k-persistent.img",
    "boot-esp-16k-persistent.img",
    "bundle-manifest.json",
    "kernel.macho",
    "kernelcollection.bin",
    "kernelcollection-persistent.bin",
    "air-cache.nmpack",
    "air-cache.provenance.json",
)

SECRET_KEYS = frozenset({
    "unique_chip_id",
    "ecid",
    "serial",
    "serial_number",
    "password",
    "token",
    "api_key",
    "secret",
})


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def file_entry(path: Path) -> dict[str, Any]:
    if not path.is_file():
        return {"path": str(path), "present": False}
    stat = path.stat()
    return {
        "path": str(path),
        "present": True,
        "sha256": sha256_file(path),
        "bytes": stat.st_size,
        "modified": datetime.datetime.fromtimestamp(stat.st_mtime).astimezone().isoformat(timespec="seconds"),
    }


def _git(repo: Path, *args: str, binary: bool = False) -> str | bytes | None:
    try:
        result = subprocess.run(
            ["git", "-C", str(repo), *args],
            capture_output=True,
            check=False,
        )
    except OSError:
        return None
    if result.returncode != 0:
        return None
    if binary:
        return result.stdout
    return result.stdout.decode("utf-8", "replace").strip()


def repo_state(repo: Path, *, submodules: bool = True) -> dict[str, Any]:
    repo = repo.resolve()
    if not repo.exists():
        return {"path": str(repo), "present": False}
    head = _git(repo, "rev-parse", "HEAD")
    if head is None:
        return {"path": str(repo), "present": True, "is_git": False}

    state: dict[str, Any] = {
        "path": str(repo),
        "present": True,
        "is_git": True,
        "head": head,
        "branch": _git(repo, "rev-parse", "--abbrev-ref", "HEAD"),
    }

    uncommitted: list[dict[str, Any]] = []
    status_raw = _git(
        repo,
        "status",
        "--porcelain=v1",
        "-z",
        "--untracked-files=no",
        "--ignore-submodules=all",
        binary=True,
    )
    if isinstance(status_raw, bytes):
        records = [r for r in status_raw.split(b"\0") if r]
        idx = 0
        while idx < len(records):
            rec = records[idx]
            idx += 1
            code = rec[:2].decode("utf-8", "replace").strip()
            name = rec[3:].decode("utf-8", "replace")
            entry: dict[str, Any] = {"status": code, "path": name}
            if ("R" in code or "C" in code) and idx < len(records):
                entry["orig_path"] = records[idx].decode("utf-8", "replace")
                idx += 1
            target = repo / name
            if target.is_file():
                entry["sha256"] = sha256_file(target)
            uncommitted.append(entry)
    state["uncommitted"] = uncommitted

    diff_raw = _git(repo, "diff", "HEAD", "--binary", "--ignore-submodules=all", binary=True)
    state["diff_sha256"] = (
        hashlib.sha256(diff_raw).hexdigest() if isinstance(diff_raw, bytes) and diff_raw else None
    )

    untracked_raw = _git(
        repo,
        "status",
        "--porcelain=v1",
        "--untracked-files=normal",
        "--ignore-submodules=all",
    )
    if isinstance(untracked_raw, str):
        state["untracked"] = sorted(
            line[3:] for line in untracked_raw.splitlines() if line.startswith("?? ")
        )
    else:
        state["untracked"] = []

    if submodules and (repo / ".gitmodules").is_file():
        modules: list[dict[str, Any]] = []
        paths_raw = _git(repo, "config", "-f", ".gitmodules", "--get-regexp", r"submodule\..*\.path")
        if isinstance(paths_raw, str):
            for line in paths_raw.splitlines():
                parts = line.split(" ", 1)
                if len(parts) != 2:
                    continue
                sub_rel = parts[1]
                recorded_raw = _git(repo, "ls-tree", "HEAD", sub_rel)
                recorded_parts = recorded_raw.split() if isinstance(recorded_raw, str) else []
                entry = {
                    "path": sub_rel,
                    "recorded": recorded_parts[2] if len(recorded_parts) > 2 else None,
                }
                sub_dir = repo / sub_rel
                if (sub_dir / ".git").exists():
                    inner = repo_state(sub_dir, submodules=False)
                    entry.update(
                        checked_out=inner.get("head"),
                        branch=inner.get("branch"),
                        uncommitted=inner.get("uncommitted", []),
                        diff_sha256=inner.get("diff_sha256"),
                    )
                else:
                    entry["checked_out"] = None
                modules.append(entry)
        state["submodules"] = modules

    return state


def redact_secrets(value: Any, secrets: list[str] | None = None) -> tuple[Any, list[str]]:
    """Recursively replace sensitive keys with {'present': True} and record their values."""
    collected = secrets if secrets is not None else []
    if isinstance(value, dict):
        out: dict[str, Any] = {}
        for key, item in value.items():
            if key.lower() in SECRET_KEYS:
                if item not in (None, "", False):
                    collected.append(str(item))
                out[key] = {"present": bool(item)}
            else:
                out[key], _ = redact_secrets(item, collected)
        return out, collected
    if isinstance(value, list):
        return [redact_secrets(item, collected)[0] for item in value], collected
    return value, collected


def _cmd_version(*args: str) -> str | dict[str, str]:
    try:
        result = subprocess.run(list(args), capture_output=True, text=True, timeout=15, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"error": str(exc)}
    text = (result.stdout or result.stderr).strip()
    return text.splitlines()[0] if text else {"error": f"exit {result.returncode}"}


def collect_toolchain() -> dict[str, Any]:
    return {
        "macos": _cmd_version("sw_vers", "-productVersion"),
        "macos_build": _cmd_version("sw_vers", "-buildVersion"),
        "xcode": _cmd_version("xcodebuild", "-version"),
        "clang": _cmd_version("clang", "--version"),
        "swift": _cmd_version("swiftc", "--version"),
        "python": sys.version.split()[0],
        "docker": _cmd_version("docker", "--version"),
    }


def collect_pins(repo: Path) -> dict[str, str]:
    pins_dir = repo / "pins"
    if not pins_dir.is_dir():
        return {}
    return {
        p.relative_to(repo).as_posix(): sha256_file(p)
        for p in sorted(pins_dir.glob("*.lock.toml"))
    }


def load_json_if_present(path: Path | None) -> dict[str, Any] | None:
    if path is None or not path.is_file():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return {"error": str(exc), "path": str(path)}


def build_provenance_record(
    label: str,
    output: Path,
    *,
    repo: Path = REPO_ROOT,
    extra_repos: dict[str, Path] | None = None,
    artifacts: list[Path] | None = None,
    local_config: Path | None = None,
    air_cache_provenance: Path | None = None,
    include_toolchain: bool = True,
) -> tuple[dict[str, Any], list[str]]:
    output = output.resolve()
    repo = repo.resolve()
    secrets: list[str] = []

    repos: dict[str, Any] = {"main": repo_state(repo)}
    for name, rpath in sorted((extra_repos or {}).items()):
        repos[name] = repo_state(rpath)

    outputs: dict[str, Any] = {}
    for name in KNOWN_OUTPUTS:
        candidate = output / name
        if candidate.is_file():
            outputs[name] = file_entry(candidate)
    # Also include any esp-*.img files in output.
    if output.is_dir():
        for esp in sorted(output.glob("esp-*.img")):
            if esp.is_file() and esp.name not in outputs:
                outputs[esp.name] = file_entry(esp)

    local_settings: dict[str, Any] = {"present": False}
    if local_config is not None and local_config.is_file():
        parsed = tomllib.loads(local_config.read_text(encoding="utf-8"))
        redacted, _ = redact_secrets(parsed, secrets)
        local_settings = {"present": True, "path": str(local_config), "values": redacted}

    manifest_raw = load_json_if_present(output / "bundle-manifest.json")
    manifest_summary = redact_secrets(manifest_raw, secrets)[0] if manifest_raw is not None else None

    ac_prov_path = air_cache_provenance or (output / "air-cache.provenance.json")
    ac_prov_raw = load_json_if_present(ac_prov_path)
    ac_prov_summary = redact_secrets(ac_prov_raw, secrets)[0] if ac_prov_raw is not None else None

    record: dict[str, Any] = {
        "schema_version": 1,
        "label": label,
        "recorded": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "source_reference": "UniXNU local-tools/record-build-provenance.py (733ec93)",
        "repositories": repos,
        "pins": collect_pins(repo),
        "local_settings": local_settings,
        "toolchain": collect_toolchain() if include_toolchain else {"skipped": True},
        "outputs": outputs,
        "bundle_manifest": manifest_summary,
        "air_cache_provenance": ac_prov_summary,
        "artifacts": [file_entry(p) for p in (artifacts or [])],
    }
    return record, secrets


def write_record(record: dict[str, Any], targets: list[Path], secrets: list[str]) -> str:
    text = json.dumps(record, indent=2, sort_keys=True) + "\n"
    lowered = text.lower()
    for secret in secrets:
        if len(secret) >= 4 and secret.lower() in lowered:
            raise ValueError("provenance record contains redacted secret value; refusing to write")
    for target in targets:
        target.parent.mkdir(parents=True, exist_ok=True)
        tmp = target.with_name(f".{target.name}.new")
        tmp.write_text(text, encoding="utf-8")
        tmp.replace(target)
    return text


def _parse_extra_repo(item: str) -> tuple[str, Path]:
    if "=" not in item:
        raise argparse.ArgumentTypeError(f"expected NAME=PATH, got {item!r}")
    name, path = item.split("=", 1)
    if not name or not path:
        raise argparse.ArgumentTypeError(f"expected NAME=PATH, got {item!r}")
    return name, Path(path)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("label", help="Short record label, e.g. winW-final or iter-001")
    ap.add_argument("--output", type=Path, required=True, help="Build output directory")
    ap.add_argument("--repo", type=Path, default=REPO_ROOT, help="Main repository root")
    ap.add_argument("--extra-repo", action="append", default=[], help="Additional git repo as NAME=PATH")
    ap.add_argument("--artifact", type=Path, action="append", default=[], help="Extra artifact path to hash")
    ap.add_argument("--local-config", type=Path, default=None, help="Optional TOML local config to redact & record")
    ap.add_argument("--air-cache-provenance", type=Path, default=None, help="Optional air-cache.provenance.json path")
    ap.add_argument("--mirror", type=Path, default=None, help="Optional directory to mirror <label>.json into")
    ap.add_argument("--out-file", type=Path, default=None, help="Write directly to this path instead of <output>/provenance/<label>.json")
    ap.add_argument("--no-toolchain", action="store_true", help="Skip querying host toolchain versions")
    ap.add_argument("--print", dest="print_json", action="store_true", help="Print JSON to stdout")
    args = ap.parse_args(argv)

    if not args.output.is_dir():
        print(f"ERROR: build output directory does not exist: {args.output}", file=sys.stderr)
        return 2

    extra_repos: dict[str, Path] = {}
    for item in args.extra_repo:
        name, path = _parse_extra_repo(item)
        extra_repos[name] = path

    record, secrets = build_provenance_record(
        args.label,
        args.output,
        repo=args.repo,
        extra_repos=extra_repos,
        artifacts=args.artifact,
        local_config=args.local_config,
        air_cache_provenance=args.air_cache_provenance,
        include_toolchain=not args.no_toolchain,
    )

    targets: list[Path] = []
    if args.out_file is not None:
        targets.append(args.out_file)
    else:
        targets.append(args.output.resolve() / "provenance" / f"{args.label}.json")
    if args.mirror is not None:
        targets.append(args.mirror / f"{args.label}.json")

    try:
        rendered = write_record(record, targets, secrets)
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    if args.print_json:
        sys.stdout.write(rendered)
    else:
        for t in targets:
            print(t)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
