#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reject machine-specific home paths in tracked source and build files."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SOURCE = set("""
.c .cc .cpp .cxx .h .hh .hpp .m .mm .s .asm .inc .rs .go .swift .dts .dtsi
.ld .inf .dsc .dec .fdf .py .sh .bash .zsh .pl .rb .ps1 .cmd .bat .js .ts
.mk .cmake .in .toml .json .yml .yaml .conf .cfg .ini .plist
""".split())
BUILD_FILES = {"Makefile", "GNUmakefile", "Dockerfile", "CMakeLists.txt", "meson.build"}
LOCAL = re.compile(
    r"/(?:Users|home)/[\w.-]+"
    r"|[a-z]:\\+Users\\+[\w.-]+"
    r"""|(?:~|\$HOME|\$\{HOME\})/(?:Downloads|Desktop|Documents)\b"""
    r"""|Path\.home\(\)\s*/\s*['"](?:Downloads|Desktop|Documents)\b""",
    re.I,
)


def findings(path, data):
    # porting.toml is a historical bring-up journal, not a build input.
    if path == Path("porting.toml") or b"\0" in data:
        return
    if (path.suffix.lower() not in SOURCE and path.name not in BUILD_FILES
            and not data.startswith(b"#!")):
        return
    for number, line in enumerate(data.decode("utf-8", "replace").splitlines(), 1):
        if LOCAL.search(line):
            yield number


def self_test():
    for value in ("/" + "Users/test/private", "/" + "home/test/src",
                  "C:" + r"\Users\test\file", "~" + "/Downloads/sdk",
                  "$HOME" + "/Desktop/file", "Path.home()" + " / 'Downloads/sdk'"):
        data = f'input="{value}"\n'.encode()
        assert list(findings(Path("tools/build"), b"#!/bin/sh\n" + data)) == [2], value
        assert list(findings(Path("example.c"), data)) == [1], value
        assert not list(findings(Path("README.md"), data))
    assert not list(findings(Path("config.py"), b'Path.home() / "muyu-inputs"'))
    print("local path checker self-test passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    if parser.parse_args().self_test:
        self_test()
        return 0
    paths = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
    failures = 0
    for name in paths.split(b"\0"):
        if not name:
            continue
        path = Path(os.fsdecode(name))
        source = ROOT / path
        if source.is_symlink() or not source.is_file():
            continue
        for number in findings(path, source.read_bytes()):
            print(f"{path}:{number}: hard-coded personal path, use a repository-relative "
                  "path or a configurable input directory", file=sys.stderr)
            failures += 1
    if not failures:
        print("local path check passed")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
