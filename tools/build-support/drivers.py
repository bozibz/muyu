#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile Xiaomi Pad 7 Pro (muyu) Phase 1A MVP native driver objects against XNU 27.3."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tomllib
import zlib

PROJECT = Path('/project')
WORK = Path.cwd()
INPUTS = Path('/build/driver-inputs')
K27 = PROJECT / 'tools/k27'
K273 = PROJECT / 'tools/k273'
DRIVERS = PROJECT / 'drivers'
ADSP = DRIVERS / 'soc/adsp'
PAGE_PROFILES = ('4k', 'mixed16k')
PAGE_PROFILE = 'mixed16k'
OUTPUT = Path('/build/native-kexts')
INCLUDE = OUTPUT / 'include'
PERSISTENT_OUTPUT = Path('/build/persistent-kexts')
PIN = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
GLUE = K27 / 'NativeKextGlue.cpp'
os.environ['PIANO_K27_TREE'] = str(WORK)


def profile_paths(page_profile='mixed16k'):
    if page_profile == '4k':
        suffix = ''
    elif page_profile == 'mixed16k':
        suffix = '-16k'
    else:
        raise ValueError(f'Unknown page profile: {page_profile!r}')
    output = Path(f'/build/native-kexts{suffix}')
    native_name = f'native{suffix}'
    return {
        'suffix': suffix,
        'output': output,
        'include': output / 'include',
        'persistent_output': Path(f'/build/persistent-kexts{suffix}'),
        'obj_name': f'{native_name}-obj',
        'tree': WORK / f'out/x12377/build/xnu/{native_name}-obj/DEVELOPMENT_ARM64_BCM2837',
        'gen_input': Path(f'/build/input{suffix}'),
        'gen_backlight': Path(f'/build/backlight{suffix}'),
        'gen_video': Path(f'/build/video{suffix}'),
        'gen_wifi': Path(f'/build/wifi{suffix}'),
        'gen_bluetooth': Path(f'/build/bluetooth{suffix}'),
    }


def configure_profile(page_profile='mixed16k'):
    global PAGE_PROFILE, OUTPUT, INCLUDE, PERSISTENT_OUTPUT
    paths = profile_paths(page_profile)
    PAGE_PROFILE = page_profile
    OUTPUT = paths['output']
    INCLUDE = paths['include']
    PERSISTENT_OUTPUT = paths['persistent_output']
    return paths


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def stage_common_headers():
    INCLUDE.mkdir(parents=True, exist_ok=True)
    for src in (DRIVERS / 'common/smmu/Sm8750SmmuLock.h', DRIVERS / 'common/smmu/DramStage1.h',
                DRIVERS / 'common/log/LogLine.h',
                DRIVERS / 'soc/frametrace/FrameTrace.h', DRIVERS / 'soc/gpu/DisplayHold.h',
                DRIVERS / 'soc/gpu/GpuFrame.h',
                DRIVERS / 'common/include/SurfacePixels.h',
                DRIVERS / 'common/include/MuyuGpuUbwc.h',
                DRIVERS / 'common/include/MuyuConfig.h',
                DRIVERS / 'common/include/MuyuFrameDeadline.h'):
        dst = INCLUDE / src.name
        if not dst.is_file() or dst.read_bytes() != src.read_bytes():
            dst.write_bytes(src.read_bytes())


def replace_exact(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f'Unexpected {label} source (expected 1 match for {old!r})')
    return text.replace(old, new)


