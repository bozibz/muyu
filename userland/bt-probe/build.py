#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign the development-only Bluetooth CLI verification probe for muyu."""
import os
from pathlib import Path
import plistlib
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
    ent = work / 'muyu-bt-probe.entitlements.plist'
    target = work / 'install/usr/local/bin/muyu-bt-probe'
    target.parent.mkdir(parents=True, exist_ok=True)

    sdk = _tool_or_default('SDK', ['--sdk', 'macosx', '--show-sdk-path'])
    cc = _tool_or_default('CC', ['--find', 'clang'])
    pagesize = os.environ.get('PAGESIZE', os.environ.get('MUYU_PAGE_SIZE', '16384'))

    ent.write_bytes(plistlib.dumps({
        'com.apple.private.security.no-container': True,
        'com.apple.private.tcc.allow': ['kTCCServiceBluetoothAlways'],
    }))
    subprocess.run(
        [
            cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
            '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
            str(source / 'muyu-bt-probe.m'),
            '-framework', 'Foundation',
            '-framework', 'IOBluetooth',
            '-framework', 'CoreBluetooth',
            '-framework', 'CoreAudio',
            '-o', str(target),
        ],
        check=True,
    )
    subprocess.run(
        [
            'codesign', '--force', '--sign', '-', '--timestamp=none',
            '--pagesize', str(pagesize),
            '--identifier', 'org.muyu.bt-probe',
            '--entitlements', str(ent),
            str(target),
        ],
        check=True,
    )
    target.chmod(0o755)
    print(target)


if __name__ == '__main__':
    out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path('out/muyu-bt-probe').resolve()
    build(out)
