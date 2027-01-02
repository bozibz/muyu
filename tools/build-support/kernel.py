#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the host tools, SDK overlay, platform archives and native XNU 27.3 kernel for muyu."""
import argparse
import hashlib
import json
import lzma
import os
from pathlib import Path
import runpy
import shutil
import struct
import sys
import subprocess
import tomllib

PROJECT = Path('/project')
WORK = Path.cwd()
FILES = Path('/build/downloads')
X = WORK / 'out/x12377'
LINUX = WORK / 'toolchains/linux'
PIN = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
ENV = runpy.run_path(str(WORK / 'scripts/setup-env.py'))
LOCK = ENV['LOCK']
JOBS = os.environ['JOBS']


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def install_runtime():
    apple = PIN['cltools']
    package = json.loads((WORK / 'compat/xnu-linux/linux/appleclang-sources.json').read_text())['apple']
    target = LINUX / 'appleclang/apple-tools'
    target.mkdir(parents=True)
    with (FILES / apple['filename']).open('rb') as stream:
        stream.seek(package['payload_offset'])
        if stream.read(4) != b'pbzx':
            raise ValueError('Unexpected CLTools payload')
        flags, = struct.unpack('>Q', stream.read(8))
        with subprocess.Popen(['cpio', '-id', '--quiet', apple['runtime'], './' + apple['runtime']],
                              cwd=target, stdin=subprocess.PIPE) as unpack:
            while flags & 0x1000000:
                flags, length = struct.unpack('>QQ', stream.read(16))
                data = stream.read(length)
                unpack.stdin.write(lzma.decompress(data) if data.startswith(b'\xfd7zXZ\x00') else data)
            unpack.stdin.close()
            if unpack.wait():
                raise RuntimeError('CLTools extraction failed')
    with (target / apple['runtime']).open('rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() != apple['runtime_sha256']:
            raise ValueError('Unexpected CLTools kernel runtime')


def build_tools():
    cctools = LINUX / 'cctools-work/cctools'
    if ((LINUX / 'bin26/linux-toolchain.json').is_file()
            and (LINUX / 'appleclang/apple-tools' / PIN['cltools']['runtime']).is_file()
            and (cctools / 'include/foreign/libc.h').is_file()
            and (cctools / 'libmacho/.libs/libmacho.a').is_file()
            and (cctools / 'libstuff/.libs/libstuff.a').is_file()):
        return
    sdk = WORK / LOCK['toolchain']['sdk']
    LINUX.mkdir(parents=True, exist_ok=True)
    wheel = PROJECT / 'tools/build-support/openstep_parser-2.0.3-py3-none-any.whl'
    shutil.copyfile(wheel, LINUX / wheel.name)
    tool_env = dict(os.environ, PATH='/usr/lib/ccache:' + os.environ.get('PATH', ''))
    run('python3', WORK / 'compat/xnu-linux/scripts/setup-linux.py', 'build',
        '--sources', WORK / 'toolchains/linux-sources', '--output', LINUX, '--sdk', sdk,
        '--llvm-bin', '/usr/lib/llvm-21/bin', '--jobs', JOBS, env=tool_env)
    config = json.loads((LINUX / 'bin/linux-toolchain.json').read_text())
    config.update(LOCK['toolchain']['bin26'])
    bin26 = LINUX / 'bin26'
    bin26.mkdir()
    for name in ('xcrun', 'target-clang', 'target-clang++', 'target-iig', 'plutil', 'ditto'):
        (bin26 / name).symlink_to(WORK / 'compat/xnu-linux/linux/darwin-tool.py')
    (bin26 / 'linux-toolchain.json').write_text(json.dumps(config))
    install_runtime()


def gunyah_mk():
    ENV['gunyah_mk']()
    path = X / 'gunyah-linux.mk'
    text = path.read_text()
    # Patch 0002 uses BUILD_ROOT/TOOLCHAIN_ROOT instead of upstream DEV_ROOT,
    # so setup-env.py's literal DEV_ROOT replacements no longer point BUILD_ROOT
    # at the mounted builder workspace or strip the private host-deps prefix.
    text = text.replace('BUILD_ROOT ?= /build\n', f'BUILD_ROOT := {WORK}\n')
    for include in ('/usr/include/x86_64-linux-gnu', '/usr/include'):
        text = text.replace(f' -I$(TOOLCHAIN_ROOT)/host-deps{include}', '')
    text = text.replace('$(TOOLCHAIN_ROOT)/host-deps', '')
    path.write_text(text)


def build_headers():
    gunyah_mk()
    ENV['fakeroot'](X / 'fakeroot', int(JOBS))
    if (X / 'kdk').is_dir() and any((X / 'kdk').rglob('*.h')):
        return
    tmp = X / 'build/tmp'
    tmp.mkdir(exist_ok=True)
    run('python3', PROJECT / 'tools/build-support/kdk-headers.py', '--dmg', FILES / PIN['kdk']['filename'],
        X / 'kdk', env=dict(os.environ, TMPDIR=str(tmp)))


def profile_paths(page_profile='mixed16k'):
    if page_profile == '4k':
        suffix = ''
    elif page_profile == 'mixed16k':
        suffix = '-16k'
    else:
        raise ValueError(f'Unknown page profile: {page_profile!r}')
    hdrs_name = f'hdrs{suffix}'
    native_name = f'native{suffix}'
    platform_rel = f'out/x12377/un/build/platform-12377-arm64e{suffix}'
    native_kexts_rel = f'out/x12377/native-kexts{suffix}'
    return {
        'suffix': suffix,
        'hdrs_name': hdrs_name,
        'hdrs_obj': X / f'build/xnu/{hdrs_name}-obj',
        'hdrs_dst': X / f'build/xnu/{hdrs_name}-dst',
        'fakeroot': X / f'fakeroot{suffix}',
        'fakeroot_logs': X / f'build/fakeroot-logs{suffix}',
        'output': WORK / f'out/k27{suffix}',
        'native_name': native_name,
        'obj_name': f'{native_name}-obj',
        'obj': X / f'build/xnu/{native_name}-obj',
        'platform': WORK / platform_rel,
        'platform_rel': platform_rel,
        'native_kexts': WORK / native_kexts_rel,
        'native_kexts_rel': native_kexts_rel,
    }


def platform_kexts_root(obj_name='native-obj'):
    return X / ('native-kexts-16k' if obj_name == 'native-16k-obj' else 'native-kexts')


def prepare_kernel_command(page_profile='mixed16k'):
    paths = profile_paths(page_profile)
    src_dir = WORK / 'k27/x12377'
    if page_profile == '4k':
        return ['bash', src_dir / 'build-kernel.sh']
    env_src = src_dir / 'env.sh'
    script_src = src_dir / 'build-kernel.sh'
    old_line = 'export KERNEL_SDKROOT=$R/out/x12377/fakeroot'
    new_sdk = f"$R/out/x12377/fakeroot{paths['suffix']}"
    env_lines = env_src.read_text().splitlines(keepends=True)
    sdk_indices = [i for i, line in enumerate(env_lines)
                   if 'KERNEL_SDKROOT' in line and not line.lstrip().startswith('#')]
    if len(sdk_indices) != 1 or env_lines[sdk_indices[0]].rstrip('\r\n') != old_line:
        found = [env_lines[i].rstrip('\r\n') for i in sdk_indices]
        raise ValueError(f'Unexpected KERNEL_SDKROOT assignment in {env_src}: {found!r}')
    env_ending = '\r\n' if env_lines[sdk_indices[0]].endswith('\r\n') else '\n'
    env_lines[sdk_indices[0]] = f'export KERNEL_SDKROOT="{new_sdk}"{env_ending}'
    source_line = '. "$HERE/env.sh"'
    script_lines = script_src.read_text().splitlines(keepends=True)
    env_ref_indices = [i for i, line in enumerate(script_lines)
                       if 'env.sh' in line and not line.lstrip().startswith('#')]
    if len(env_ref_indices) != 1 or script_lines[env_ref_indices[0]].rstrip('\r\n') != source_line:
        found = [script_lines[i].rstrip('\r\n') for i in env_ref_indices]
        raise ValueError(f'Unexpected env.sh sourcing in {script_src}: {found!r}')
    script_ending = '\r\n' if script_lines[env_ref_indices[0]].endswith('\r\n') else '\n'
    guard = (
        f'_muyu_caller_sdkroot=${{KERNEL_SDKROOT:-}}{script_ending}'
        f'{source_line}{script_ending}'
        f'if [ -n "$_muyu_caller_sdkroot" ] && [ "$_muyu_caller_sdkroot" != "{new_sdk}" ]; then{script_ending}'
        f'  echo "error: {page_profile} caller KERNEL_SDKROOT mismatch: $_muyu_caller_sdkroot" >&2{script_ending}'
        f'  exit 1{script_ending}'
        f'fi{script_ending}'
        f'if [ "${{KERNEL_SDKROOT:-}}" != "{new_sdk}" ]; then{script_ending}'
        f'  echo "error: {page_profile} KERNEL_SDKROOT mismatch: ${{KERNEL_SDKROOT:-<unset>}}" >&2{script_ending}'
        f'  exit 1{script_ending}'
        f'fi{script_ending}'
    )
    script_lines[env_ref_indices[0]] = guard
    wrapper_dir = WORK / f"k27/x12377{paths['suffix']}"
    wrapper_dir.mkdir(parents=True, exist_ok=True)
    # Keep pinned k27/x12377 untouched; same depth below WORK keeps env.sh's R=../../ resolving to WORK.
    (wrapper_dir / 'env.sh').write_text(''.join(env_lines))
    wrapper_script = wrapper_dir / 'build-kernel.sh'
    wrapper_script.write_text(''.join(script_lines))
    wrapper_script.chmod(0o755)
    return ['bash', wrapper_script]


def refresh_fakeroot_headers(page_profile='mixed16k'):
    paths = profile_paths(page_profile)
    gunyah_mk()
    hdrs_obj = paths['hdrs_obj']
    hdrs_dst = paths['hdrs_dst']
    fakeroot = paths['fakeroot']
    if page_profile != '4k' and not fakeroot.exists() and (X / 'fakeroot').is_dir():
        shutil.copytree(X / 'fakeroot', fakeroot, symlinks=True)
    for source in (WORK / 'k27/iig').rglob('*'):
        if source.is_file():
            target = hdrs_obj / source.relative_to(WORK / 'k27/iig')
            if not target.is_file():
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(source, target)
            else:
                os.utime(target, None)
    logs = paths['fakeroot_logs']
    logs.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, XNU_BUILD_TARGET='installhdrs', XNU_TREE='../k27/xnu', XNU_OBJ=paths['hdrs_name'],
               XNU_ARCH='arm64e', JOBS=JOBS, KERNEL_SDKROOT=str(fakeroot),
               XNU_DEPLOYMENT_TARGET_FLAGS='-miphoneos-version-min=26.0 -DXNU_TARGET_OS_OSX')
    if page_profile == 'mixed16k':
        env['XNU_EXTRA_CFLAGS'] = '-DXNU_ARM64_16K_PAGES=1'
    with (logs / 'installhdrs.log').open('w') as log:
        run(*prepare_kernel_command(page_profile), env=env, stdout=log, stderr=subprocess.STDOUT)
    for src in hdrs_dst.rglob('*'):
        if src.is_file() and not src.is_symlink():
            dst = fakeroot / src.relative_to(hdrs_dst)
            data = src.read_bytes()
            if not dst.is_file() or dst.read_bytes() != data:
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.unlink(missing_ok=True)
                dst.write_bytes(data)
                dst.chmod(0o444)