def _compile_objects(name, sources, target, includes=(), defines=(),
                     c_recipe='bsd/DEVELOPMENT/bsd_init.o.json', extra_flags=()):
    tree = profile_paths(PAGE_PROFILE)['tree']
    recipes = {
        suffix: json.JSONDecoder().raw_decode((tree / rel).read_text())[0]
        for suffix, rel in (('.cpp', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'), ('.c', c_recipe))
    }
    target = Path(target)
    target.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers')
    env.pop('SDKROOT', None)
    jobs = max(1, int(os.environ.get('JOBS', '8')))

    def build_one(src):
        source = Path(src).resolve()
        destination = target / (source.stem + '.o')
        record = recipes['.c' if source.suffix == '.c' else '.cpp']
        # An optional private bridge object contains the mounted vendor
        # image. Keep it out of ccache and always assemble the checked file.
        command = [] if source.name == 'KeyboardBridge.c' else ['/usr/bin/ccache']
        arguments, index = record['arguments'], 0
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
        for include in includes:
            command += ['-I', str(include)]
        tag_name = re.sub(r'^(Sm8750|Sm8635|Adreno830|Erhai|Muyu)', '', name) or name
        command += ['-I', str(DRIVERS / 'common/include'), f'-DSM8750_KEXT_NAME="{tag_name}"']
        for define in defines:
            command += ['-U', define[2:]] if define.startswith('U:') else ['-D', define]
        command += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
                    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                    '-Wframe-larger-than=2048',   # a kernel stack is 16 KiB; Linux's CONFIG_FRAME_WARN on arm64
                    '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
                    *extra_flags]
        result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        return str(destination)

    if len(sources) > 1 and jobs > 1:
        with ThreadPoolExecutor(max_workers=min(jobs, len(sources))) as pool:
            objects = list(pool.map(build_one, sources))
    else:
        objects = [build_one(s) for s in sources]
    (target / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')
    print(f'{name}: {len(objects)} object(s) in {target}')


def compile_driver(name, sources, includes=(), defines=(), descriptor=None, destination=None, extra_flags=()):
    destination = OUTPUT if destination is None else Path(destination)
    stage_common_headers()
    if (INPUTS / PIN['mac_sdk']['directory']).is_dir():
        sdk_headers()
    target = destination / name
    shutil.rmtree(target, ignore_errors=True)
    _compile_objects(name, [*sources, GLUE], target, includes=includes, defines=defines, extra_flags=extra_flags)
    objects = target / 'objects.json'
    if name == 'MuyuGpu':
        run('python3', K27 / 'coalesce-weak.py', objects, target / 'coalesced')
        objects = target / 'coalesced/objects.json'
    spec = json.loads((descriptor or K27 / 'kext' / (name + '.json')).read_text())
    if name == 'NativeUfs':
        spec.setdefault('libraries', {})['com.unixnu.driver.ARMPlatformStandIn'] = '1.0.0'
    spec['objects'] = str(objects)
    (destination / (name + '.json')).write_text(json.dumps(spec, indent=2) + '\n')


def _ensure_link(dst, src):
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    dst.symlink_to(src)


def sdk_headers():
    stage_common_headers()
    sdk = INPUTS / PIN['mac_sdk']['directory']
    headers = sdk / 'System/Library/Frameworks/Kernel.framework/Headers'
    (INCLUDE / 'IOKit').mkdir(parents=True, exist_ok=True)
    for group in ('storage', 'graphics', 'hidsystem', 'hid', 'hidevent'):
        _ensure_link(INCLUDE / 'IOKit' / group, headers / 'IOKit' / group)
    _ensure_link(INCLUDE / 'IOKit/network', DRIVERS / 'common/network/include')
    _ensure_link(INCLUDE / 'HIDDriverKit', headers / 'HIDDriverKit')
    _ensure_link(INCLUDE / 'TargetConditionals.h', sdk / 'usr/include/TargetConditionals.h')
    shim = OUTPUT / 'include-shim/IOKit/hid'
    shim.mkdir(parents=True, exist_ok=True)
    priv = shim / 'IOHIDPrivateKeys.h'
    if not priv.is_file():
        priv.write_text('/* MacOSX26.5.sdk IOHIDDevice.h includes this omitted private header */\n#pragma once\n')
    # IOHIDEventService.h conditionally includes this private header. The
    # keyboard activity observer only uses the public opaque Action callback.
    event = shim / 'IOHIDEvent.h'
    if not (headers / 'IOKit/hid/IOHIDEvent.h').exists():
        event.write_text('#pragma once\nclass IOHIDEvent;\n')
    return headers


def display_abi():
    run('make', '-C', INPUTS / 'lzfse', '-j' + os.environ.get('JOBS', '8'))
    decompress = K273 / 'decompress-kernelcache.py'
    linux_tool = INPUTS / 'decompress.py'
    source = replace_exact(decompress.read_text(), "'/usr/bin/compression_tool', '-decode', '-a', 'lzfse'",
                           "str(Path(__file__).parent / 'lzfse/build/bin/lzfse'), '-decode'", 'decompress')
    linux_tool.write_text(source)
    for key in ('display_reference', 'desktop_collection'):
        pin = PIN[key]
        out_bin = INPUTS / (key + '.bin')
        out_bin.unlink(missing_ok=True)
        run('python3', linux_tool, INPUTS / 'apple' / pin['build'] / pin['member'], out_bin,
            '--sha256', pin['sha256'])
    ref = INPUTS / 'display_reference.bin'
    base = INPUTS / 'desktop_collection.bin'
    family = 'com.apple.iokit.IOMobileGraphicsFamily'
    classes = ['IOMobileFramebuffer', 'IOMobileFramebufferLegacy', 'IOMFBSwapIORequest']
    run('python3', K273 / 'check-family-abi.py', '--vtables-only', ref, base,
        *(f'{cls}@{family}' for cls in classes))
    header = INCLUDE / 'IOMobileFramebufferABI.h'
    header.unlink(missing_ok=True)
    run('python3', WORK / 'scripts/gen-iomfb-abi.py', ref, header)
    lines = header.read_text().splitlines(keepends=True)
    updated = []
    hits = 0
    for line in lines:
        if ('iomfbLegacyState' in line or 'static_assert' in line) and '0x1dd8' in line:
            line = line.replace('0x1dd8', '0x23a0')
            hits += 1
        updated.append(line)
    if hits < 1:
        raise ValueError('Unexpected IOMobileFramebufferABI.h offset layout')
    header.write_text(''.join(updated))


def platform_standin():
    platform = DRIVERS / 'common/platform'
    compile_driver(
        'ARMPlatformStandIn',
        [
            platform / 'ARMPlatformStandIn.cpp',
            platform / 'UsbCableKeys.cpp',
            platform / 'PianoUsbHostStandIn.cpp',
            DRIVERS / 'common/smmu/Sm8750SmmuLock.cpp',
            platform / 'SepManagerStandIn.cpp',
            platform / 'KeyStoreStandIn.cpp',
            platform / 'DiagnosticDataReadOnly.cpp',
            platform / 'WifiModuleVendor.cpp',
            platform / 'FairPlayIdentity.cpp',
            platform / 'MinimalAppleACM.cpp',
            platform / 'MinimalAppleACMProbe.cpp',
            platform / 'MinimalAppleACMRegistry.c',
            platform / 'MinimalAppleSEP.cpp',
            platform / 'MinimalAppleSEPProbe.cpp',
            platform / 'MinimalAppleSEPRegistry.c',
            platform / 'MinimalAppleSEPMuyuBridge.cpp',
            platform / 'MuyuAuthBridge.cpp',
            platform / 'MuyuAppleSmc.cpp',
        ],
        includes=[INCLUDE, platform],
        defines=['MINIMAL_SEP_HAVE_PLATFORM_BRIDGE=1', 'MINIMAL_SEP_HAVE_QTEE_BRIDGE=1'],
    )
    target = OUTPUT / 'ARMPlatformStandIn'
    objects_json = target / 'objects.json'
    objects = json.loads(objects_json.read_text())
    for stem, cpp_name in (
        ('MinimalAppleACM', 'MinimalAppleACM.cpp'),
        ('MinimalAppleSEP', 'MinimalAppleSEP.cpp'),
    ):
        obj = target / f'{stem}.o'
        late = target / f'{stem}.late.o'
        run(
            '/usr/lib/llvm-21/bin/llvm-objcopy',
            '--remove-section=__DATA,__mod_init_func',
            f'--globalize-symbol=__GLOBAL__sub_I_{cpp_name}',
            obj,
            late,
        )
        objects = [str(late) if item == str(obj) else item for item in objects]
    objects_json.write_text(json.dumps(objects, indent=1) + '\n')
    descriptor = OUTPUT / 'ARMPlatformStandIn.json'
    spec = json.loads(descriptor.read_text())
    spec['stands_in_for'].append('com.apple.driver.AppleSEPManager')
    libs = spec.setdefault('libraries', {})
    for kpi in (
        'com.apple.kpi.bsd',
        'com.apple.kpi.mach',
        'com.apple.kpi.private',
        'com.apple.kpi.unsupported',
    ):
        libs.setdefault(kpi, '18.0.0')
    spec.setdefault('personalities', {})['AppleKeyStore'] = {
        'CFBundleIdentifier': 'com.unixnu.driver.ARMPlatformStandIn',
        'IOClass': 'AppleKeyStore',
        'IOMatchCategory': 'AppleKeyStore',
        'IOProviderClass': 'IOResources',
        'IOResourceMatch': 'IOKit',
        'IOUserClientClass': 'AppleKeyStoreUserClient',
    }
    local = json.loads((platform / 'ARMPlatformStandIn.json').read_text())
    spec['personalities'].update(local['personalities'])
    descriptor.write_text(json.dumps(spec, indent=2) + '\n')


def storage_driver(persistent=False):
    includes = [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk']
    defines = ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'NATIVE_UFS_SM8635=1',
               'NATIVE_UFS_UNVERIFIED_ROOT=1']
    if PAGE_PROFILE == 'mixed16k':
        defines.append('XNU_NATIVE_CS_HASH_CACHE=0')
    if persistent:
        defines.append('NATIVE_UFS_DATA_WRITES=1')
    compile_driver('NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'], includes, defines,
                   destination=PERSISTENT_OUTPUT if persistent else OUTPUT)


def _write_muyu_dpu_board_header():
    import dpu_board
    dpu_board.write_header(PROJECT, INCLUDE)


def dpu_driver():
    _write_muyu_dpu_board_header()
    display = DRIVERS / 'soc/display'
    dpu = display / 'PianoDpu'
    adapter = display / 'dpu'
    # A negative __has_include lookup is not a dependency for direct-mode
    # ccache. Make adding or removing the optional local input a new key.
    use_sde = (INCLUDE / 'MuyuSdeRscProgram.h').is_file()
    compile_driver(
        'PianoDpu',
        [dpu / 'PianoDpu.cpp', dpu / 'DpuFlip.cpp', dpu / 'DpuSlices.cpp'],
        [INCLUDE, adapter],
        ['PIANO_DPU_IOSURFACE_CACHE_MODE=1', f'MUYU_SDE_PROGRAM={int(use_sde)}'],
        descriptor=adapter / 'PianoDpu.json',
    )


def display_gop():
    _write_muyu_dpu_board_header()
    display = DRIVERS / 'soc/display'
    compile_driver('NativeGopDisplay', [display / 'NativeGopDisplay/NativeGopDisplay.cpp'],
                   [INCLUDE, display, PROJECT / 'userland/gop-shot'], ['NATIVE_GOP_IOMFB_ABI=2'])


def null_ethernet():
    compile_driver('PianoNullEthernet', [DRIVERS / 'common/network/PianoNullEthernet/PianoNullEthernet.cpp'], [INCLUDE])


def software_aes():
    crypto = DRIVERS / 'common/crypto'
    compile_driver('SoftwareAES', [crypto / 'NativeAES.cpp'], [crypto], defines=['NATIVE_AES_DARWIN26=1'],
                   descriptor=crypto / 'SoftwareAES.json')


def touch_driver():
    touch = DRIVERS / 'board/muyu/touch'
    fw_bin = INPUTS / 'vendor/novatek_nt36532_o81_fw_csot.bin'
    if not fw_bin.is_file():
        raise FileNotFoundError(f'Missing Novatek CSOT firmware: {fw_bin}')
    gen_dir = OUTPUT / 'MuyuTouch-gen'
    gen_dir.mkdir(parents=True, exist_ok=True)
    fw_c = gen_dir / 'TouchFirmware.c'
    data = fw_bin.read_bytes()
    marker = f'// input sha256: {hashlib.sha256(data).hexdigest()}\n'
    if not fw_c.is_file() or not fw_c.read_text().endswith(marker):
        lines = ['#include <stdint.h>\n', 'const uint8_t native_touch_firmware[] = {\n']
        for i in range(0, len(data), 16):
            lines.append('  ' + ','.join(f'0x{b:02x}' for b in data[i:i + 16]) + ',\n')
        lines.append('};\n')
        lines.append(f'const uint32_t native_touch_firmware_size = {len(data)}u;\n')
        fw_c.write_text(''.join(lines) + marker)
    sources = [
        touch / 'MuyuTouch.cpp',
        touch / 'GeniSpi.c',
        touch / 'NvtProtocol.c',
        touch / 'NvtTouchCore.c',
        fw_c,
    ]
    compile_driver(
        'MuyuTouch', sources, [INCLUDE, OUTPUT / 'include-shim', touch],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=touch / 'MuyuTouch.json',
    )


def input_driver():
    inp = DRIVERS / 'board/muyu/input'
    gen_dir = profile_paths(PAGE_PROFILE)['gen_input']
    gen_dir.mkdir(parents=True, exist_ok=True)
    run(sys.executable, inp / 'board-header.py', PROJECT / 'boards/muyu/board.toml',
        gen_dir / 'MuyuInputBoard.h')
    compile_driver(
        'PianoInput',
        [inp / 'PianoInput.cpp'],
        [gen_dir, inp, DRIVERS / 'soc/display/common',
         INCLUDE, OUTPUT / 'include-shim'],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'MUYU_INPUT_BOARD=1'],
        descriptor=inp / 'PianoInput.json',
    )


