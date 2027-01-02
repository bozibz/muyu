#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Native Apple Silicon macOS build for TurnipMetal (SM8635 Adreno A735 / FD735).

Builds:
  1. Native arm64 llvm-tblgen + 12 arm64e-apple-macos26.0 static LLVM 21.1.8 libraries
     (from pins/metal-compiler.lock.toml, SHA-256 verified).
  2. Three static Meson Turnip builds (from pins/mesa.lock.toml + the local patch series)
     targeting <A7XX>:
       - build-host-compiler -> runs native builtin-shaders -> emits builtin_shaders.h
       - build-compiler (arm64e, freedreno-kmds=wsl) -> compiler/libturnip.a
       - build-driver (arm64e, freedreno-kmds=darwin) -> driver/libadreno.a
  3. libAdrenoCompiler.dylib (arm64e, @rpath/libMetalCompiler.dylib, exporting _MTLCompiler*)
     and compiler.identity (SHA-256 of COMPILER_CACHE_ABI_VERSION + userland/metal/shader_abi.h).
  4. TurnipMetal.bundle (arm64e, exporting _OBJC_CLASS_$_TurnipMetalDevice), bundling
     Contents/Resources/libAdrenoCompiler.dylib and compiler.identity.
  5. Ad-hoc 16 KiB page-size codesigning (--pagesize 16384) for both binaries and
     fail-closed Mach-O / dylib / export / codesign verification.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import tomllib

METAL_DIR = Path(__file__).resolve().parent
REPO_ROOT = METAL_DIR.parents[1]

MESA_OPTIONS = (
    'gallium-drivers=',
    'vulkan-drivers=freedreno',
    'platforms=',
    'glx=disabled',
    'egl=disabled',
    'gbm=disabled',
    'opengl=false',
    'gles1=disabled',
    'gles2=disabled',
    'llvm=disabled',
    'shared-glapi=disabled',
    'xmlconfig=disabled',
    'shader-cache=disabled',
    'tools=',
    'build-tests=false',
    'video-codecs=',
    'vulkan-layers=',
    'libunwind=disabled',
    'lmsensors=disabled',
    'valgrind=disabled',
    'expat=disabled',
    'zstd=disabled',
    'display-info=disabled',
    'xlib-lease=disabled',
    'default_library=static',
)

MESA_LIBRARY = 'src/freedreno/vulkan/libvulkan_freedreno.a'
MESA_TABLES = (
    'tu_entrypoints.cc',
    'vk_common_entrypoints.c',
    'vk_cmd_enqueue_entrypoints.c',
    'wsi_common_entrypoints.c',
)
GENERATION = '<A7XX>'

LLVM_LIBRARIES = (
    'BitReader',
    'ScalarOpts',
    'TransformUtils',
    'Analysis',
    'ProfileData',
    'Core',
    'Remarks',
    'BitstreamReader',
    'BinaryFormat',
    'TargetParser',
    'Support',
    'Demangle',
)

PRINCIPAL_SYMBOL = '_OBJC_CLASS_$_TurnipMetalDevice'
REQUIRED_COMPILER_EXPORTS = (
    '_MTLCompilerCreate',
    '_MTLCompilerDelete',
    '_MTLCompilerBuildRequestWithSerializedBitcode',
    '_MTLCompilerReleaseReply',
)

IOGPU_TBD = """--- !tapi-tbd
tbd-version:     4
targets:         [ arm64e-macos ]
install-name:    '/System/Library/PrivateFrameworks/IOGPU.framework/Versions/A/IOGPU'
exports:
  - targets:         [ arm64e-macos ]
    objc-classes:    [ IOGPUMetalDevice ]
...
"""


def run(*args, **kwargs):
    cmd = [str(a) for a in args]
    return subprocess.run(cmd, check=True, **kwargs)


def output_of(*args, **kwargs) -> str:
    return run(*args, stdout=subprocess.PIPE, text=True, **kwargs).stdout


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as f:
        while chunk := f.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def xcrun_find(tool: str) -> str:
    return output_of('xcrun', '-f', tool).strip()


def find_tool(name: str, extra_dirs: tuple[Path, ...] = ()) -> str:
    for directory in extra_dirs:
        candidate = directory / name
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    found = shutil.which(name)
    if not found:
        raise SystemExit(f'Required tool not found on PATH: {name}')
    return found


def verify_python_deps(python_exe: Path) -> None:
    check = subprocess.run(
        [str(python_exe), '-c', 'import mako, yaml, packaging'],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if check.returncode != 0:
        raise SystemExit(
            f'{python_exe} is missing required packages (mako, yaml, packaging):\n{check.stderr.strip()}'
        )


def download_cached(url: str, dest: Path, expected_sha256: str | None = None) -> Path:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file():
        if expected_sha256 is not None:
            actual = sha256_file(dest)
            if actual == expected_sha256:
                return dest
            print(f'[cache] SHA-256 mismatch for {dest.name}, re-downloading...', flush=True)
            dest.unlink()
        elif dest.stat().st_size > 0:
            return dest

    part = dest.with_name(dest.name + '.part')
    if part.exists():
        part.unlink()
    print(f'[fetch] {url} -> {dest}', flush=True)
    run('curl', '-fSL', '--retry', '3', '--retry-delay', '2', '-o', part, url)
    if expected_sha256 is not None:
        actual = sha256_file(part)
        if actual != expected_sha256:
            part.unlink(missing_ok=True)
            raise SystemExit(
                f'SHA-256 mismatch for {dest.name}: expected {expected_sha256}, got {actual}'
            )
    os.replace(part, dest)
    return dest


def mirror(sources: dict[Path, Path], target: Path) -> None:
    """Make TARGET hold exactly SOURCES, touching only files whose content changed."""
    if target.exists():
        wanted = {target / name for name in sources}
        for stale in list(target.rglob('*')):
            if (stale.is_file() or stale.is_symlink()) and stale not in wanted:
                stale.unlink()
    for name, source in sources.items():
        copy = target / name
        if not copy.is_file() or copy.read_bytes() != source.read_bytes():
            copy.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, copy)
            os.utime(copy)


