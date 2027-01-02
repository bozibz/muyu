#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build NativeAdrenoMetalV2.bundle (arm64e, PAC-rewritten, zero-Vulkan, configurable pagesize) for macOS."""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import plistlib
import shutil
import subprocess
from pathlib import Path

MESA_LIBS = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)

PM4_SOURCES = (
    'src/ib_writer.cpp',
    'src/emitter.cpp',
    'src/sysmem_3d.cpp',
    'src/gmem_a740.cpp',
    'src/ubwc_a740.cpp',
    'src/descriptors_a740.cpp',
)

AIR_SOURCES = (
    'mtlb_parser.cpp',
    'bitcode_reader.cpp',
    'air_metadata.cpp',
    'air_to_nir.cpp',
    'ir3_pipeline.cpp',
    'air_to_nir_cabi.cpp',
    'air_cache.cpp',
)

PAC_REDEFINE_SYMS = (
    '_pthread_create=_nmb_pac_pthread_create',
    '__tlv_atexit=_nmb_pac_tlv_atexit',
    '_atexit=_nmb_pac_atexit',
    '___cxa_atexit=_nmb_pac_cxa_atexit',
    '__dyld_register_func_for_add_image=_nmb_pac_dyld_register_func_for_add_image',
    '__Unwind_Backtrace=_nmb_pac_Unwind_Backtrace',
    '_dlsym=_nmb_pac_dlsym',
)

TARGET_TRIPLE = 'arm64e-apple-macos14.0'
MIN_MACOS = '14.0'
CODESIGN_PAGESIZES = (4096, 16384)
OPT_LEVELS = ('o2', 'o3')
LTO_MODES = ('none', 'thin')
ALLOCATORS = ('system', 'mimalloc')


def validate_build_options(opt_level: str, lto: str, allocator: str) -> None:
    if opt_level not in OPT_LEVELS:
        raise ValueError(f'Unsupported opt level: {opt_level!r} (expected one of {OPT_LEVELS})')
    if lto not in LTO_MODES:
        raise ValueError(f'Unsupported LTO mode: {lto!r} (expected one of {LTO_MODES})')
    if allocator not in ALLOCATORS:
        raise ValueError(f'Unsupported allocator: {allocator!r} (expected one of {ALLOCATORS})')
    if allocator == 'mimalloc':
        raise SystemExit(
            'Allocator "mimalloc" is not cached or pinned offline in this repository '
            '(no unpinned network downloads allowed). '
            'Use --allocator system. See docs/GRAPHICS.md for the supported graphics stacks.'
        )


def build_compile_flags(
    sdk: Path,
    *,
    opt_level: str = 'o2',
    lto: str = 'none',
) -> tuple[list[str], list[str]]:
    """Return (common_cc, common_cxx) flags.

    RustPacBoundary.c uses common_cc and intentionally stays at -O2 without -flto=thin
    so its naked-asm _nmb_pac_call_xN trampolines and renamed nmb_pac_* symbols remain
    in a plain Mach-O object file for rust-pac-rewrite.py.
    """
    if opt_level not in OPT_LEVELS:
        raise ValueError(f'Unsupported opt level: {opt_level!r} (expected one of {OPT_LEVELS})')
    if lto not in LTO_MODES:
        raise ValueError(f'Unsupported LTO mode: {lto!r} (expected one of {LTO_MODES})')
    opt_flag = '-O2' if opt_level == 'o2' else '-O3'
    lto_flags = ['-flto=thin'] if lto == 'thin' else []
    common_cc = [
        'xcrun', 'clang', '-target', TARGET_TRIPLE, '-isysroot', str(sdk),
        f'-mmacosx-version-min={MIN_MACOS}', '-O2', '-DNDEBUG', '-Wall', '-Wextra',
    ]
    common_cxx = [
        'xcrun', 'clang++', '-std=c++20', '-target', TARGET_TRIPLE, '-isysroot', str(sdk),
        f'-mmacosx-version-min={MIN_MACOS}', opt_flag, '-DNDEBUG', *lto_flags, '-Wall', '-Wextra',
        '-Wno-missing-field-initializers',
    ]
    return common_cc, common_cxx