def backlight_driver():
    bl = DRIVERS / 'board/muyu/backlight'
    gen_dir = profile_paths(PAGE_PROFILE)['gen_backlight']
    gen_dir.mkdir(parents=True, exist_ok=True)
    run(sys.executable, bl / 'board-header.py', PROJECT / 'boards/muyu/board.toml',
        gen_dir / 'MuyuBacklightBoard.h')
    compile_driver(
        'MuyuBacklight',
        [bl / 'MuyuBacklight.cpp'],
        [gen_dir, bl, DRIVERS / 'board/muyu/audio', INCLUDE],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=bl / 'MuyuBacklight.json',
    )


def peripheral_probes():
    # Native CMIO and the DP controller, without the virtual USB controller
    # or a scanout/display personality. No change to ordinary MVP selection.
    for name, folder in [('MuyuCamera', 'camera'), ('PianoDp', 'display/PianoDp')]:
        base = DRIVERS / 'soc' / folder
        compile_driver(
            name, [base / (name + '.cpp')], [base, INCLUDE],
            defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'MUYU_PERIPHERAL_PROBE_ONLY=1'],
            descriptor=base / (name + '.json'),
        )


def keyboard_driver(embedded=False):
    kb = DRIVERS / 'board/muyu/keyboard'
    sources = [kb / 'MuyuKeyboard.cpp']
    defines = ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1']
    if embedded:
        from keyboard_bridge import checked_image
        checked_image('/muyu-keyboard-bridge.bin')
        defines.append('MUYU_KEYBOARD_HAS_EMBEDDED_FW=1')
        sources.append(kb / 'KeyboardBridge.c')
    compile_driver(
        'MuyuKeyboard',
        sources,
        [kb, INCLUDE, OUTPUT / 'include-shim'],
        defines=defines,
        descriptor=kb / 'MuyuKeyboard.json',
    )