def ensure_platform_patch(root, patch):
    args = ['patch', '--batch', '--force', '--fuzz=0', '-p1', '-i', str(patch)]
    if subprocess.run([*args, '--dry-run', '--reverse'], cwd=root, capture_output=True).returncode == 0:
        return False
    # Refuse partial edits to unrecognized sources. tools/build invalidates
    # the staged checkout on any change to the platform patch set.
    run(*args, '--dry-run', cwd=root)
    run(*args, cwd=root)
    return True


def compile_platform_object(name, source, obj_name='native-obj'):
    tree = X / 'build/xnu' / obj_name / 'DEVELOPMENT_ARM64_BCM2837'
    record = json.JSONDecoder().raw_decode((tree / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text())[0]
    source = Path(source).resolve()
    if name == 'ArmCpu':
        for patch_name in ('armcpu-spi-counts.patch', 'armcpu-cliffs-arch-irq.patch',
                           'armcpu-tricluster-mcore-spi.patch'):
            patch_path = PROJECT / 'kernel/patches/xnu-12377.121.6/platform' / patch_name
            ensure_platform_patch(source.parent, patch_path)
    out = platform_kexts_root(obj_name) / name
    out.mkdir(parents=True, exist_ok=True)
    destination = out / (source.stem + '.o')
    command, arguments, index = ['/usr/bin/ccache'], record['arguments'], 0
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(destination)]
            index += 1
        elif value in ('-MF', '-MJ', '-MT', '-MQ'):
            index += 1
        elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
            index += 1
        elif value not in ('-MD', '-MMD', '-MP', '-g') and not value.startswith('-W'):
            command.append(value)
        index += 1
    command += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
                '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                '-Wframe-larger-than=2048',   # as in drivers.py
                '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers']
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers')
    result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
    if result.returncode:
        sys.exit(result.stdout + result.stderr)
    (out / 'objects.json').write_text(json.dumps([str(destination)], indent=1) + '\n')
    print(f'{name}: 1 object(s) in {out}')