def build_link_flags(
    sdk: Path,
    map_path: Path,
    objs: list[str],
    pac_a: Path,
    mesa_lib_paths: list[str],
    linked_bin: Path,
    *,
    opt_level: str = 'o2',
    lto: str = 'none',
    allocator: str = 'system',
    lto_cache_dir: Path | None = None,
) -> list[str]:
    """Return clang++ -bundle linker invocation preserving PAC and dead-strip flags."""
    validate_build_options(opt_level, lto, allocator)
    opt_flag = '-O2' if opt_level == 'o2' else '-O3'
    lto_link_flags: list[str] = []
    if lto == 'thin':
        lto_link_flags.extend([opt_flag, '-flto=thin'])
        if lto_cache_dir is not None:
            lto_link_flags.append(f'-Wl,-cache_path_lto,{lto_cache_dir}')
    return [
        'xcrun', 'clang++', '-bundle',
        '-target', TARGET_TRIPLE,
        '-isysroot', str(sdk),
        f'-mmacosx-version-min={MIN_MACOS}',
        *lto_link_flags,
        f'-F{sdk / "System/Library/PrivateFrameworks"}',
        '-Wl,-dead_strip',
        '-Wl,-fixup_chains',
        '-Wl,-map,' + str(map_path),
        *objs,
        str(pac_a),
        *mesa_lib_paths,
        '-lz',
        '-framework', 'Foundation',
        '-framework', 'Metal',
        '-framework', 'IOSurface',
        '-framework', 'IOKit',
        '-framework', 'OSLog',
        '-framework', 'IOGPU',
        '-o', str(linked_bin),
    ]


def run(cmd: list[str], env: dict[str, str] | None = None, capture: bool = False) -> subprocess.CompletedProcess[str]:
    print('+', ' '.join(cmd), flush=True)
    return subprocess.run(cmd, env=env, text=True, capture_output=capture, check=True)


def build_target_mesa(mesa_src: Path, mesa_build: Path, sdk: Path, venv_bin: Path | None) -> None:
    if all((mesa_build / lib).is_file() for lib in MESA_LIBS):
        print(f'Reusing existing target Mesa libs in {mesa_build}')
        return
    mesa_build.mkdir(parents=True, exist_ok=True)
    py_bin = str((venv_bin / 'python3') if venv_bin and (venv_bin / 'python3').is_file() else Path(shutil.which('python3') or 'python3'))
    bison_bin = shutil.which('bison', path='/opt/homebrew/opt/bison/bin:' + os.environ.get('PATH', ''))
    if not bison_bin:
        raise SystemExit('Missing GNU bison 3.x (install via brew install bison)')
    env = os.environ.copy()
    prefix_paths = ['/opt/homebrew/opt/bison/bin']
    if venv_bin:
        prefix_paths.insert(0, str(venv_bin))
    env['PATH'] = ':'.join(prefix_paths) + ':' + env.get('PATH', '')

    cross_ini = mesa_build.parent / 'meson-arm64e-cross.ini'
    c_flags = ['-arch', 'arm64e', '-isysroot', str(sdk), f'-mmacosx-version-min={MIN_MACOS}']
    cross_ini.write_text(
        '[binaries]\n'
        "c = 'clang'\n"
        "cpp = 'clang++'\n"
        "objc = 'clang'\n"
        "objcpp = 'clang++'\n"
        "ar = 'ar'\n"
        "strip = 'strip'\n"
        f"python = '{py_bin}'\n"
        f"python3 = '{py_bin}'\n"
        f"bison = '{bison_bin}'\n\n"
        '[built-in options]\n'
        f'c_args = {c_flags!r}\n'
        f'c_link_args = {c_flags!r}\n'
        f'cpp_args = {c_flags!r}\n'
        f'cpp_link_args = {c_flags!r}\n'
        f'objc_args = {c_flags!r}\n'
        f'objcpp_args = {c_flags!r}\n\n'
        '[host_machine]\n'
        "system = 'darwin'\n"
        "cpu_family = 'aarch64'\n"
        "cpu = 'arm64e'\n"
        "endian = 'little'\n\n"
        '[properties]\n'
        'needs_exe_wrapper = true\n'
    )
    if not (mesa_build / 'build.ninja').is_file():
        run(
            [
                'meson', 'setup', str(mesa_build), str(mesa_src),
                '--cross-file', str(cross_ini),
                '--buildtype=release', '-Db_ndebug=true',
                '-Dgallium-drivers=', '-Dvulkan-drivers=freedreno', '-Dfreedreno-kmds=kgsl',
                '-Dtools=', '-Dzstd=disabled', '-Dplatforms=macos',
                '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled',
                '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
                '-Dllvm=disabled', '-Dlibunwind=disabled', '-Dshared-glapi=disabled',
                '-Dxmlconfig=disabled', '-Dshader-cache=disabled', '-Dbuild-tests=false',
                '-Dvideo-codecs=', '-Dvulkan-layers=',
            ],
            env=env,
        )
    run(['ninja', '-C', str(mesa_build), *MESA_LIBS], env=env)