def sensors_driver():
    sn = DRIVERS / 'board/muyu/sensors'
    sensors_default = 1 if PAGE_PROFILE == 'mixed16k' else 0
    compile_driver(
        'MuyuSensors',
        [sn / 'MuyuSensors.cpp', sn / 'SensorsCore.c'],
        [sn, DRIVERS / 'common/hid', INCLUDE, OUTPUT / 'include-shim'],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', f'MUYU_SENSORS_DEFAULT={sensors_default}'],
        descriptor=sn / 'MuyuSensors.json',
    )


def policy_driver():
    pol = DRIVERS / 'common/policy'
    compile_driver(
        'Sm8750Policy',
        [pol / 'Sm8750Policy.cpp'],
        [pol, INCLUDE],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=pol / 'Sm8750Policy.json',
    )


def devproxy_driver():
    devproxy = DRIVERS / 'common/MuyuDevProxy'
    compile_driver(
        'MuyuDevProxy',
        [devproxy / 'MuyuDevProxy.cpp'],
        [devproxy, INCLUDE],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=devproxy / 'MuyuDevProxy.json',
    )


def gpu_driver():
    gpu = DRIVERS / 'soc/gpu'
    vendor = INPUTS / 'vendor'
    blobs = [
        ('native_adreno_firmware_image', vendor / 'gen71100_gmu.bin'),
        ('native_adreno_sqe_firmware_image', vendor / 'gen71100_sqe.fw'),
        ('native_adreno_zap_image', vendor / 'gen71100_zap.mbn'),
    ]
    fw_dir = OUTPUT / 'MuyuGpu-fw'
    fw_dir.mkdir(parents=True, exist_ok=True)
    fw_c = fw_dir / 'muyu_gpu_fw.c'
    key = hashlib.sha256()
    for sym, path in blobs:
        if not path.is_file():
            sys.exit(f'Missing GPU firmware blob: {path}')
        key.update(sym.encode() + b'\0' + path.read_bytes() + b'\0')
    stamp = fw_dir / '.fw.sha256'
    if not (fw_c.is_file() and stamp.is_file() and stamp.read_text() == key.hexdigest()):
        parts = ['#include <stdint.h>\n']
        for sym, path in blobs:
            data = path.read_bytes()
            parts.append(f'const uint8_t {sym}[{len(data)}] = {{\n')
            for off in range(0, len(data), 16):
                parts.append('  ' + ','.join(f'0x{b:02x}' for b in data[off:off + 16]) + ',\n')
            parts.append('};\n')
            parts.append(f'const uint64_t {sym}_size = {len(data)}ULL;\n')
        fw_c.write_text(''.join(parts))
        stamp.write_text(key.hexdigest())

    build_digest = hashlib.sha256()
    for path in sorted((gpu / 'drivers/Adreno740').glob('Native*')):
        if path.is_file():
            build_digest.update(path.name.encode())
            build_digest.update(path.read_bytes())
    build_id_def = f'NATIVE_GPU_BUILD_ID=0x{build_digest.hexdigest()[:16]}ULL'

    sources = [
        gpu / 'kits/AdrenoFirmware/AdrenoFirmware.c',
        gpu / 'kits/AdrenoFirmware/AdrenoHfi.c',
        gpu / 'kits/AdrenoFirmware/AdrenoHfiStartup.c',
        gpu / 'kits/AdrenoFirmware/AdrenoHfiVotes.c',
        gpu / 'kits/AdrenoPM4/AdrenoPM4.c',
        *sorted((gpu / 'kits/ArmSmmu4K').glob('ArmSmmu4K*.c')),
        gpu / 'soc/ShengGmu.c',
        gpu / 'soc/ShengGmuCommandDb.c',
        gpu / 'package/ShengGmuVotes.c',
        gpu / 'core/GpuCache.cpp',
        gpu / 'core/GpuDevice.cpp',
        gpu / 'core/GpuMemory.cpp',
        gpu / 'core/GpuResidency.cpp',
        gpu / 'core/GpuScheduler.cpp',
        gpu / 'core/GpuSpace.cpp',
        gpu / 'core/GpuSurfaceCache.cpp',
        gpu / 'core/GpuUserClient.cpp',
        gpu / 'package/MuyuGpuTurnipBridge.cpp',
        *sorted((gpu / 'drivers/Adreno740').glob('NativeAdreno*.cpp')),
        gpu / 'package/GpuPowerProbe.cpp',
        gpu / 'macos/MuyuGpu.cpp',
        fw_c,
    ]
    includes = [
        INCLUDE,
        OUTPUT / 'include-shim',
        gpu,
        gpu / 'core',
        gpu / 'macos',
        gpu / 'package',
        gpu / 'soc',
        gpu / 'generated',
        gpu / 'drivers/Adreno740',
        gpu / 'kits/AdrenoFirmware',
        gpu / 'kits/AdrenoPM4',
        gpu / 'kits/ArmSmmu4K',
    ]
    compile_driver(
        'MuyuGpu', sources, includes,
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', build_id_def],
        descriptor=gpu / 'MuyuGpu.json',
    )


