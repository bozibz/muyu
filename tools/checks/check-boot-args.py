#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Report the exact CommandLine and ADT payload sizes used by the packer."""
from __future__ import annotations

import argparse
from pathlib import Path
import runpy
import sys

packer = runpy.run_path(str(Path(__file__).resolve().parents[2] / "tools/boot/boot-build-kc.py"))
split = packer["split_boot_args"]


def duplicate_keys(text: str) -> list[str]:
    seen: set[str] = set()
    dups: list[str] = []
    for tok in text.split():
        key = tok.partition("=")[0]
        if key in seen and key not in dups:
            dups.append(key)
        seen.add(key)
    return dups


def validate_ascii(text: str) -> None:
    if not text.isascii() or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in text):
        raise ValueError("boot-args must contain only printable ASCII characters without NUL or control chars")


def check_boot_args(text: str, *, allow_duplicates: bool = False) -> tuple[bytes, str | None, int, list[str]]:
    validate_ascii(text)
    head, tail = split(text)
    head_cap = packer["COMMAND_LINE_HEAD_CAP"] - 1
    if len(head) > head_cap:
        raise ValueError(f"CommandLine head ({len(head)} bytes) exceeds {head_cap}-byte budget")
    merged = len(head) + (1 + len(tail) if tail else 0)
    if merged > 4095:
        raise ValueError(f"merged boot-args ({merged} bytes) exceeds 4095-byte budget")
    dups = duplicate_keys(text)
    if dups and not allow_duplicates:
        raise ValueError(f"duplicate boot-args keys: {', '.join(dups)}")
    return head, tail, merged, dups


def self_test() -> int:
    assert split("  x" + " " * 4096 + "y ") == (b"x y", None)
    assert split("a" * 895)[1] is None
    head, tail = split("x" * 880 + " long=" + "1" * 50 + " y long=2 ca-test=1")
    assert head.startswith(b"ca-test=1 ") and head.endswith(b" y") and tail.endswith(" long=2")
    assert duplicate_keys("a=1 b=2 ca-metal-stats=1") == []
    assert duplicate_keys("ca-metal-stats=1 b=2 ca-metal-stats=1 b=3 b=4") == ["ca-metal-stats", "b"]
    for bad in ("", "x " * 2049, "ca-" + "x" * 893, "piano-boot-args=x", "a\0", "-v test=中文", "-v\nfoo=1", "a=1 a=2"):
        try:
            check_boot_args(bad)
        except ValueError:
            continue
        raise AssertionError(f"invalid boot argument accepted: {bad!r}")
    # Duplicate allowed only with explicit opt-in
    _, _, _, dups = check_boot_args("a=1 a=2", allow_duplicates=True)
    assert dups == ["a"]
    print("boot argument boundary tests passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--boot-args", default=packer["BASE_ARGS"])
    parser.add_argument("--allow-duplicates", action="store_true", help="Warn instead of failing on duplicate keys.")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    try:
        head, tail, merged, dups = check_boot_args(args.boot_args, allow_duplicates=args.allow_duplicates)
    except ValueError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    head_cap = packer["COMMAND_LINE_HEAD_CAP"] - 1
    print(f"head {len(head)}/{head_cap}, tail {len(tail or '')}, merged {merged}/4095 bytes")
    if dups:
        print(f"warning: duplicate boot-args keys: {', '.join(dups)}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