def prepare_mesa(cache_dir: Path, build_dir: Path) -> Path:
    mesa_pin = tomllib.loads((REPO_ROOT / 'pins/mesa.lock.toml').read_text())['source']
    commit = mesa_pin['commit']
    base_url = mesa_pin['url'].removesuffix('.git')
    tarball_url = f'{base_url}/-/archive/{commit}/mesa-{commit}.tar.gz'
    tarball = download_cached(tarball_url, cache_dir / f'mesa-{commit}.tar.gz')

    series = METAL_DIR / 'mesa/series'
    patches = [
        series.parent / line.strip()
        for line in series.read_text().splitlines()
        if line.strip() and not line.strip().startswith('#')
    ]
    tree = build_dir / 'mesa'
    stamp = tree.with_name(tree.name + '.series')
    wanted = commit + ''.join(p.read_text() for p in patches)

    if not stamp.is_file() or stamp.read_text() != wanted:
        print(f'[mesa] extracting {tarball.name} and applying {len(patches)} patches (--fuzz=0)...', flush=True)
        build_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=build_dir) as tmp:
            if sys.platform == 'linux':
                # Some emulated Linux builder images cannot implement GNU tar's
                # file-open syscall. Python's filtered extraction works there.
                import tarfile
                with tarfile.open(tarball, 'r:gz') as archive:
                    archive.extractall(tmp, filter='data')
                roots = list(Path(tmp).iterdir())
                if len(roots) != 1 or not roots[0].is_dir() or roots[0].is_symlink():
                    raise ValueError('expected one Mesa source directory')
                fresh = roots[0]
            else:
                fresh = Path(tmp) / 'src'
                fresh.mkdir()
                run('tar', '-xzf', tarball, '--strip-components=1', '-C', fresh)
            for patch in patches:
                run('patch', '--batch', '--forward', '--fuzz=0', '-s', '-p1', '-d', fresh, '-i', patch)
            mirror({p.relative_to(fresh): p for p in fresh.rglob('*') if p.is_file()}, tree)
        stamp.write_text(wanted)

    gpu_abi = REPO_ROOT / 'drivers/soc/gpu/gpu_abi.h'
    if not gpu_abi.is_file():
        raise SystemExit(f'Missing kernel ABI header: {gpu_abi}')

    darwin_sources = {
        Path('shader_abi.h'): METAL_DIR / 'shader_abi.h',
        Path('nir_commands.h'): METAL_DIR / 'nir_commands.h',
        Path('backend/gpu_abi.h'): gpu_abi,
        **{Path('backend', f.name): f for f in (METAL_DIR / 'backend').iterdir() if f.is_file()},
    }
    mirror(darwin_sources, tree / 'src/freedreno/vulkan/darwin')
    return tree


def prepare_llvm(cache_dir: Path, build_dir: Path) -> tuple[Path, list[str]]:
    pin = tomllib.loads((REPO_ROOT / 'pins/metal-compiler.lock.toml').read_text())['llvm']
    version = pin['version']
    url_tpl = pin['url']
    shas = pin['sha256']

    llvm_root = build_dir / 'llvm'
    llvm_root.mkdir(parents=True, exist_ok=True)
    digests = []
    for name in ('llvm', 'cmake', 'third-party'):
        expected = shas[name]
        digests.append(f'{name}={expected}')
        tarball = download_cached(
            url_tpl.format(name=name),
            cache_dir / f'{name}-{version}.src.tar.xz',
            expected_sha256=expected,
        )
        dest = llvm_root / name
        stamp = llvm_root / f'{name}.sha256'
        if not stamp.is_file() or stamp.read_text().strip() != expected or not dest.is_dir():
            print(f'[llvm] extracting {tarball.name} -> {dest}', flush=True)
            shutil.rmtree(dest, ignore_errors=True)
            dest.mkdir(parents=True)
            run('tar', '-xJf', tarball, '--strip-components=1', '-C', dest)
            stamp.write_text(expected + '\n')
    return llvm_root, digests