def video_driver(persistent):
    video = DRIVERS / 'soc/video/PianoVideo'
    fw_path = INPUTS / 'vendor/vpu30_2v.mbn'
    expected_size = 2331336
    expected_sha = '900bd7ff545789b8a0c4cac214a842dfa16071f51bcdc286c12a1d520a7540e9'
    if fw_path.is_file():
        fw_bytes = fw_path.read_bytes()
        fw_sha = hashlib.sha256(fw_bytes).hexdigest()
        if len(fw_bytes) != expected_size or fw_sha != expected_sha:
            sys.exit(f'Unexpected video firmware pin for {fw_path}: {len(fw_bytes)} B {fw_sha}')
    gen_dir = profile_paths(PAGE_PROFILE)['gen_video']
    gen_dir.mkdir(parents=True, exist_ok=True)
    # Volatile boots have no ESP dependency. Reuse the checked NGPUADD2
    # unpacker so the compressed payload fits the KC's read-only segment.
    ram_addon = not persistent and fw_path.is_file()
    if ram_addon:
        name = b'EFI/UniXNU/firmware/PianoVideo/vpu30_2v.mbn\0'
        packed = zlib.compress(fw_bytes, 9)
        entry = (struct.pack('<IIQQ', len(name), 0o644, len(fw_bytes), len(packed))
                 + name + bytes(-len(name) % 8) + packed + bytes(-len(packed) % 8))
        addon = struct.pack('<8sIIQ', b'NGPUADD2', 1, 0, 24 + len(entry)) + entry
        (gen_dir / 'PianoVideoRamAddon.h').write_text(
            'static const uint8_t kRamAddon[] = {\n' +
            ''.join(','.join(map(str, addon[i:i+32])) + ',\n' for i in range(0, len(addon), 32)) +
            '};\n')
    digest_bytes = ', '.join(f'0x{expected_sha[i:i + 2]}' for i in range(0, 64, 2))
    (gen_dir / 'PianoVideoFirmwarePins.h').write_text(
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n'
        '#pragma once\n'
        '#include <Sm8750Firmware.h>\n'
        f'SM8750_FW_PIN(sm8750_fw_pianovideo_vpu30_2v_pin, "PianoVideo/vpu30_2v.mbn", {expected_size}ULL, 0U,\n'
        f'    {digest_bytes});\n'
        'static const uint8_t *const sm8750_fw_pianovideo_vpu30_2v = nullptr;\n'
        'static const uint64_t sm8750_fw_pianovideo_vpu30_2v_size = 0ULL;\n'
    )
    target = OUTPUT / 'PianoVideo'
    shutil.rmtree(target, ignore_errors=True)
    sources = [
        video / 'PianoVideo.cpp',
        video / 'vt/PianoVideoVTParavirt.cpp',
        video / 'vt/PianoVideoVTHost.cpp',
        video / 'fw/PianoFirmware.cpp',
        video / 'fw/PianoFirmwareCore.c',
        video / 'fw/PianoFirmwareZlib.c',
        ADSP / 'FatVolume.c',
        ADSP / 'QcomMdt.c',
        ADSP / 'Sm8750Scm.c',
        GLUE,
    ]
    includes = [
        gen_dir,
        video, ADSP,
        video / 'fw',
        video / 'vt',
        DRIVERS / 'soc/display/common',
        DRIVERS / 'common/include',
        INCLUDE,
        OUTPUT / 'include-shim',
    ]
    _compile_objects(
        'PianoVideo',
        sources,
        target,
        includes=includes,
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'] + (['MUYU_VIDEO_RAM_ADDON=1'] if ram_addon else []),
    )
    vt_obj = target / 'PianoVideoVTParavirt.o'
    vt_late = target / 'PianoVideoVTParavirt.late.o'
    run(
        '/usr/lib/llvm-21/bin/llvm-objcopy',
        '--remove-section=__DATA,__mod_init_func',
        '--globalize-symbol=__GLOBAL__sub_I_PianoVideoVTParavirt.cpp',
        vt_obj,
        vt_late,
    )
    objects_json = target / 'objects.json'
    objects = [str(vt_late) if item == str(vt_obj) else item for item in json.loads(objects_json.read_text())]
    objects_json.write_text(json.dumps(objects, indent=1) + '\n')
    spec = json.loads((DRIVERS / 'soc/video/PianoVideo.json').read_text())
    spec['objects'] = str(objects_json)
    (OUTPUT / 'PianoVideo.json').write_text(json.dumps(spec, indent=2) + '\n')


