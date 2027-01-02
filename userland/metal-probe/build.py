#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign muyu-metal-probe for arm64e macOS."""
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
    target = work / 'install/Library/PrivilegedHelperTools/muyu-metal-probe'
    target.parent.mkdir(parents=True, exist_ok=True)

    sdk = _tool_or_default('SDK', ['--sdk', 'macosx', '--show-sdk-path'])
    cc = _tool_or_default('CC', ['--find', 'clang'])
    pagesize = os.environ.get('PAGESIZE', os.environ.get('MUYU_PAGE_SIZE', '16384'))

    flags = [cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
             '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks']
    extra = []
    if os.environ.get('MUYU_PROBE_HMX') == '1':
        # Only for an explicitly selected diagnostic image. No service is
        # installed and no DSP path is opened by the normal GPU tests.
        npu = source.parent / 'cdsp-npu'
        includes = ['-I'+str(npu/'include'), '-I'+str(source.parents[1]/'drivers/soc/cdsp')]
        extra.append('-DMUYU_PROBE_HMX=1')
        for f in (npu/'src/libcdsprpc.c', npu/'src/muyu_compute.c', npu/'tests/dense3_device.c'):
            obj = work / (f.stem + '.o')
            subprocess.run([*flags[:5], '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fstack-protector-strong', *includes, '-c', f, '-o', obj], check=True)
            extra.append(obj)
    if os.environ.get('MUYU_PROBE_MEDIA') == '1':
        # Explicit diagnostic entry points, never launched by the regular probe.
        tools = source.parents[1] / 'tools'
        extra.append('-DMUYU_PROBE_MEDIA=1')
        pattern = work / 'camera-pattern.o'
        subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk, '-O2',
                        '-std=c++20', '-Wall', '-Wextra', '-Werror', '-c',
                        tools/'bench/camera-pattern.cpp', '-o', pattern], check=True)
        extra.append(pattern)
        for f, name in ((tools / 'lab/bench/video-vt-bench.m', 'muyu_video_trial'),
                        (tools / 'bench/auto-window-drag.m', 'muyu_motion_trial')):
            obj = work / (f.stem + '.o')
            subprocess.run([*flags, '-Wno-deprecated-declarations', '-Dmain='+name,
                            '-DMUYU_PROBE_MEDIA=1', '-c', f, '-o', obj], check=True)
            extra.append(obj)
        for framework in ('Cocoa','QuartzCore','VideoToolbox','CoreMedia','CoreVideo'):
            extra.extend(['-framework', framework])
    if os.environ.get('MUYU_PROBE_WEB') == '1':
        # Private non-persistent WKWebView. No site files are included in the probe.
        web = work / 'web-engine.o'
        subprocess.run([*flags, '-c', source.parents[1]/'tools/lab/bench/web-engine.m', '-o', web], check=True)
        extra.extend(['-DMUYU_PROBE_WEB=1', web, '-framework', 'WebKit', '-framework', 'Cocoa'])
    workloads = work / 'workloads.o'
    subprocess.run([*flags, '-std=c++20', '-c', source / 'workloads.mm', '-o', workloads], check=True)
    geometry = work / 'a735-geometry.o'
    subprocess.run([*flags, '-std=c++20', '-c', source / 'a735-geometry.mm', '-o', geometry], check=True)
    subprocess.run(
        [
            *flags, geometry, workloads, *extra,
            str(source / 'muyu-metal-probe.m'),
            str(source / 'registry.m'),
            '-framework', 'Foundation',
            '-framework', 'CoreFoundation',
            '-framework', 'IOKit',
            '-framework', 'IOSurface',
            '-framework', 'Metal',
            '-framework', 'Security',
            '-lz', '-lc++',
            '-o', str(target),
        ],
        check=True,
    )
    subprocess.run(
        [
            'codesign', '--force', '--sign', '-', '--timestamp=none',
            '--pagesize', str(pagesize),
            '--identifier', 'org.muyu.metal-probe',
            str(target),
        ],
        check=True,
    )
    target.chmod(0o755)
    print(target)


if __name__ == '__main__':
    out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path('out/muyu-metal-probe').resolve()
    build(out)