def build_llvm_native_tblgen(
    llvm_root: Path,
    digests: list[str],
    build_dir: Path,
    sdk: Path,
    tools: dict[str, str],
    jobs: int,
) -> Path:
    tblgen_dir = build_dir / 'llvm-host-tblgen'
    options = {
        'CMAKE_BUILD_TYPE': 'Release',
        'CMAKE_OSX_SYSROOT': str(sdk),
        'CMAKE_OSX_ARCHITECTURES': 'arm64',
        'CMAKE_C_COMPILER': tools['clang'],
        'CMAKE_CXX_COMPILER': tools['clang++'],
        'LLVM_TARGETS_TO_BUILD': '',
        'LLVM_INCLUDE_TESTS': 'OFF',
        'LLVM_INCLUDE_UTILS': 'OFF',
        'LLVM_INCLUDE_EXAMPLES': 'OFF',
        'LLVM_INCLUDE_BENCHMARKS': 'OFF',
        'LLVM_INCLUDE_DOCS': 'OFF',
        'LLVM_ENABLE_ZLIB': 'OFF',
        'LLVM_ENABLE_ZSTD': 'OFF',
        'LLVM_ENABLE_LIBXML2': 'OFF',
        'LLVM_ENABLE_LIBEDIT': 'OFF',
        'LLVM_ENABLE_LIBPFM': 'OFF',
        'LLVM_ENABLE_ASSERTIONS': 'OFF',
        'LLVM_ENABLE_CRASH_OVERRIDES': 'OFF',
        'LLVM_ENABLE_BACKTRACES': 'OFF',
    }
    stamp = tblgen_dir / '.options'
    wanted = '\n'.join([*digests, *(f'{k}={v}' for k, v in options.items())])
    if not stamp.is_file() or stamp.read_text() != wanted:
        print('[llvm] configuring native arm64 llvm-tblgen...', flush=True)
        shutil.rmtree(tblgen_dir, ignore_errors=True)
        tblgen_dir.mkdir(parents=True)
        run(
            tools['cmake'],
            '-G', 'Ninja',
            '-S', llvm_root / 'llvm',
            '-B', tblgen_dir,
            *(f'-D{k}={v}' for k, v in options.items()),
        )
        stamp.write_text(wanted)
    print('[llvm] building native arm64 llvm-tblgen...', flush=True)
    run(tools['ninja'], '-C', tblgen_dir, f'-j{jobs}', 'llvm-tblgen')
    tblgen = tblgen_dir / 'bin/llvm-tblgen'
    if not tblgen.is_file():
        raise SystemExit(f'Expected native llvm-tblgen at {tblgen}')
    return tblgen


def build_llvm_arm64e(
    llvm_root: Path,
    digests: list[str],
    tblgen: Path,
    build_dir: Path,
    sdk: Path,
    deployment_target: str,
    tools: dict[str, str],
    jobs: int,
) -> tuple[Path, list[Path]]:
    target_flags = f'-target arm64e-apple-macos{deployment_target} -fstack-protector-strong'
    llvm_build = build_dir / 'llvm-arm64e'
    options = {
        'CMAKE_SYSTEM_NAME': 'Darwin',
        'CMAKE_SYSTEM_PROCESSOR': 'arm64',
        'CMAKE_OSX_ARCHITECTURES': 'arm64e',
        'CMAKE_OSX_DEPLOYMENT_TARGET': deployment_target,
        'CMAKE_OSX_SYSROOT': str(sdk),
        'CMAKE_BUILD_TYPE': 'Release',
        'CMAKE_C_COMPILER': tools['clang'],
        'CMAKE_CXX_COMPILER': tools['clang++'],
        'CMAKE_ASM_COMPILER': tools['clang'],
        'CMAKE_AR': tools['ar'],
        'CMAKE_RANLIB': tools['ranlib'],
        'CMAKE_C_FLAGS': target_flags,
        'CMAKE_CXX_FLAGS': target_flags,
        'CMAKE_TRY_COMPILE_TARGET_TYPE': 'STATIC_LIBRARY',
        'LLVM_NATIVE_TOOL_DIR': str(tblgen.parent),
        'LLVM_TABLEGEN': str(tblgen),
        'LLVM_HOST_TRIPLE': 'arm64e-apple-darwin25',
        'LLVM_TARGETS_TO_BUILD': '',
        'LLVM_BUILD_TOOLS': 'OFF',
        'LLVM_INCLUDE_TESTS': 'OFF',
        'LLVM_INCLUDE_UTILS': 'OFF',
        'LLVM_INCLUDE_EXAMPLES': 'OFF',
        'LLVM_INCLUDE_BENCHMARKS': 'OFF',
        'LLVM_INCLUDE_DOCS': 'OFF',
        'LLVM_ENABLE_ZLIB': 'OFF',
        'LLVM_ENABLE_ZSTD': 'OFF',
        'LLVM_ENABLE_LIBXML2': 'OFF',
        'LLVM_ENABLE_LIBEDIT': 'OFF',
        'LLVM_ENABLE_LIBPFM': 'OFF',
        'LLVM_ENABLE_ASSERTIONS': 'OFF',
        'LLVM_ENABLE_CRASH_OVERRIDES': 'OFF',
        'LLVM_ENABLE_BACKTRACES': 'OFF',
    }
    stamp = llvm_build / '.options'
    wanted = '\n'.join([*digests, *(f'{k}={v}' for k, v in options.items())])
    if not stamp.is_file() or stamp.read_text() != wanted:
        print('[llvm] configuring arm64e static LLVM libraries...', flush=True)
        shutil.rmtree(llvm_build, ignore_errors=True)
        llvm_build.mkdir(parents=True)
        run(
            tools['cmake'],
            '-G', 'Ninja',
            '-S', llvm_root / 'llvm',
            '-B', llvm_build,
            *(f'-D{k}={v}' for k, v in options.items()),
        )
        stamp.write_text(wanted)
    print(f'[llvm] building {len(LLVM_LIBRARIES)} arm64e static LLVM libraries...', flush=True)
    run(tools['ninja'], '-C', llvm_build, f'-j{jobs}', *(f'LLVM{n}' for n in LLVM_LIBRARIES))
    libs = [llvm_build / f'lib/libLLVM{n}.a' for n in LLVM_LIBRARIES]
    return llvm_build, libs