def build_kernel(incremental=False, page_profile='mixed16k'):
    paths = profile_paths(page_profile)
    output = paths['output']
    output.mkdir(parents=True, exist_ok=True)
    obj = paths['obj']
    if not incremental:
        shutil.copytree(WORK / 'k27/iig', obj, copy_function=shutil.copy)
    platform = paths['platform']
    options = PROJECT / 'kernel/patches/xnu-12377.121.6/platform/armdt-options.patch'
    if ensure_platform_patch(X / 'un', options):
        for stale in (platform / 'ArmDTPlatform').rglob('*.a'):
            stale.unlink()
        for stale in (X / 'un').rglob('*.o'):
            if 'ArmDTPlatform' in str(stale):
                stale.unlink()
    archives = [platform / name / f'lib{name}.a' for name in ('ArmDTPlatform', 'ArmCpu')]
    offsets = PIN['mac17j_segments']
    layout = ' '.join(f'-Wl,-segaddr,{name},{0xfffffff007004000 + offset:#x}' for name, offset in offsets.items())
    sleep_cfg = tomllib.loads((PROJECT / 'boards/muyu/board.toml').read_text())['sleep']
    sdam_off = sleep_cfg['sdam_poll_offset']
    if not (0x40 <= sdam_off <= 0x78):
        raise ValueError(f'sleep.sdam_poll_offset {sdam_off:#x} outside SDAM2 nvmem window 0x40..0x78')
    page_flag = '-DXNU_ARM64_16K_PAGES=1 ' if page_profile == 'mixed16k' else ''
    cs_hash_cache = '0' if page_profile == 'mixed16k' else '1'
    cflags = (f'-DXNU_NATIVE_CS_HASH_CACHE={cs_hash_cache} -DXNU_VM_GUEST=0 -DXNU_OWNER_UNION_SYSTEMOS=1 '
              '-DXNU_OWNER_DATA_MOUNT=1 -DXNU_NATIVE_RAM_BLOCK=1 -DXNU_OWNER_CACHE_MOUNT=1 '
              '-DXNU_OWNER_BOOT_MANIFEST=1 -DXNU_OWNER_CACHE_STARTUP=1 '
              f'{page_flag}-DPIANO_SLEEP_SDAM_OFFSET={sdam_off:#x} -ffile-prefix-map=/build/builder/=')
    firehose_root = (paths['fakeroot']
                     if (paths['fakeroot'] / 'usr/local/lib/kernel-arm64e/libfirehose_kernel.a').is_file()
                     else X / 'fakeroot')
    firehose = firehose_root / 'usr/local/lib/kernel-arm64e'
    linker = f'-Wl,-no_fixup_chains -Wl,-threaded_starts_section -Wl,-oso_prefix,{WORK}/ -L{firehose} -lfirehose_kernel'
    identity = runpy.run_path(str(PROJECT / 'tools/project_identity.py'))
    xnu_version = tomllib.loads((PROJECT / 'pins/kernel.lock.toml').read_text())['xnu']['version']
    env = dict(os.environ, KERNEL_BUILDER='muyu',
               KERNEL_BUILD_OBJROOT=f"xiaomipad7pro-macos-{identity['version']()}/{xnu_version}",
               KERNEL_SDKROOT=str(paths['fakeroot']),
               XNU_ARCH='arm64e', XNU_OBJ=paths['native_name'], XNU_ARM_DT_PLATFORM='1',
               XNU_ARMCPU='1', XNU_TREE='../k27/xnu', KDK='kdk', XNU_SOURCE_CORECRYPTO14='0',
               CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers',
               XNU_DEPLOYMENT_TARGET_FLAGS='-miphoneos-version-min=26.0 -DXNU_TARGET_OS_OSX',
               XNU_EXTRA_CFLAGS=cflags, XNU_LD_ARCHIVES=linker,
               XNU_KC_SEGADDRS=f'-Wl,-rename_section,__TEXT,__cstring,__TEXT_EXEC,__cstring {layout}')
    (obj / 'DEVELOPMENT_ARM64_BCM2837/version.c').unlink(missing_ok=True)
    command = prepare_kernel_command(page_profile)
    if not incremental:
        log = output / 'bootstrap.log'
        with log.open('w') as stream:
            result = subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT)
        if result.returncode and not (obj / 'DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').is_file():
            raise RuntimeError(f'XNU bootstrap failed; see {log}')
    for name, script in [('ArmDTPlatform', 'rtc'), ('ArmCpu', 'cpu')]:
        (platform / name).mkdir(parents=True, exist_ok=True)
        if name == 'ArmCpu':
            # UniXNU/ArmCpu @ 3c8744f absorbs the legacy DroidVM ArmCpu-*.patch
            # series and adds ArmCpuSleep.h / ArmCpuPsciIdle.h. Stage all three
            # source files cleanly and let --platform-compile apply our SM8635
            # platform patches (armcpu-spi-counts.patch, armcpu-cliffs-arch-irq.patch,
            # armcpu-tricluster-mcore-spi.patch).
            recipe = (
                '#!/usr/bin/env bash\n'
                'set -euo pipefail\n'
                f'cd "{WORK}"\n'
                f'platform="{paths["platform_rel"]}/ArmCpu"\n'
                'cp out/x12377/un/drivers/ArmCpu/ArmCpu.cpp "$platform/ArmCpu.cpp"\n'
                'cp out/x12377/un/drivers/ArmCpu/ArmCpuSleep.h "$platform/ArmCpuSleep.h"\n'
                'cp out/x12377/un/drivers/ArmCpu/ArmCpuPsciIdle.h "$platform/ArmCpuPsciIdle.h"\n'
                'python3 /project/tools/build-support/kernel.py --platform-compile '
                f'ArmCpu "$platform/ArmCpu.cpp" --obj "{paths["obj_name"]}"\n'
                f'/usr/lib/llvm-21/bin/llvm-ar rcs "$platform/libArmCpu.a" '
                f'"{paths["native_kexts_rel"]}/ArmCpu/ArmCpu.o"\n'
            )
        else:
            recipe = (WORK / f'k27/build-platform-{script}.sh').read_text()
            recipe = recipe.replace('--obj k27-obj', f"--obj {paths['obj_name']}")
            recipe = recipe.replace('out/x12377/un/build/platform-12377-arm64e', paths['platform_rel'])
            recipe = recipe.replace('out/x12377/native-kexts/', f"{paths['native_kexts_rel']}/")
            recipe = recipe.replace('python3 scripts/build-native-kext.py',
                                    'python3 /project/tools/build-support/kernel.py --platform-compile')
            power = WORK / 'patches/drivers/ArmDTPlatform-power-hierarchy.patch'
            adjusted = WORK / 'k27/ArmDTPlatform-power-hierarchy.patch'
            adjusted.write_text(power.read_text().replace('  return "()";', '  return "(\'options\')";'))
            recipe = recipe.replace('patches/drivers/ArmDTPlatform-power-hierarchy.patch', str(adjusted))
        adapted = WORK / f"k27/build-native-{script}{paths['suffix']}.sh"
        adapted.write_text(recipe)
        run('bash', adapted)
    env.update(XNU_LD_ARCHIVES=linker + ''.join(f' -Wl,-force_load,{a}' for a in archives),
               XNU_ARCHIVE_DEPS=' '.join(map(str, archives)))
    log = output / 'kernel.log'
    with log.open('w') as stream:
        run(*command, env=env, stdout=stream, stderr=subprocess.STDOUT)
    kernel = output / 'kernel.next.macho'
    shutil.copyfile(obj / 'DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf', kernel)
    kernel.replace(output / 'kernel.macho')


if __name__ == '__main__':
    if len(sys.argv) >= 4 and sys.argv[1] == '--platform-compile':
        obj_name = sys.argv[5] if len(sys.argv) >= 6 and sys.argv[4] == '--obj' else 'native-obj'
        compile_platform_object(sys.argv[2], sys.argv[3], obj_name)
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument('--incremental', action='store_true')
        parser.add_argument('--refresh-headers', action='store_true')
        parser.add_argument('--page-profile', choices=('4k', 'mixed16k'), default='mixed16k')
        args = parser.parse_args()
        if not args.incremental:
            build_tools()
            build_headers()
            if args.page_profile == 'mixed16k':
                refresh_fakeroot_headers(args.page_profile)
        elif args.refresh_headers:
            refresh_fakeroot_headers(args.page_profile)
        build_kernel(args.incremental, args.page_profile)
