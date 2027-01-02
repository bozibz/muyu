#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build what the shader compiler's tests load: compiler.so, the compiler for this machine, and gpu.so, Mesa's software Vulkan driver behind
a C interface. Both come from the Mesa of the driver, whose NIR goes from one to the other.

  build.py MESA_STORE LLVM OUTPUT

MESA_STORE contains the pinned Mesa archive or is a git repository with the commit of pins/mesa.lock.toml.
LLVM is the prefix of an LLVM 21 installation with its headers and static
libraries, as /usr/lib/llvm-21 of Ubuntu's llvm-21-dev. Mesa takes any LLVM it supports from llvm-config, and needs libdrm-dev, which the
build container lacks. The tests run on the machine this ran on."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import runpy
import shlex
import subprocess
import sys
import tomllib

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
OPTIONS = ('buildtype=debugoptimized gallium-drivers=llvmpipe vulkan-drivers=freedreno,swrast llvm=enabled shared-llvm=enabled freedreno-kmds=wsl '
           'platforms= glx=disabled egl=disabled gbm=disabled opengl=false gles1=disabled gles2=disabled tools= build-tests=false video-codecs= '
           'vulkan-layers= libunwind=disabled lmsensors=disabled valgrind=disabled zstd=disabled').split()
TURNIP, SOFTWARE = 'src/freedreno/vulkan/libvulkan_freedreno.so', 'src/gallium/targets/lavapipe/libvulkan_lvp.so'


def without(command, unwanted, with_value):
    """The arguments of a compiler or linker, less those that name its own files."""
    kept, arguments = [], iter(command[1:])
    for argument in arguments:
        if argument in with_value:
            next(arguments)
        elif argument not in ('g++', 'gcc', 'c++', 'cc', '-c', '-MD', '-shared') and not argument.startswith(unwanted):
            kept.append(argument)
    return kept


class Lab:
    def __init__(self, tree, build):
        self.tree, self.build = tree, build
        self.commands = {Path(c['file']).name: shlex.split(c['command']) for c in json.loads((build / 'compile_commands.json').read_text())}

    def library(self, target, sources, like, linked_like, includes=(), libraries=()):
        """SOURCES compiled as Mesa's file LIKE and linked with what its library LINKED_LIKE has."""
        flags = without(self.commands[like], ('-Werror', '-Wall', '-Wextra', '-std=', '-fno-exceptions', '-fno-rtti', '-D_GLIBCXX', '-fdiagnostics-color'), ('-o', '-MF', '-MQ'))
        flags = [f for f in flags if not f.endswith(('.cc', '.c'))]
        flags += ['-std=gnu++20', '-g0', '-fno-rtti', '-fvisibility=hidden', f'-I{self.tree}/src', f'-I{self.tree}/include', *(f'-isystem{i}' for i in includes)]
        objects = [target.with_suffix('') / (source.stem + '.o') for source in sources]
        objects[0].parent.mkdir(exist_ok=True)
        def compile_one(pair):
            source, obj = pair
            subprocess.run(['c++', *flags, '-c', source, '-o', obj], cwd=self.build, check=True)
        with ThreadPoolExecutor(max_workers=max(1, int(os.environ.get('JOBS', '6')))) as pool:
            list(pool.map(compile_one, zip(sources, objects)))
        line = subprocess.check_output(['ninja', '-C', self.build, '-t', 'commands', linked_like], text=True).splitlines()[-1]
        mesa = without(shlex.split(line), ('-Wl,-soname', '-Wl,--version-script', '-Wl,--no-undefined'), ('-o', '-Wl,--version-script'))
        subprocess.run(['c++', '-shared', '-o', target, *objects, *mesa, '-Wl,--start-group', *libraries, '-Wl,--end-group', '-lpthread', '-ldl', '-lz',
                        '-Wl,--no-undefined', '-Wl,--exclude-libs,ALL'], cwd=self.build, check=True)


def main():
    store, llvm, output = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    output.mkdir(parents=True, exist_ok=True)
    # Reuse the same series and ABI inputs as the shipping driver. The old
    # separate metal_backend.py and metal_compiler.py no longer exist.
    api = runpy.run_path(str(REPO / 'userland/metal/build-macos.py'))
    commit = tomllib.loads((REPO / 'pins/mesa.lock.toml').read_text())['source']['commit']
    archive = f'mesa-{commit}.tar.gz'
    cache = store
    if not (store / archive).is_file():
        cache = output / 'local-archive'
        cache.mkdir(exist_ok=True)
        staged = cache / (archive + '.tmp')
        subprocess.run(['git', '-C', store, 'archive', '--format=tar.gz', '--prefix=mesa/',
                        '-o', staged, commit], check=True)
        staged.replace(cache / archive)
    if not (cache / archive).stat().st_size:
        sys.exit(f'empty Mesa input: {cache / archive}')
    tree = api['prepare_mesa'](cache, output)
    build = output / 'build'
    if not (build / 'build.ninja').is_file():
        subprocess.run(['meson', 'setup', '--wrap-mode=nodownload', build, tree, *('-D' + o for o in OPTIONS),
                        '-Ddebug=false', '-Doptimization=1'], check=True)
    subprocess.run(['ninja', '-C', build, '-j' + os.environ.get('JOBS', '6'), TURNIP, SOFTWARE], check=True)
    lab = Lab(tree, build)
    names = api['LLVM_LIBRARIES']
    lab.library(output / 'compiler.so', [*sorted((REPO / 'userland/metal/compiler').glob('*.cpp')), HERE / 'translate.cpp'], 'tu_shader.cc', TURNIP,
                [llvm / 'include'], [llvm / f'lib/libLLVM{name}.a' for name in names])
    lab.library(output / 'gpu.so', [HERE / 'gpu.cpp', HERE / 'rays.cpp', REPO / 'userland/metal/compiler/simdgroups.cpp'], 'lvp_device.c', SOFTWARE)


if __name__ == '__main__':
    main()