class Symbols:
    """Defined symbol index matching Mesa's C and C++ template entrypoint names."""

    def __init__(self, names: set[str]):
        self.by_function: dict[str, set[str]] = {}
        for name in names:
            mangled = re.match(r'_Z(\d+)(.*)', name)
            function = mangled[2][:int(mangled[1])] if mangled else name
            self.by_function.setdefault(function, set()).add(name)

    def has(self, function: str, variant: str | None) -> bool:
        start = f'_Z{len(function)}{function}'
        instance = f'{start}IL4chip{variant[2]}E' if variant else None
        return any(
            name.startswith(instance) if instance else name == function or not name.startswith(start + 'I')
            for name in self.by_function.get(function, ())
        )


def write_meson_machine_files(
    backend_dir: Path,
    sdk: Path,
    deployment_target: str,
    python_exe: Path,
    tools: dict[str, str],
) -> tuple[Path, Path]:
    backend_dir.mkdir(parents=True, exist_ok=True)
    host_flags = ['-isysroot', str(sdk)]
    native_file = backend_dir / 'darwin-host.ini'
    native_file.write_text(
        '[binaries]\n'
        f"c = {tools['clang']!r}\n"
        f"cpp = {tools['clang++']!r}\n"
        f"objc = {tools['clang']!r}\n"
        f"ar = {tools['ar']!r}\n"
        f"strip = {tools['strip']!r}\n"
        f"bison = {tools['bison']!r}\n"
        f"python = {str(python_exe)!r}\n"
        f"python3 = {str(python_exe)!r}\n"
        "pkg-config = '/usr/bin/false'\n"
        '[built-in options]\n'
        + ''.join(
            f'{key}_args = {host_flags!r}\n{key}_link_args = {host_flags!r}\n'
            for key in ('c', 'cpp', 'objc')
        )
    )

    cross_flags = ['-target', f'arm64e-apple-macos{deployment_target}', '-isysroot', str(sdk), '-fstack-protector-strong']
    cross_file = backend_dir / 'darwin-arm64e.cross'
    cross_file.write_text(
        '[binaries]\n'
        f"c = {tools['clang']!r}\n"
        f"cpp = {tools['clang++']!r}\n"
        f"objc = {tools['clang']!r}\n"
        f"ar = {tools['ar']!r}\n"
        f"strip = {tools['strip']!r}\n"
        f"bison = {tools['bison']!r}\n"
        f"python = {str(python_exe)!r}\n"
        f"python3 = {str(python_exe)!r}\n"
        "pkg-config = '/usr/bin/false'\n"
        "[host_machine]\n"
        "system = 'darwin'\n"
        "cpu_family = 'aarch64'\n"
        "cpu = 'arm64'\n"
        "endian = 'little'\n"
        "[properties]\n"
        "needs_exe_wrapper = true\n"
        '[built-in options]\n'
        + ''.join(
            f'{key}_args = {cross_flags!r}\n{key}_link_args = {cross_flags!r}\n'
            for key in ('c', 'cpp', 'objc')
        )
    )
    return native_file, cross_file