def wifi_drivers(selected=None):
    wifi_root = DRIVERS / 'soc/wifi'
    wifi = wifi_root / 'PianoWifi'
    gen_dir = profile_paths(PAGE_PROFILE)['gen_wifi']
    gen_dir.mkdir(parents=True, exist_ok=True)
    run(sys.executable, wifi_root / 'board-header.py', PROJECT / 'boards/muyu/board.toml',
        gen_dir / 'MuyuWifiBoard.h')
    includes = [gen_dir, wifi, ADSP, wifi_root / 'include', INCLUDE]
    if selected is None or 'PianoWifi' in selected:
        compile_driver(
            'PianoWifi',
            [wifi / 'PianoWifi.cpp', wifi / 'WifiFirmware.c', ADSP / 'FatVolume.c',
             wifi / 'WifiQrtr.c', wifi / 'WifiProfileFile.c'],
            includes,
            descriptor=wifi_root / 'PianoWifi.json',
        )
    if selected is None or 'PianoWifiEthernet' in selected:
        compile_driver(
            'PianoWifiEthernet',
            [wifi / 'PianoWifiEthernet.cpp'],
            includes,
            descriptor=wifi_root / 'PianoWifiEthernet.json',
        )
    if selected is None or 'PianoAirLink' in selected:
        awdl_abi = wifi_root / 'tooling/awdl-abi.py'
        airlink = wifi_root / 'PianoAirLink'
        airlink_gen = gen_dir / 'airlink-abi'
        base_kc = INPUTS / 'desktop_collection.bin'
        suffix = profile_paths(PAGE_PROFILE)['suffix']
        kernel_macho = WORK / f'out/k27{suffix}/kernel.macho'
        objcopy = '/usr/lib/llvm-21/bin/llvm-objcopy'
        dispatch_remap = '__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev=__ZN15OSMetaClassBase8DispatchE5IORPC'
        run(sys.executable, awdl_abi, 'check-kc', base_kc)
        run(sys.executable, awdl_abi, 'header', '--out', airlink_gen)
        airlink_includes = [airlink_gen, airlink, wifi_root / 'include', INCLUDE]
        compile_driver(
            'PianoAirLink',
            [airlink / 'PianoAirLinkController.cpp', airlink / 'PianoAirLinkInterface.cpp',
             airlink / 'PianoAirLinkInfra.cpp', airlink / 'PianoSkywalkQueues.cpp'],
            airlink_includes,
            descriptor=wifi_root / 'PianoAirLink.json',
        )
        airlink_objs = OUTPUT / 'PianoAirLink'
        for name in ('PianoAirLinkController.o', 'PianoAirLinkInterface.o',
                     'PianoAirLinkInfra.o', 'PianoSkywalkQueues.o'):
            obj = airlink_objs / name
            remapped = obj.with_suffix('.26C5035r.o')
            run(objcopy, f'--redefine-sym={dispatch_remap}', obj, remapped)
            remapped.replace(obj)
        run(sys.executable, awdl_abi, 'check-object', '--class', 'PianoAirLinkController',
            airlink_objs / 'PianoAirLinkController.o')
        run(sys.executable, awdl_abi, 'check-object', '--class', 'PianoAirLinkInterface',
            airlink_objs / 'PianoAirLinkInterface.o')
        run(sys.executable, awdl_abi, 'check-object', '--class', 'PianoAirLinkInfra',
            airlink_objs / 'PianoAirLinkInfra.o')
        run(sys.executable, awdl_abi, 'check-imports',
            '--descriptor', wifi_root / 'PianoAirLink.json',
            '--kernel', kernel_macho, base_kc,
            airlink_objs / 'PianoAirLinkController.o',
            airlink_objs / 'PianoAirLinkInterface.o',
            airlink_objs / 'PianoAirLinkInfra.o',
            airlink_objs / 'PianoSkywalkQueues.o')


def bluetooth_driver():
    bt = DRIVERS / 'soc/bluetooth'
    host = DRIVERS / 'soc/usb/host'
    board_header = profile_paths(PAGE_PROFILE)['gen_bluetooth'] / 'MuyuWifiBoard.h'
    board_header.parent.mkdir(parents=True, exist_ok=True)
    run(sys.executable, DRIVERS / 'soc/wifi/board-header.py', PROJECT / 'boards/muyu/board.toml', board_header)
    wcn_inc = DRIVERS / 'soc/wifi/include'
    includes = [board_header.parent, bt, wcn_inc, ADSP, host / 'spmi', DRIVERS / 'common/include', INCLUDE]
    sources = [bt / 'Sm8750Bluetooth.cpp', bt / 'BtFirmware.c', bt / 'QbtTty.c',
               ADSP / 'FatVolume.c']
    compile_driver('Sm8750Bluetooth', sources, includes, ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                   descriptor=bt / 'Sm8750Bluetooth.json')


def adsp_driver():
    adsp = ADSP
    compile_driver(
        'MuyuAdspCore',
        [
            adsp / 'MuyuAdspGlink.cpp',
            adsp / 'MuyuAdspFirmware.c',
            adsp / 'QcomSmem.c',
            adsp / 'QcomSmp2p.c',
            adsp / 'QcomQmp.c',
            adsp / 'QcomRpmh.c',
            adsp / 'QcomMdt.c',
            adsp / 'QcomGlink.c',
            adsp / 'Sm8750Scm.c',
            adsp / 'FatVolume.c',
            adsp / 'SensorsArena.c',
            adsp / 'SensorsPack.c',
            adsp / 'SensorsLoad.c',
            adsp / 'SensorsRpc.c',
        ],
        [adsp, INCLUDE, DRIVERS / 'common/smmu', DRIVERS / 'soc/wifi/PianoWifi'],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1',
                 f'MUYU_SENSORS_DEFAULT={1 if PAGE_PROFILE == "mixed16k" else 0}'],
        descriptor=adsp / 'MuyuAdspCore.json',
        extra_flags=['-Wno-unused-variable'],
    )


