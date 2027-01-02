#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign muyu-abi-probe for arm64e macOS."""
import os
from pathlib import Path
import subprocess
import sys


def _tool_or_default(env_key, xcrun_args):
    val = os.environ.get(env_key)
    if val:
        return val
    return subprocess.check_output(['xcrun', *xcrun_args], text=True).strip()


def build(work):
    source = Path(__file__).resolve().parent
    work.mkdir(parents=True, exist_ok=True)
    target = work / 'install/usr/local/bin/muyu-abi-probe'
    target.parent.mkdir(parents=True, exist_ok=True)

    sdk = _tool_or_default('SDK', ['--sdk', 'macosx', '--show-sdk-path'])
    cc = _tool_or_default('CC', ['--find', 'clang'])
    pagesize = os.environ.get('PAGESIZE', os.environ.get('MUYU_PAGE_SIZE', '16384'))

    subprocess.run(
        [
            cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
            '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
            str(source / 'muyu-abi-probe.c'),
            '-framework', 'IOKit', '-framework', 'CoreFoundation',
            '-o', str(target),
        ],
        check=True,
    )
    subprocess.run(
        [
            'codesign', '--force', '--sign', '-', '--timestamp=none',
            '--pagesize', str(pagesize),
            '--identifier', 'org.muyu.abi-probe',
            str(target),
        ],
        check=True,
    )
    target.chmod(0o755)
    print(target)


if __name__ == '__main__':
    out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path('out/muyu-abi-probe').resolve()
    build(out)