class MesonBuild:
    """One Meson build of Mesa Turnip and its rewritten static archive."""

    def __init__(
        self,
        tree: Path,
        directory: Path,
        options: list[str],
        native_file: Path,
        tools: dict[str, str],
        env: dict[str, str],
        cross_file: Path | None = None,
        jobs: int = 8,
    ):
        self.tree = tree
        self.directory = directory
        self.tools = tools
        self.env = env
        self.nm = tools['nm']
        self.ar = tools['ar']
        # On macOS host, both arm64 host builds and arm64e target builds are Mach-O ('_' symbol prefix).
        self.prefix = '_'

        stamp = directory / '.options'
        wanted = '\n'.join([
            *MESA_OPTIONS,
            *options,
            native_file.read_text(),
            cross_file.read_text() if cross_file else '',
        ])
        if not stamp.is_file() or stamp.read_text() != wanted:
            print(f'[mesa] meson setup {directory.name}...', flush=True)
            shutil.rmtree(directory, ignore_errors=True)
            setup_cmd = [
                tools['meson'], 'setup', '--wrap-mode=nodownload',
                '--native-file', native_file,
                *(['--cross-file', cross_file] if cross_file else []),
                directory, tree,
                *('-D' + opt for opt in [*MESA_OPTIONS, *options]),
            ]
            run(*setup_cmd, env=env)
            stamp.write_text(wanted)
        print(f'[mesa] ninja {directory.name} ({MESA_LIBRARY})...', flush=True)
        run(tools['ninja'], '-C', directory, f'-j{jobs}', MESA_LIBRARY, env=env)
        self.commands: dict[str, dict] = {}
        for entry in json.loads((directory / 'compile_commands.json').read_text()):
            self.commands.setdefault(Path(entry['file']).name, entry)

    def symbols(self, which: str, *files: Path) -> set[str]:
        text = output_of(self.nm, which, '--format=posix', *files, cwd=self.directory, stderr=subprocess.DEVNULL)
        return {
            line.split()[0].removeprefix(self.prefix)
            for line in text.splitlines()
            if line and not line.endswith(':')
        }

    def compile(self, source: Path, like: str, output: Path, *extra_options: str) -> Path:
        command = shlex.split(self.commands[like]['command'])
        for opt, val in (('-o', str(output)), ('-MF', str(output.with_suffix('.d'))), ('-MQ', str(output)), ('-c', str(source))):
            command[command.index(opt) + 1] = val
        run(*command, *extra_options, cwd=self.directory, env=self.env)
        return output

    def flags(self) -> str:
        command = shlex.split(self.commands['tu_shader.cc']['command'])
        return ''.join(
            f'-isystem{(self.directory / a[2:]).resolve()}\n' if a.startswith('-I') else f'{a}\n'
            for a in command
            if a.startswith(('-I', '-D'))
        )

    def archive(self, target: Path, vulkan: bool, python_exe: Path) -> Path:
        shutil.rmtree(target.parent, ignore_errors=True)
        generated = target.parent / 'generated'
        generated.mkdir(parents=True)
        objects = [
            Path(line.strip())
            for line in output_of(self.tools['ninja'], '-C', self.directory, '-t', 'query', MESA_LIBRARY).splitlines()
            if line.strip().endswith('.o')
        ]
        tables = [o for o in objects if o.name.removesuffix('.o').endswith(MESA_TABLES)]
        rest = [self.directory / o for o in objects if o not in tables]
        defined = Symbols(self.symbols('--defined-only', *rest))

        made = []
        for table in MESA_TABLES:
            text = (self.directory / self.commands[table]['file']).read_text()
            text = re.sub(
                r'\.(\w+) = (\w+)(<A\dXX>)?,',
                lambda m: m[0] if defined.has(m[2], m[3]) else f'.{m[1]} = NULL,',
                text,
            )
            (generated / table).write_text(text)
            made.append(self.compile(generated / table, table, generated / (table + '.o')))
        if vulkan:
            made.append(self.vulkan(defined, generated / 'vulkan.cc', python_exe))
        run(self.ar, 'rcs', target, *rest, *made)
        return target

    def vulkan(self, defined: Symbols, source: Path, python_exe: Path) -> Path:
        """Emit direct vk* -> tu_*<A7XX>/tu_*/vk_common_* wrappers from Mesa's vk.xml."""
        helper = (
            'import json, sys\n'
            'sys.path.insert(0, sys.argv[1])\n'
            'from vk_entrypoints import get_entrypoints_from_xml\n'
            'entries = []\n'
            'for e in get_entrypoints_from_xml([sys.argv[2]], False):\n'
            '    if e.alias or e.guard or not (e.is_device_entrypoint() or e.is_physical_device_entrypoint()):\n'
            '        continue\n'
            '    entries.append({\n'
            '        "name": e.name,\n'
            '        "aliases": [a.name for a in e.aliases],\n'
            '        "return_type": e.return_type,\n'
            '        "decl_params": e.decl_params(),\n'
            '        "call_params": e.call_params(),\n'
            '    })\n'
            'print(json.dumps(entries))\n'
        )
        entries = json.loads(
            output_of(
                python_exe, '-c', helper,
                self.tree / 'src/vulkan/util',
                self.tree / 'src/vulkan/registry/vk.xml',
            )
        )
        lines = ['#include "tu_common.h"', '#include "vk_common_entrypoints.h"', 'extern "C" {']
        matched_a7xx = 0
        for entry in entries:
            names = [entry['name'], *entry['aliases']]
            for function, variant in [
                (f'{prefix}_{name}', variant)
                for prefix, variant in (('tu', GENERATION), ('tu', ''), ('vk_common', ''))
                for name in names
            ]:
                if defined.has(function, variant):
                    if variant == GENERATION:
                        matched_a7xx += 1
                    lines.append(
                        f'VKAPI_ATTR {entry["return_type"]} VKAPI_CALL vk{entry["name"]}({entry["decl_params"]}) '
                        f'{{ return {function}{variant}({entry["call_params"]}); }}'
                    )
                    break
        if matched_a7xx == 0:
            raise SystemExit(f'Failed to match any {GENERATION} Turnip entrypoints in vulkan.cc!')
        print(f'[mesa] generated vulkan.cc ({len(lines) - 3} vk* entrypoints, {matched_a7xx} {GENERATION} templates)', flush=True)
        source.write_text('\n'.join([*lines, '}', '']))
        return self.compile(source, 'tu_entrypoints.cc', source.with_suffix('.o'))


def generate_builtin_shaders(
    host_build: MesonBuild,
    host_library: Path,
    backend_dir: Path,
    sdk: Path,
    tools: dict[str, str],
) -> Path:
    program = backend_dir / 'builtin-shaders'
    header = backend_dir / 'builtin_shaders.h'
    source = host_build.tree / 'src/freedreno/vulkan/darwin/backend/builtin_shaders.cc'
    obj = host_build.compile(source, 'tu_shader.cc', backend_dir / 'builtin-shaders.o', '-std=c++20')
    run(tools['clang++'], '-isysroot', sdk, obj, host_library, '-lz', '-o', program)
    print('[mesa] running native arm64 builtin-shaders for A735 (0x43030b00)...', flush=True)
    text = output_of(program)
    if not text.strip():
        raise SystemExit('builtin-shaders produced empty output')
    if not header.is_file() or header.read_text() != text:
        header.write_text(text)
    return header