def cdsp_driver():
    cdsp = DRIVERS / 'soc/cdsp'
    compile_driver(
        'MuyuCdsp',
        [
            cdsp / 'MuyuCdsp.cpp',
            cdsp / 'MuyuCdspUserClient.cpp',
            cdsp / 'MuyuAneServices.cpp',
            cdsp / 'MuyuCdspCore.c',
            ADSP / 'FatVolume.c',
            ADSP / 'QcomMdt.c',
            ADSP / 'Sm8750Scm.c',
        ],
        [cdsp, ADSP, INCLUDE, DRIVERS / 'common/smmu'],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=cdsp / 'MuyuCdsp.json',
    )


def audio_drivers(selected=None):
    board = PROJECT / 'boards/muyu/board.toml'
    adsp = ADSP
    reach = DRIVERS / 'board/muyu/audio/reach'
    capture = DRIVERS / 'board/muyu/audio/capture'
    audio_gen = OUTPUT / 'audio-include'
    audio_gen.mkdir(exist_ok=True)
    run(sys.executable, DRIVERS / 'soc/wifi/board-header.py', board, audio_gen / 'MuyuWifiBoard.h')
    run(sys.executable, capture / 'board-header.py', board, audio_gen / 'MuyuMicBoard.h')
    acf = INPUTS / 'vendor/aw882xx_acf.bin'
    bank = audio_gen / 'MuyuAudioBank.h'
    if acf.exists():
        # tools/build hashes the staged ACF and generator (including its policy) into dver.
        run(sys.executable, PROJECT / 'tools/muyu-audio-acf.py', acf,
            '--strict-stock', '--profile', '0', '--out-dir', audio_gen)
    else:
        bank.unlink(missing_ok=True)
    backend = reach.parent / 'backend'
    if selected is None or 'MuyuAudioBackend' in selected:
        compile_driver(
            'MuyuAudioBackend',
            [
                backend / 'MuyuAudioBackend.cpp',
                reach / 'AudioSequence.c', reach / 'PianoGpr.c', reach / 'PianoAudioReach.c', reach / 'PcmDma.cpp',
                capture / 'SoundWire.cpp', capture / 'CaptureHardware.cpp',
                capture / 'HardwareJobs.cpp',
            ],
            [adsp, INCLUDE, audio_gen, reach.parent, reach, capture, reach.parent / 'output'],
            defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
            descriptor=backend / 'MuyuAudioBackend.json',
        )
    audio_out = reach.parent / 'output'
    if selected is None or 'MuyuAudioOutput' in selected:
        compile_driver(
            'MuyuAudioOutput',
            [audio_out / 'MuyuAudioOutput.cpp', audio_out / 'PianoAudioDevice.cpp'],
            [audio_out, INCLUDE],
            ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
            descriptor=audio_out / 'MuyuAudioOutput.json',
        )


def power_driver():
    power = DRIVERS / 'soc/power'
    compile_driver(
        'MuyuPower',
        [power / 'MuyuPower.cpp', power / 'protocol/BatteryBattmgr.c', power / 'MuyuPowerSource.cpp'],
        [power, power / 'protocol', ADSP, DRIVERS / 'common/hid', INCLUDE, OUTPUT / 'include-shim',
         DRIVERS / 'board/muyu/audio'],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'MUYU_POWER_GLINK=1'],
        descriptor=power / 'MuyuPower.json',
    )


def usb_host_drivers(selected=None):
    board = PROJECT / 'boards/muyu/board.toml'
    host = DRIVERS / 'soc/usb/host'
    (INCLUDE / 'ErhaiUsbHostBoard.h').unlink(missing_ok=True)
    run(sys.executable, host / 'board-header.py', board, INCLUDE / 'MuyuUsbHostBoard.h')
    dwc = host / 'PianoDwc3'
    if selected is None or 'PianoDwc3' in selected:
        compile_driver(
            'PianoDwc3', [dwc / 'PianoDwc3.cpp', dwc / 'PianoUsbNet.cpp'],
            [dwc, host / 'PianoUsbHost', host / 'spmi', ADSP, INCLUDE],
            defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
            descriptor=dwc / 'PianoDwc3.json',
        )
    if selected is None or 'PianoUsbHost' in selected:
        compile_driver(
            'PianoUsbHost', [host / 'PianoUsbHost/PianoUsbHost.cpp'],
            [host / 'PianoUsbHost', host / 'PianoDwc3', host / 'spmi', ADSP, INCLUDE],
            defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
            descriptor=host / 'PianoUsbHost.json',
            extra_flags=['-Wno-unused-variable'],
        )
    if selected is None or 'PianoXhciHost' in selected:
        abi = host / 'tooling/k27/xhci-abi.py'
        base = INPUTS / 'desktop_collection.bin'
        out = OUTPUT / 'PianoXhciHost'
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir(exist_ok=True)
        obj = out / 'PianoXhciHost.o'
        thunks = out / 'xhci-thunks.o'
        run(sys.executable, abi, 'check-kc', base)
        run(sys.executable, abi, 'header', '--out', out)
        _compile_objects('PianoXhciHost', [host / 'PianoXhciHost/PianoXhciHost.cpp'], out, includes=[out, INCLUDE])
        run(sys.executable, abi, 'thunks', obj, '--out', out)
        run('/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang', '-target', 'arm64e-apple-ios', '-c',
            out / 'xhci-thunks.S', '-o', thunks)
        run(sys.executable, abi, 'check-object', obj, '--thunks', thunks)
        run(sys.executable, abi, 'check-imports', base, '--objects', obj, thunks, '--descriptor', host / 'PianoXhciHost.json')
        (out / 'objects.json').write_text(json.dumps([str(obj), str(thunks)]))
        spec = json.loads((host / 'PianoXhciHost.json').read_text())
        spec['objects'] = str(out / 'objects.json')
        (OUTPUT / 'PianoXhciHost.json').write_text(json.dumps(spec, indent=2))
    if selected is None or 'PianoUsbHostStackA2' in selected:
        shutil.copyfile(host / 'tooling/k27/kext/PianoUsbHostStackA2.json', OUTPUT / 'PianoUsbHostStackA2.json')


