#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign the native muyu-camera CLI tool for arm64e macOS."""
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


def build(output):
    source = Path(__file__).resolve().parent
    repo = source.parents[1]
    driver_inc = repo / 'drivers/soc/camera'
    ext_inc = repo / 'userland/camera-extension'
    output.mkdir(parents=True, exist_ok=True)

    sdk = _tool_or_default('SDK', ['--sdk', 'macosx', '--show-sdk-path'])
    cc = _tool_or_default('CC', ['--find', 'clang'])
    pagesize = os.environ.get('PAGESIZE', os.environ.get('MUYU_PAGE_SIZE', '16384'))

    cli = output / 'install/usr/local/bin/muyu-camera'
    cli.parent.mkdir(parents=True, exist_ok=True)
    entitlement = output / 'camera-entitlements.plist'
    entitlement.write_bytes(plistlib.dumps({'org.muyu.camera.client': True}))

    flags = [
        '-target', 'arm64e-apple-macos14.0',
        '-isysroot', sdk,
        '-O2', '-Wall', '-Wextra', '-Werror',
        '-fobjc-arc', '-fblocks',
        '-I', str(source),
        '-I', str(ext_inc),
        '-I', str(driver_inc),
    ]
    subprocess.run(
        [
            cc, *flags,
            str(source / 'CameraClient.m'),
            str(source / 'main.m'),
            '-framework', 'AppKit',
            '-framework', 'Foundation',
            '-framework', 'CoreFoundation',
            '-framework', 'CoreGraphics',
            '-framework', 'IOKit',
            '-o', str(cli),
        ],
        check=True,
    )
    subprocess.run(
        [
            'codesign', '--force', '--sign', '-', '--timestamp=none',
            '--pagesize', str(pagesize),
            '--identifier', 'org.muyu.camera',
            '--entitlements', str(entitlement),
            str(cli),
        ],
        check=True,
    )
    cli.chmod(0o755)
    print(cli)


if __name__ == '__main__':
    out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path('out/muyu-camera').resolve()
    build(out)