def build_rust_pac_archive(src: Path, work_dir: Path, sdk: Path, llvm_objcopy: str) -> Path:
    cargo_target = work_dir / 'cargo-target'
    env = os.environ.copy()
    env['CARGO_TARGET_DIR'] = str(cargo_target)
    env['RUSTC_BOOTSTRAP'] = '1'
    env['MACOSX_DEPLOYMENT_TARGET'] = MIN_MACOS
    env['SDKROOT'] = str(sdk)
    run(
        [
            env.get('CARGO', 'cargo'), '-Z', 'build-std=std,panic_unwind', 'build',
            '--manifest-path', str(src / 'Cargo.toml'),
            '--locked', '--target', 'arm64e-apple-darwin', '--release',
            '-p', 'native-metal-v2-ffi',
        ],
        env=env,
    )
    raw_a = cargo_target / 'arm64e-apple-darwin/release/libnative_metal_v2_ffi.a'
    if not raw_a.is_file():
        raise SystemExit(f'Missing built Rust staticlib at {raw_a}')
    pac_a = work_dir / 'libnative_metal_v2_ffi_pac.a'
    cmd = [llvm_objcopy]
    for mapping in PAC_REDEFINE_SYMS:
        cmd.extend(['--redefine-sym', mapping])
    cmd.extend([str(raw_a), str(pac_a)])
    run(cmd)
    return pac_a


def audit_binary(binary: Path, map_path: Path, pac_rewrite: Path, pac_archive_name: str) -> None:
    run(['python3', str(pac_rewrite), '--audit-only', str(binary), str(map_path), pac_archive_name])
    file_out = subprocess.check_output(['file', str(binary)], text=True).strip()
    if 'arm64e' not in file_out:
        raise SystemExit(f'Expected arm64e Mach-O binary, got: {file_out}')
    otool_out = subprocess.check_output(['otool', '-L', str(binary)], text=True)
    for bad in ('vulkan', 'turnip', 'm2v', '/opt/homebrew', '/usr/local'):
        if bad in otool_out.lower():
            raise SystemExit(f'Forbidden dylib linkage ({bad}) in otool -L:\n{otool_out}')
    nm_out = subprocess.check_output(['nm', '-u', str(binary)], text=True)
    vk_syms = [ln.strip() for ln in nm_out.splitlines() if ln.strip().startswith(('_vk', 'vk'))]
    if vk_syms:
        raise SystemExit(f'Forbidden Vulkan symbol imports: {vk_syms[:10]}')
    print('Mach-O audit passed:', file_out)


def write_info_plist(dest: Path) -> None:
    plist = {
        'CFBundleExecutable': 'NativeAdrenoMetalV2',
        'CFBundleIdentifier': 'org.droidvm.NativeAdrenoMetalV2',
        'CFBundlePackageType': 'BNDL',
        'CFBundleShortVersionString': '1',
        'CFBundleSupportedPlatforms': ['MacOSX'],
        'CFBundleVersion': '1',
        'LSMinimumSystemVersion': MIN_MACOS,
        'NSPrincipalClass': 'NativeAdrenoMetalDevice',
    }
    dest.parent.mkdir(parents=True, exist_ok=True)
    with dest.open('wb') as f:
        plistlib.dump(plist, f)


