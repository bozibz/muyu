#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check tracked Python syntax and repository TOML contracts."""
import argparse
from pathlib import Path
import subprocess
import re
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]


def validate_toml(path, data):
    rel = path.relative_to(ROOT).as_posix()
    if rel.startswith("pins/") and rel.endswith(".lock.toml"):
        if not isinstance(data, dict) or not data:
            raise ValueError(f"{rel}: expected a non-empty TOML table")
        def walk(value, key="root"):
            if isinstance(value, dict):
                for child_key, child in value.items():
                    if child_key in ("commit", "server_sha256") and child is not None:
                        if not isinstance(child, str) or not re.fullmatch(r"[0-9a-fA-F]{40}|[0-9a-fA-F]{64}", child):
                            raise ValueError(f"{rel}: invalid {key}.{child_key}")
                    if child_key == "url" and child is not None:
                        if not isinstance(child, str) or not child.startswith(("https://", "http://", "git@")):
                            raise ValueError(f"{rel}: invalid {key}.url")
                    walk(child, f"{key}.{child_key}")
            elif isinstance(value, list):
                for index, child in enumerate(value):
                    walk(child, f"{key}[{index}]")
        walk(data)
        return
    if rel == "boards/muyu/board.toml":
        if not isinstance(data.get("payload"), dict) or not isinstance(data.get("display"), dict):
            raise ValueError(f"{rel}: expected [payload] and [display] contracts")
        return
    if rel == "porting.toml":
        if data.get("schema_version") != 2 or not isinstance(data.get("device"), dict):
            raise ValueError(f"{rel}: expected schema_version=2 and [device]")
        if not isinstance(data.get("area"), list) or not data["area"]:
            raise ValueError(f"{rel}: expected one or more [[area]] entries")
        for index, area in enumerate(data["area"]):
            if not isinstance(area, dict) or not isinstance(area.get("id"), str) or not isinstance(area.get("status"), str):
                raise ValueError(f"{rel}: area {index} requires string id and status")


def self_test():
    validate_toml(ROOT / "pins/kernel.lock.toml", {"xnu": {"commit": "a"*40}})
    try:
        validate_toml(ROOT / "porting.toml", {"schema_version": 0})
    except ValueError:
        print("Repository integrity self-test passed")
        return 0
    raise AssertionError("invalid TOML contract was accepted")


def _is_python_script(path):
    if path.suffix == ".py":
        return True
    if path.suffix or not path.is_file():
        return False
    try:
        first = path.read_bytes().split(b"\n", 1)[0]
    except OSError:
        return False
    return first.startswith(b"#!") and b"python" in first


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    if parser.parse_args().self_test:
        return self_test()
    tracked = subprocess.check_output(["git", "ls-files", "-co", "--exclude-standard", "-z"], cwd=ROOT, text=True).split("\0")
    python_files = [ROOT / f for f in tracked if f and _is_python_script(ROOT / f)]
    toml_files = [ROOT / f for f in tracked if
                  (f.startswith("pins/") and f.endswith(".lock.toml")) or f.endswith(("ORIGIN.toml", "CLASSIFICATION.toml")) or f in ("boards/muyu/gop.toml", "image/system-macos.toml") or
                  f in ("boards/muyu/board.toml", "porting.toml", "docs/wifi/wifi-history.toml")]
    failures = 0
    for path in python_files:
        try:
            compile(path.read_bytes(), str(path), "exec")
        except (OSError, SyntaxError, UnicodeError) as error:
            print(f"{path.relative_to(ROOT)}: {error}", file=sys.stderr)
            failures += 1
    for path in toml_files:
        try:
            validate_toml(path, tomllib.loads(path.read_text(encoding="utf-8")))
        except (OSError, UnicodeError, tomllib.TOMLDecodeError, ValueError) as error:
            print(f"{path.relative_to(ROOT)}: {error}", file=sys.stderr)
            failures += 1
    print(f"{len(python_files)} Python files, {len(toml_files)} TOML files, {failures} failures")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