def build_mesa_backend(
    tree: Path,
    build_dir: Path,
    sdk: Path,
    deployment_target: str,
    python_exe: Path,
    tools: dict[str, str],
    env: dict[str, str],
    jobs: int,
) -> tuple[Path, Path]:
    backend_dir = build_dir / 'metal-backend'
    native_file, cross_file = write_meson_machine_files(backend_dir, sdk, deployment_target, python_exe, tools)

    release = ['buildtype=release', 'b_ndebug=true']
    checked = ['buildtype=debugoptimized']
    without_kernel = 'freedreno-kmds=wsl'

    host = MesonBuild(
        tree, backend_dir / 'build-host-compiler', [without_kernel, *checked],
        native_file=native_file, tools=tools, env=env, cross_file=None, jobs=jobs,
    )
    host_lib = host.archive(backend_dir / 'host-compiler/libturnip.a', vulkan=False, python_exe=python_exe)
    builtin_header = generate_builtin_shaders(host, host_lib, backend_dir, sdk, tools)

    compiler = MesonBuild(
        tree, backend_dir / 'build-compiler', [without_kernel, *release],
        native_file=native_file, tools=tools, env=env, cross_file=cross_file, jobs=jobs,
    )
    compiler.archive(backend_dir / 'compiler/libturnip.a', vulkan=False, python_exe=python_exe)
    (backend_dir / 'compiler/flags').write_text(compiler.flags())

    driver = MesonBuild(
        tree, backend_dir / 'build-driver',
        ['freedreno-kmds=darwin', f'turnip-builtin-shaders={builtin_header}', *release],
        native_file=native_file, tools=tools, env=env, cross_file=cross_file, jobs=jobs,
    )
    driver.archive(backend_dir / 'driver/libadreno.a', vulkan=True, python_exe=python_exe)
    (backend_dir / 'driver/flags').write_text(f'-isystem{tree / "include"}\n')
    return backend_dir / 'compiler', backend_dir / 'driver'


