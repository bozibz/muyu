#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate pin structure and locally reproducible digests without fetching inputs."""
import argparse
import hashlib
from pathlib import Path
import re
import tomllib
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def validate(data, key=""):
    if isinstance(data, dict):
        for name, value in data.items():
            validate(value, "sha256" if key == "sha256" else name)
    elif isinstance(data, list):
        for item in data:
            validate(item, key)
    elif key in ("commit", "tree") or key.endswith("sha256"):
        width = 40 if key in ("commit", "tree") else 64
        if not isinstance(data, str) or not re.fullmatch(f"[0-9a-f]{{{width}}}", data):
            raise ValueError(f"invalid {key}")


def patch_manifest(image_tools, actual):
    expected = {}
    for tool in ("linux-apfs-rw", "apfsprogs"):
        pin = image_tools[tool]
        patches = pin.get("patches")
        hashes = pin.get("patch_sha256")
        if not isinstance(patches, list) or not all(isinstance(p, str) for p in patches):
            raise ValueError(f"{tool} invalid patch list")
        if not isinstance(hashes, dict) or set(patches) != hashes.keys():
            raise ValueError(f"{tool} patches and patch_sha256 keys differ")
        for patch in patches:
            if patch in expected:
                raise ValueError(f"duplicate APFS patch {patch}")
            digest = hashes[patch]
            if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
                raise ValueError(f"{patch} invalid SHA-256")
            expected[patch] = digest
    if actual != expected.keys():
        raise ValueError(f"APFS patches missing: {sorted(expected.keys() - actual)}, "
                         f"unlisted: {sorted(actual - expected.keys())}")
    return expected


def validate_turnip_locks(locks):
    if "mesa" in locks:
        source = locks["mesa"].get("source")
        if not isinstance(source, dict) or not isinstance(source.get("url"), str) or not source["url"]:
            raise ValueError("mesa lock missing [source].url")
        if not isinstance(source.get("commit"), str):
            raise ValueError("mesa lock missing [source].commit")
    if "metal-compiler" in locks:
        llvm = locks["metal-compiler"].get("llvm")
        if (not isinstance(llvm, dict)
                or not isinstance(llvm.get("version"), str) or not llvm["version"]
                or not isinstance(llvm.get("url"), str) or not llvm["url"]):
            raise ValueError("metal-compiler lock missing [llvm].version or [llvm].url")
        digests = llvm.get("sha256")
        required = {"llvm", "cmake", "third-party"}
        if not isinstance(digests, dict) or not required.issubset(digests.keys()):
            raise ValueError(f"metal-compiler lock [llvm.sha256] must include {sorted(required)}")


def check():
    locks = {}
    for name in ("apple", "firmware", "image-tools", "kernel", "kernel-build", "native-metal-v2"):
        data = tomllib.loads((ROOT / f"pins/{name}.lock.toml").read_text())
        if not data:
            raise ValueError(f"empty {name} lock")
        validate(data)
        locks[name] = data
    for name in ("mesa", "metal-compiler"):
        lock_path = ROOT / f"pins/{name}.lock.toml"
        if lock_path.is_file():
            data = tomllib.loads(lock_path.read_text())
            if not data:
                raise ValueError(f"empty {name} lock")
            validate(data)
            locks[name] = data
    validate_turnip_locks(locks)
    image = locks["kernel-build"]["container"]["image"]
    if image.rpartition(":")[2] != hashlib.sha256((ROOT / "tools/build-support/Dockerfile").read_bytes()).hexdigest()[:16]:
        raise ValueError("container recipe tag mismatch")
    metal = locks["native-metal-v2"]
    pac = metal["pac_rewrite"]
    if hashlib.sha256((ROOT / pac["local_copy"]).read_bytes()).hexdigest() != pac["sha256"]:
        raise ValueError("PAC rewrite digest mismatch")
    for path, digest in metal["local_sha256"].items():
        if hashlib.sha256((ROOT / path).read_bytes()).hexdigest() != digest:
            raise ValueError(f"{path} digest mismatch")
    image_dir = ROOT / "image"
    actual = set()
    for path in (image_dir / "patches").rglob("*.patch"):
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"invalid APFS patch {path.name}")
        actual.add(path.relative_to(image_dir).as_posix())
    for patch, digest in patch_manifest(locks["image-tools"], actual).items():
        if hashlib.sha256((image_dir / patch).read_bytes()).hexdigest() != digest:
            raise ValueError(f"{patch} digest mismatch")
    apple = locks["apple"]
    seen = set()
    for entry in apple["member"]:
        key = entry["source"], entry["file"]
        if key in seen or key[0] not in apple["source"] or not entry.get("sha256"):
            raise ValueError(f"invalid Apple member {key}")
        seen.add(key)
    print(f"{len(locks)} locks, {len(seen)} Apple member records, local digests checked")