def build_bundle(
    src: Path,
    mesa_src: Path,
    out_dir: Path,
    work_dir: Path,
    sdk: Path,
    pac_rewrite: Path,
    venv_bin: Path | None,
    codesign_pagesize: int = 4096,
    opt_level: str = 'o2',
    lto: str = 'none',
    allocator: str = 'system',
) -> Path:
    if codesign_pagesize not in CODESIGN_PAGESIZES:
        raise ValueError(f'Unsupported codesign pagesize: {codesign_pagesize}')
    validate_build_options(opt_level, lto, allocator)
    src = src.resolve()
    mesa_src = mesa_src.resolve()
    out_dir = out_dir.resolve()
    work_dir = work_dir.resolve()
    sdk = sdk.resolve()
    pac_rewrite = pac_rewrite.resolve()
    if not (sdk / 'System/Library/PrivateFrameworks/IOGPU.framework/IOGPU.tbd').is_file():
        raise SystemExit(f'SDK missing PrivateFrameworks/IOGPU.framework: {sdk}')
    llvm_objcopy = shutil.which('llvm-objcopy', path='/opt/homebrew/opt/llvm/bin:' + os.environ.get('PATH', ''))
    if not llvm_objcopy:
        raise SystemExit('Missing llvm-objcopy (expected at /opt/homebrew/opt/llvm/bin/llvm-objcopy)')

    print(f'Build config: opt-level={opt_level}, lto={lto}, allocator={allocator}', flush=True)
    work_dir.mkdir(parents=True, exist_ok=True)
    mesa_build = work_dir / 'mesa-arm64e'
    build_target_mesa(mesa_src, mesa_build, sdk, venv_bin)
    pac_a = build_rust_pac_archive(src, work_dir, sdk, llvm_objcopy)

    obj_dir = work_dir / 'objs'
    obj_dir.mkdir(parents=True, exist_ok=True)

    common_cc, common_cxx = build_compile_flags(sdk, opt_level=opt_level, lto=lto)

    pm4_dir = src / 'cpp/pm4-a740'
    air_dir = src / 'cpp/air-to-nir'
    objc_dir = src / 'objc/NativeAdrenoMetalV2'

    compile_jobs: list[tuple[list[str], Path]] = []
    # Rust <-> C/ObjC PAC boundary
    pac_obj = obj_dir / 'RustPacBoundary.o'
    compile_jobs.append((common_cc + ['-c', str(objc_dir / 'RustPacBoundary.c'), '-o', str(pac_obj)], pac_obj))

    # PM4 emitter + schema includes
    pm4_flags = common_cxx + [
        f'-I{src / "schema/include"}',
        f'-I{pm4_dir / "include"}',
        f'-I{pm4_dir / "third_party/mesa-registers/generated"}',
    ]
    for rel in PM4_SOURCES:
        out_o = obj_dir / ('pm4_' + Path(rel).stem + '.o')
        compile_jobs.append((pm4_flags + ['-c', str(pm4_dir / rel), '-o', str(out_o)], out_o))

    # AIR -> NIR -> IR3 compiler + Mesa headers
    air_flags = common_cxx + [
        '-DHAVE_FUNC_ATTRIBUTE_PACKED=1', '-DNM_AIR_HAS_MESA=1',
        '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
        f'-I{air_dir / "include"}',
        f'-I{air_dir / "src"}',
    ]
    for sub in ('include', 'src', 'src/compiler', 'src/compiler/nir', 'src/freedreno',
                'src/freedreno/common', 'src/freedreno/ir3'):
        air_flags += ['-isystem', str(mesa_src / sub)]
    for sub in ('src', 'src/compiler', 'src/compiler/nir', 'src/freedreno/ir3', 'src/freedreno/isa'):
        air_flags += ['-isystem', str(mesa_build / sub)]
    for name in AIR_SOURCES:
        out_o = obj_dir / ('air_' + Path(name).stem + '.o')
        compile_jobs.append((air_flags + ['-c', str(air_dir / 'src' / name), '-o', str(out_o)], out_o))

    # NativeAdrenoMetalV2 ObjC++ bundle entry point
    mm_flags = common_cxx + [
        '-fobjc-arc', '-Wno-deprecated-declarations', '-Werror=objc-method-access',
        f'-I{src / "schema/include"}',
        f'-I{pm4_dir / "include"}',
        f'-I{pm4_dir / "third_party/mesa-registers/generated"}',
        f'-I{air_dir / "include"}',
        f'-I{objc_dir}',
    ]
    mm_obj = obj_dir / 'NativeAdrenoMetalV2.o'
    compile_jobs.append((mm_flags + ['-c', str(objc_dir / 'NativeAdrenoMetalV2.mm'), '-o', str(mm_obj)], mm_obj))

    def do_compile(job: tuple[list[str], Path]) -> Path:
        cmd, out_o = job
        subprocess.run(cmd, check=True)
        return out_o

    print(f'Compiling {len(compile_jobs)} translation units for {TARGET_TRIPLE}...', flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(os.cpu_count() or 4, len(compile_jobs))) as pool:
        objs = [str(p) for p in pool.map(do_compile, compile_jobs)]

    linked_bin = work_dir / 'NativeAdrenoMetalV2.unrewritten'
    map_path = work_dir / 'NativeAdrenoMetalV2.map'
    mesa_lib_paths = [str(mesa_build / lib) for lib in MESA_LIBS]
    lto_cache_dir: Path | None = None
    if lto == 'thin':
        lto_cache_dir = work_dir / 'lto-cache'
        lto_cache_dir.mkdir(parents=True, exist_ok=True)
    run(
        build_link_flags(
            sdk,
            map_path,
            objs,
            pac_a,
            mesa_lib_paths,
            linked_bin,
            opt_level=opt_level,
            lto=lto,
            allocator=allocator,
            lto_cache_dir=lto_cache_dir,
        )
    )

    bundle_dir = out_dir / 'NativeAdrenoMetalV2.bundle'
    macos_dir = bundle_dir / 'Contents/MacOS'
    macos_dir.mkdir(parents=True, exist_ok=True)
    final_bin = macos_dir / 'NativeAdrenoMetalV2'
    shutil.copy2(linked_bin, final_bin)

    run(['python3', str(pac_rewrite), str(final_bin), str(map_path), pac_a.name, '--retag-uuid'])
    run(['strip', '-x', str(final_bin)])
    audit_binary(final_bin, map_path, pac_rewrite, pac_a.name)

    write_info_plist(bundle_dir / 'Contents/Info.plist')
    subprocess.run(['xattr', '-cr', str(bundle_dir)], check=False)
    pagesize_arg = str(codesign_pagesize)
    run(['codesign', '--force', '--sign', '-', '--pagesize', pagesize_arg, str(final_bin)])
    run(['codesign', '--force', '--sign', '-', '--pagesize', pagesize_arg, str(bundle_dir)])
    sig_info = subprocess.run(['codesign', '-d', '--verbose=4', str(bundle_dir)],
                              capture_output=True, text=True, check=True).stderr
    if f'Page size={pagesize_arg}' not in sig_info:
        raise SystemExit(f'Expected {pagesize_arg}-byte page size signature on {bundle_dir}:\n{sig_info}')
    print(sig_info.strip())
    return bundle_dir


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--src', type=Path, required=True, help='Patched NativeMetal source checkout')
    ap.add_argument('--mesa-src', type=Path, required=True, help='Pinned Mesa source checkout (85fda3b3)')
    ap.add_argument('--out', type=Path, required=True, help='Output directory for NativeAdrenoMetalV2.bundle')
    ap.add_argument('--work-dir', type=Path, default=None, help='Build work directory (default: <out>/../nmv2-work)')
    inputs = Path(os.environ.get('MUYU_INPUTS') or Path.home() / 'muyu-inputs')
    ap.add_argument('--sdk', type=Path, default=inputs / 'MacOSX26.5.sdk')
    ap.add_argument('--pac-rewrite', type=Path,
                    default=Path(__file__).resolve().parents[1] / 'userland/native-metal-v2/rust-pac-rewrite.py')
    ap.add_argument('--venv-bin', type=Path, default=None, help='Optional python venv bin dir for Meson Mako/PyYAML')
    ap.add_argument('--codesign-pagesize', type=int, choices=CODESIGN_PAGESIZES, default=4096,
                    help='codesign --pagesize value (default: 4096)')
    ap.add_argument('--opt-level', choices=OPT_LEVELS, default='o2',
                    help='C++/ObjC++ optimization level (default: o2; o3 is opt-in pending CP3 A/B)')
    ap.add_argument('--lto', choices=LTO_MODES, default='none',
                    help='NativeMetal C++/ObjC++ LTO mode (default: none; thin is opt-in pending CP3 A/B)')
    ap.add_argument('--allocator', choices=ALLOCATORS, default='system',
                    help='Allocator selection (default: system). The offline build requires the system allocator.')
    args = ap.parse_args()
    work_dir = args.work_dir or (args.out.resolve().parent / 'nmv2-work')
    build_bundle(
        args.src, args.mesa_src, args.out, work_dir, args.sdk, args.pac_rewrite,
        args.venv_bin, codesign_pagesize=args.codesign_pagesize,
        opt_level=args.opt_level, lto=args.lto, allocator=args.allocator,
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
