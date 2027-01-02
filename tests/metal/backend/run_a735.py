#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Record real arm64e Turnip geometry passes against the in-process fake kernel.
Run on Apple Silicon after userland/metal/build-macos.py with the same --build-dir.
No MTLDevice, IOKit service, real GPU commands, or tablet connection are used.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def compile_unit(backend, tmp, kind, like, name):
    folder = backend / ('build-' + kind)
    commands = json.loads((folder / 'compile_commands.json').read_text())
    template = next(row for row in commands if row['file'].endswith('/' + like))
    flags = shlex.split(template['command'])
    flags = flags[:flags.index('-MD')]
    if Path(flags[0]).name != 'clang++' or not any(x.startswith('arm64e-apple-macos') for x in flags):
        raise ValueError('expected the arm64e build-macos.py compilation database')
    # Keep Mesa's release defines: changing NDEBUG changes the layout of NIR.
    target = tmp / (name + '.o')
    subprocess.run([*flags, '-fexceptions', '-Wno-#pragma-messages', '-Wno-unused-function',
                    '-Wno-deprecated-enum-enum-conversion', '-I' + str(HERE),
                    '-c', HERE / name, '-o', target], cwd=folder, check=True)
    return target


def link(tmp, name, objects, archive):
    exe = tmp / name
    subprocess.run(['xcrun', 'clang++', '-target', 'arm64e-apple-macos26.0',
                    *objects, archive, '-lz', '-Wl,-dead_strip', '-o', exe], check=True)
    return exe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--control-lib', type=Path, help='optional same-ABI pre-change libadreno.a')
    args = parser.parse_args()
    backend = args.build_dir.resolve() / 'metal-backend'
    env = {k: v for k, v in os.environ.items() if not k.startswith(('TU_', 'TURNIP_METAL_'))}
    with tempfile.TemporaryDirectory(prefix='muyu-geometry-') as work:
        tmp = Path(work)
        shaders = tmp / 'shaders'
        shaders.mkdir()
        shader = compile_unit(backend, tmp, 'compiler', 'tu_shader.cc', 'shaders.cpp')
        generator = link(tmp, 'shaders-tool', [shader], backend / 'compiler/libturnip.a')
        subprocess.run([generator, shaders], check=True, env=env, timeout=120)
        objects = [compile_unit(backend, tmp, 'driver', 'device.cc', f)
                   for f in ('fake_kernel.cpp', 'backend_test.cpp')]

        def replay(exe, mode):
            output = subprocess.check_output([exe, shaders, '--a735-geometry'], text=True,
                                             env=dict(env, TURNIP_METAL_GEOMETRY=mode), timeout=120)
            print(output, end='', flush=True)
            return output

        test = link(tmp, 'commands', objects, backend / 'driver/libadreno.a')
        off = replay(test, 'off')
        if args.control_lib:
            control = link(tmp, 'control', objects, args.control_lib.resolve())
            if replay(control, 'off') != off:
                raise RuntimeError('off and the control archive disagree on the recorded packet counts')
        for policy in ('auto', 'sysmem', 'gmem'):
            replay(test, policy)
        print('A735 command recording passed. Inputs and completion ticks are synthetic.')


if __name__ == '__main__':
    main()