def build_compiler_plugin(
    turnip_dir: Path,
    llvm_root: Path,
    llvm_build: Path,
    llvm_libs: list[Path],
    build_dir: Path,
    sdk: Path,
    deployment_target: str,
    tools: dict[str, str],
    jobs: int,
) -> Path:
    comp_dir = build_dir / 'metal-compiler'
    objects_dir = comp_dir / 'objects'
    objects_dir.mkdir(parents=True, exist_ok=True)

    target_flags = [
        '-target', f'arm64e-apple-macos{deployment_target}',
        '-isysroot', str(sdk),
        '-fstack-protector-strong',
    ]
    turnip_flags = [line for line in (turnip_dir / 'flags').read_text().splitlines() if line]
    includes = [
        f'-isystem{llvm_root / "llvm/include"}',
        f'-isystem{llvm_build / "include"}',
    ]
    cxx_flags = [*target_flags, '-std=c++20', '-O3', '-DNDEBUG', '-fno-rtti', '-fvisibility=hidden', '-Wall', '-Werror', *turnip_flags, *includes]

    sources = sorted((METAL_DIR / 'compiler').glob('*.cpp'))
    wanted = {src.stem + '.o' for src in sources}
    for stale in objects_dir.glob('*.o'):
        if stale.name not in wanted:
            stale.unlink()
    pairs = [(src, objects_dir / f'{src.stem}.o') for src in sources]
    print(f'[compiler] compiling {len(pairs)} C++20 units for arm64e...', flush=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        list(pool.map(lambda p: run(tools['clang++'], *cxx_flags, '-c', p[0], '-o', p[1]), pairs))

    product = comp_dir / 'libAdrenoCompiler.dylib'
    print(f'[compiler] linking {product.name}...', flush=True)
    run(
        tools['clang++'],
        '-dynamiclib',
        '-arch', 'arm64e',
        '-target', f'arm64e-apple-macos{deployment_target}',
        '-isysroot', sdk,
        '-Wl,-dead_strip',
        '-Wl,-S,-x',
        '-install_name', '@rpath/libMetalCompiler.dylib',
        '-Wl,-exported_symbol,_MTLCompiler*',
        '-o', product,
        *(obj for _, obj in pairs),
        turnip_dir / 'libturnip.a',
        *llvm_libs,
        '-lz',
    )
    return product


# Bump COMPILER_CACHE_ABI_VERSION whenever a compiler, IR3, or Mesa patch changes
# emitted shader binary semantics, descriptor/push-constant layouts, or binding
# rules without modifying userland/metal/shader_abi.h. Routine rebuilds or
# unrelated driver edits preserve cached system Metal shaders.
# Scalar color varyings widened for float outputs now retain interpolation precision.
COMPILER_CACHE_ABI_VERSION = "2"


def compiler_identity(plugin: Path | None = None) -> bytes:
    del plugin  # Decoupled from whole dylib bytes to avoid wiping all Metal caches on rebuild.
    digest = hashlib.sha256()
    digest.update(f'compiler-cache-abi-v{COMPILER_CACHE_ABI_VERSION}\0'.encode('utf-8'))
    digest.update((METAL_DIR / 'shader_abi.h').read_bytes())
    return digest.digest()


def build_driver_bundle(
    mesa_tree: Path,
    driver_dir: Path,
    unsigned_plugin: Path,
    build_dir: Path,
    output_dir: Path,
    sdk: Path,
    deployment_target: str,
    pagesize: int,
    tools: dict[str, str],
    jobs: int,
) -> Path:
    drv_work = build_dir / 'metal-driver'
    objects_dir = drv_work / 'objects'
    objects_dir.mkdir(parents=True, exist_ok=True)

    cxx_flags = [
        '-target', f'arm64e-apple-macos{deployment_target}',
        '-isysroot', str(sdk),
        '-std=c++20',
        '-O3',
        '-DNDEBUG',
        '-DNS_BLOCK_ASSERTIONS=1',
        '-fobjc-arc',
        '-fno-exceptions',
        '-fno-rtti',
        '-fvisibility=hidden',
        '-fstack-protector-strong',
        '-Wall', '-Werror',
        '-I', str(mesa_tree / 'include'),
    ]
    units = sorted((METAL_DIR / 'driver').rglob('*.mm'))
    wanted = {u.stem + '.o' for u in units}
    for stale in objects_dir.glob('*.o'):
        if stale.name not in wanted:
            stale.unlink()

    pairs = [(u, objects_dir / f'{u.stem}.o') for u in units]
    print(f'[driver] compiling {len(pairs)} Objective-C++20 units for arm64e...', flush=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        list(pool.map(lambda p: run(tools['clang++'], *cxx_flags, '-c', p[0], '-o', p[1]), pairs))

    frameworks = drv_work / 'frameworks'
    iogpu_dir = frameworks / 'IOGPU.framework'
    iogpu_dir.mkdir(parents=True, exist_ok=True)
    (iogpu_dir / 'IOGPU.tbd').write_text(IOGPU_TBD)

    executable = drv_work / 'TurnipMetal'
    framework_names = ('Foundation', 'CoreFoundation', 'Metal', 'IOSurface', 'IOKit', 'IOGPU')
    print(f'[driver] linking {executable.name}...', flush=True)
    run(
        tools['clang++'],
        '-bundle',
        '-arch', 'arm64e',
        '-target', f'arm64e-apple-macos{deployment_target}',
        '-isysroot', sdk,
        '-Wl,-dead_strip',
        '-Wl,-S,-x',
        '-Wl,-exported_symbol,' + PRINCIPAL_SYMBOL,
        '-F', frameworks,
        '-o', executable,
        *(obj for _, obj in pairs),
        driver_dir / 'libadreno.a',
        *(arg for name in framework_names for arg in ('-framework', name)),
        '-lobjc', '-lz',
    )

    output_dir.mkdir(parents=True, exist_ok=True)
    bundle = output_dir / 'TurnipMetal.bundle'
    shutil.rmtree(bundle, ignore_errors=True)
    contents = bundle / 'Contents'
    macos_dir = contents / 'MacOS'
    resources = contents / 'Resources'
    macos_dir.mkdir(parents=True)
    resources.mkdir(parents=True)

    plist_dst = contents / 'Info.plist'
    shutil.copyfile(METAL_DIR / 'driver/Info.plist', plist_dst)
    plist_dst.chmod(0o644)

    bin_dst = macos_dir / 'TurnipMetal'
    shutil.copyfile(executable, bin_dst)
    bin_dst.chmod(0o755)

    plugin_dst = resources / 'libAdrenoCompiler.dylib'
    shutil.copyfile(unsigned_plugin, plugin_dst)
    plugin_dst.chmod(0o755)

    identity_dst = resources / 'compiler.identity'
    identity_dst.write_bytes(compiler_identity(unsigned_plugin))
    identity_dst.chmod(0o644)

    print(f'[sign] signing {plugin_dst.name} and {bundle.name} (--pagesize {pagesize})...', flush=True)
    run('/usr/bin/codesign', '--force', '--sign', '-', '--pagesize', str(pagesize), plugin_dst)
    run('/usr/bin/codesign', '--force', '--sign', '-', '--pagesize', str(pagesize), bundle)
    return bundle


def verify_bundle(bundle: Path, pagesize: int, tools: dict[str, str]) -> None:
    turnip_bin = bundle / 'Contents/MacOS/TurnipMetal'
    compiler_dylib = bundle / 'Contents/Resources/libAdrenoCompiler.dylib'
    identity = bundle / 'Contents/Resources/compiler.identity'

    if identity.stat().st_size != 32:
        raise SystemExit(f'Invalid compiler.identity size: {identity.stat().st_size}')

    run('/usr/bin/codesign', '--verify', '--deep', '--strict', bundle)

    for label, target in (('TurnipMetal.bundle', bundle), ('libAdrenoCompiler.dylib', compiler_dylib)):
        cs_out = subprocess.run(
            ['/usr/bin/codesign', '-d', '--verbose=4', str(target)],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        ).stdout
        if f'Page size={pagesize}' not in cs_out:
            raise SystemExit(f'{label} does not have Page size={pagesize}:\n{cs_out}')
        if 'Signature=adhoc' not in cs_out:
            raise SystemExit(f'{label} is not ad-hoc signed:\n{cs_out}')

    for binary in (turnip_bin, compiler_dylib):
        file_out = output_of('file', binary)
        if 'arm64e' not in file_out:
            raise SystemExit(f'{binary.name} is not arm64e: {file_out}')
        otool_out = output_of('otool', '-L', binary)
        for line in otool_out.splitlines()[1:]:
            dep = line.strip().split(' ', 1)[0]
            if not dep:
                continue
            if dep.startswith('@rpath/'):
                continue
            if not (dep.startswith('/System/Library/') or dep.startswith('/usr/lib/')):
                raise SystemExit(f'{binary.name} has forbidden non-system dependency: {dep}')

    drv_exports = {
        line.split()[-1]
        for line in output_of(tools['nm'], '-gU', turnip_bin).splitlines()
        if line.strip()
    }
    if PRINCIPAL_SYMBOL not in drv_exports:
        raise SystemExit(f'{turnip_bin.name} missing export {PRINCIPAL_SYMBOL}')

    comp_exports = {
        line.split()[-1]
        for line in output_of(tools['nm'], '-gU', compiler_dylib).splitlines()
        if line.strip()
    }
    missing = [sym for sym in REQUIRED_COMPILER_EXPORTS if sym not in comp_exports]
    if missing:
        raise SystemExit(f'{compiler_dylib.name} missing exports: {missing}')

    print(f'[verify] OK: {bundle} (arm64e, pagesize={pagesize}, clean system-only dylib deps, required exports present)', flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cache-dir', type=Path, required=True, help='directory for cached Mesa and LLVM tarballs')
    parser.add_argument('--build-dir', type=Path, default=REPO_ROOT / 'build/turnip-metal-a735', help='intermediate build directory')
    parser.add_argument('--output-dir', type=Path, default=None, help='output directory for TurnipMetal.bundle (default: <build-dir>/out)')
    parser.add_argument('--sdk', type=Path, default=None, help='macOS SDK path (default: xcrun --show-sdk-path)')
    parser.add_argument('--python', type=Path, default=Path(sys.executable), help='Python 3 interpreter with mako, yaml, packaging')
    parser.add_argument('--deployment-target', default='26.0', help='macOS deployment target (default: 26.0)')
    parser.add_argument('--pagesize', type=int, default=16384, help='codesign page size in bytes (default: 16384)')
    parser.add_argument('--jobs', type=int, default=min(os.cpu_count() or 8, 12), help='parallel build jobs')
    args = parser.parse_args()

    cache_dir = args.cache_dir.resolve()
    build_dir = args.build_dir.resolve()
    output_dir = (args.output_dir or (build_dir / 'out')).resolve()
    sdk = (args.sdk or Path(output_of('xcrun', '--show-sdk-path').strip())).resolve()
    # Preserve symlinks on python_exe so virtualenv pyvenv.cfg discovery remains intact.
    python_exe = Path(os.path.abspath(args.python))

    verify_python_deps(python_exe)

    homebrew_bin = Path('/opt/homebrew/bin')
    homebrew_bison = Path('/opt/homebrew/opt/bison/bin')
    tools = {
        'clang': xcrun_find('clang'),
        'clang++': xcrun_find('clang++'),
        'ar': xcrun_find('ar'),
        'ranlib': xcrun_find('ranlib'),
        'nm': xcrun_find('nm'),
        'strip': xcrun_find('strip'),
        'meson': find_tool('meson', (homebrew_bin,)),
        'ninja': find_tool('ninja', (homebrew_bin,)),
        'cmake': find_tool('cmake', (homebrew_bin,)),
        'bison': find_tool('bison', (homebrew_bison, homebrew_bin)),
    }

    env = os.environ.copy()
    # Put python_exe.parent before /opt/homebrew/bin so #!/usr/bin/env python3 resolves to the venv with mako/yaml.
    path_prefix = [str(python_exe.parent), str(homebrew_bison), str(homebrew_bin)]
    env['PATH'] = ':'.join(path_prefix + [env.get('PATH', '')])

    mesa_tree = prepare_mesa(cache_dir, build_dir)
    llvm_root, llvm_digests = prepare_llvm(cache_dir, build_dir)
    tblgen = build_llvm_native_tblgen(llvm_root, llvm_digests, build_dir, sdk, tools, args.jobs)
    llvm_build, llvm_libs = build_llvm_arm64e(
        llvm_root, llvm_digests, tblgen, build_dir, sdk, args.deployment_target, tools, args.jobs,
    )
    compiler_dir, driver_dir = build_mesa_backend(
        mesa_tree, build_dir, sdk, args.deployment_target, python_exe, tools, env, args.jobs,
    )
    unsigned_plugin = build_compiler_plugin(
        compiler_dir, llvm_root, llvm_build, llvm_libs, build_dir, sdk, args.deployment_target, tools, args.jobs,
    )
    bundle = build_driver_bundle(
        mesa_tree, driver_dir, unsigned_plugin, build_dir, output_dir, sdk, args.deployment_target, args.pagesize, tools, args.jobs,
    )
    verify_bundle(bundle, args.pagesize, tools)


if __name__ == '__main__':
    main()