def ramblock_driver():
    compile_driver('NativeRamBlock', [DRIVERS / 'common/ramblock/NativeRamBlock.cpp'],
                   [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'])


def thermal_driver():
    thermal = DRIVERS / 'soc/thermal'
    compile_driver('MuyuThermal', [thermal / 'MuyuThermal.cpp'],
                   [thermal, DRIVERS / 'common/hid', INCLUDE, OUTPUT / 'include-shim'],
                   ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=thermal / 'MuyuThermal.json')


def boot_mailbox_driver():
    mailbox = DRIVERS / 'common/boot-mailbox'
    compile_driver(
        'ErhaiBootMailbox',
        [mailbox / 'ErhaiBootMailbox.cpp'],
        [mailbox, INCLUDE],
        defines=['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
        descriptor=mailbox / 'ErhaiBootMailbox.json',
    )


MVP_KEXTS = (
    'ARMPlatformStandIn', 'NativeUfs', 'NativeRamBlock', 'PianoDpu',
    'NativeGopDisplay', 'PianoNullEthernet', 'SoftwareAES', 'MuyuTouch',
    'PianoInput', 'MuyuBacklight', 'MuyuKeyboard', 'MuyuSensors',
    'Sm8750Policy', 'MuyuDevProxy', 'ErhaiBootMailbox', 'MuyuThermal', 'MuyuGpu',
    'PianoVideo', 'MuyuAdspCore', 'MuyuCdsp', 'MuyuPower', 'PianoDwc3', 'PianoUsbHost',
    'MuyuAudioBackend', 'MuyuAudioOutput', 'PianoUsbHostStackA2', 'PianoXhciHost',
    'PianoWifi', 'PianoWifiEthernet', 'PianoAirLink', 'Sm8750Bluetooth',
)


def parse_kext_filter(values):
    if not values:
        return None
    selected = []
    known = set(MVP_KEXTS)
    for item in values:
        for part in item.split(','):
            name = part.strip()
            if not name:
                continue
            if name not in known:
                raise SystemExit(f'Unknown kext {name!r}; known: {", ".join(MVP_KEXTS)}')
            if name not in selected:
                selected.append(name)
    return selected or None


def mvp_group(persistent=False, kexts=None, keyboard_bridge=False):
    selected = None if not kexts else set(kexts)
    builders = (
        ('ARMPlatformStandIn', platform_standin),
        ('NativeUfs', lambda: storage_driver(persistent=persistent)),
        ('NativeRamBlock', ramblock_driver),
        ('PianoDpu', dpu_driver),
        ('NativeGopDisplay', display_gop),
        ('PianoNullEthernet', null_ethernet),
        ('SoftwareAES', software_aes),
        ('MuyuTouch', touch_driver),
        ('PianoInput', input_driver),
        ('MuyuBacklight', backlight_driver),
        ('MuyuKeyboard', (lambda: keyboard_driver(True)) if keyboard_bridge else keyboard_driver),
        ('MuyuSensors', sensors_driver),
        ('Sm8750Policy', policy_driver),
        ('MuyuDevProxy', devproxy_driver),
        ('MuyuThermal', thermal_driver),
        ('MuyuGpu', gpu_driver),
        ('PianoVideo', lambda: video_driver(persistent)),
        ('MuyuAdspCore', adsp_driver),
        ('MuyuCdsp', cdsp_driver),
    )
    for name, fn in builders:
        if selected is None or name in selected:
            fn()
    if selected is None or 'ErhaiBootMailbox' in selected:
        boot_mailbox_driver()
    if selected is None or 'MuyuAudioBackend' in selected or 'MuyuAudioOutput' in selected:
        audio_drivers(selected)
    if selected is None or 'MuyuPower' in selected:
        power_driver()
    if selected is None or any(k in selected for k in ('PianoDwc3', 'PianoUsbHost', 'PianoXhciHost', 'PianoUsbHostStackA2')):
        usb_host_drivers(selected)
    if selected is None or 'PianoWifi' in selected or 'PianoWifiEthernet' in selected or 'PianoAirLink' in selected:
        wifi_drivers(selected)
    if selected is None or 'Sm8750Bluetooth' in selected:
        bluetooth_driver()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--prepare-only', action='store_true')
    mode.add_argument('--t1', action='store_true')
    mode.add_argument('--mvp-ro', action='store_true')
    mode.add_argument('--peripheral-probes', action='store_true', help='Compile observation-only DP and camera modules')
    mode.add_argument('--mvp-rw', action='store_true')
    parser.add_argument('--page-profile', choices=PAGE_PROFILES, default='mixed16k')
    parser.add_argument('--keyboard-bridge', action='store_true', help='include the pinned O81 bridge mount')
    parser.add_argument('--kext', action='append', default=[],
                        help='Only compile named MVP kext(s) (repeatable or comma-separated)')
    args = parser.parse_args(argv)
    if args.kext and not (args.mvp_ro or args.mvp_rw):
        parser.error('--kext requires --mvp-ro or --mvp-rw')
    selected_kexts = parse_kext_filter(args.kext) if args.kext else None
    if args.keyboard_bridge and (not (args.mvp_ro or args.mvp_rw) or
                                 (selected_kexts and 'MuyuKeyboard' not in selected_kexts)):
        parser.error('--keyboard-bridge requires a MuyuKeyboard build')
    configure_profile(args.page_profile)
    if args.prepare_only:
        sdk_headers()
        display_abi()
    elif args.peripheral_probes:
        sdk_headers()
        peripheral_probes()
    elif args.t1:
        policy_driver()
    elif args.mvp_ro or args.mvp_rw:
        sdk_headers()
        mvp_group(persistent=args.mvp_rw, kexts=selected_kexts, keyboard_bridge=args.keyboard_bridge)


if __name__ == '__main__':
    main()