def verify_remote():
    checked = 0
    for lock in sorted((ROOT / "pins").glob("*.lock.toml")):
        try:
            data = tomllib.loads(lock.read_text())
        except (OSError, tomllib.TOMLDecodeError):
            continue
        def walk(node):
            if isinstance(node, dict):
                if isinstance(node.get("url"), str) and isinstance(node.get("commit"), str):
                    yield node["url"], node["commit"]
                for value in node.values():
                    yield from walk(value)
            elif isinstance(node, list):
                for value in node:
                    yield from walk(value)
        for url, commit in walk(data):
            result = subprocess.run(["git", "ls-remote", url, commit], text=True, capture_output=True)
            if result.returncode or not any(line.split()[0] == commit for line in result.stdout.splitlines() if line.split()):
                raise ValueError(f"{lock.relative_to(ROOT)}: remote does not advertise locked commit {commit}")
            checked += 1
    print(f"{checked} locked remote commits reachable")


def self_test():
    validate({"commit": "a" * 40, "sha256": {"file": "b" * 64}})
    for bad in ({"commit": "abc"}, [{"settings_sha256": "g" * 64}], {"sha256": {"file": "a"}}):
        try:
            validate(bad)
        except ValueError:
            continue
        raise AssertionError("malformed pin accepted")
    a, b = "patches/a.patch", "patches/sub/b.patch"
    first = {"patches": [a], "patch_sha256": {a: "a" * 64}}
    second = {"patches": [b], "patch_sha256": {b: "b" * 64}}
    pins = {"linux-apfs-rw": first, "apfsprogs": second}
    patch_manifest(pins, {a, b})
    for pin, actual in (
        ({"patches": [a]}, {a, b}),
        (first | {"patch_sha256": {}}, {a, b}),
        (first | {"patch_sha256": {a: "a" * 64, b: "b" * 64}}, {a, b}),
        (first | {"patch_sha256": {a: ""}}, {a, b}),
        (first | {"patches": [a, a]}, {a, b}),
        (first, {a}),
        (first, {a, b, "patches/orphan.patch"}),
    ):
        try:
            patch_manifest(pins | {"linux-apfs-rw": pin}, actual)
        except ValueError:
            continue
        raise AssertionError("invalid APFS manifest accepted")
    valid_turnip = {
        "mesa": {"source": {"url": "https://gitlab.freedesktop.org/mesa/mesa.git", "commit": "a" * 40}},
        "metal-compiler": {
            "llvm": {
                "version": "21.1.8",
                "url": "https://example.invalid/{name}-21.1.8.src.tar.xz",
                "sha256": {"llvm": "b" * 64, "cmake": "c" * 64, "third-party": "d" * 64},
            }
        },
    }
    validate(valid_turnip)
    validate_turnip_locks(valid_turnip)
    for bad_turnip in (
        {"mesa": {"source": {"url": "https://example.invalid/mesa.git"}}},
        {"metal-compiler": {"llvm": {"version": "21.1.8", "url": "https://example.invalid/{name}", "sha256": {"llvm": "b" * 64}}}},
    ):
        try:
            validate_turnip_locks(bad_turnip)
        except ValueError:
            continue
        raise AssertionError("malformed turnip lock accepted")
    print("pin validation tests passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--verify-remote", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    else:
        check()
        if args.verify_remote:
            verify_remote()
