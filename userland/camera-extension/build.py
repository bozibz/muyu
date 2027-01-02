#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-compile, bundle-sign and stage the CoreMediaIO camera extension daemon for muyu."""
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from project_identity import bundle as stamp_bundle

BUNDLE_ID = 'org.muyu.camera.extension'
BUNDLE_NAME = 'MuyuCameraExtension.systemextension'
EXEC_NAME = 'MuyuCameraExtension'


def build(work):
    source = Path(__file__).resolve().parent
    driver = source.parents[1] / 'drivers/soc/camera'
    work.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))

    obj = work / 'MuyuCameraExtension.o'
    flags = ['-target', 'arm64e-apple-macos14.0', '-isysroot', sdk, '-O3',
             '-Wall', '-Wextra', '-Werror', '-fobjc-arc', '-fblocks',
             '-I', str(source), '-I', str(driver)]
    subprocess.run([cc, *flags, '-c', str(source / 'MuyuCameraExtension.m'), '-o', str(obj)], check=True)

    root = work / 'install'
    ext_bundle = root / 'usr/local/libexec' / BUNDLE_NAME
    if ext_bundle.exists():
        shutil.rmtree(ext_bundle)
    macos_dir = ext_bundle / 'Contents/MacOS'
    macos_dir.mkdir(parents=True, exist_ok=True)
    binary = macos_dir / EXEC_NAME

    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-o', str(binary), str(obj),
                    '-framework', 'CoreMediaIO', '-framework', 'CoreMedia',
                    '-framework', 'CoreVideo',
                    '-framework', 'Foundation', '-framework', 'CoreFoundation',
                    '-framework', 'IOKit', '-lobjc', '-lSystem'], check=True)
    binary.chmod(0o755)

    info = {
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleDisplayName': 'Muyu Camera',
        'CFBundleExecutable': EXEC_NAME,
        'CFBundleIdentifier': BUNDLE_ID,
        'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': EXEC_NAME,
        'CFBundlePackageType': 'SYSX',
        'CFBundleSupportedPlatforms': ['MacOSX'],
        'LSMinimumSystemVersion': '14.0',
        'NSSystemExtensionUsageDescription': 'Provides the built-in front and back cameras on Xiaomi Pad 7 Pro.',
        'CMIOExtension': {
            'CMIOExtensionMachServiceName': BUNDLE_ID,
        },
    }
    stamp_bundle(info, {'copyright': ''})
    (ext_bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))

    entitlements = work / 'camera-extension-entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({
        'org.muyu.camera.client': True,
        'com.apple.private.cmio.extension.configuration': True,
        'com.apple.private.tcc.manager.check-by-audit-token': ['kTCCServiceCamera'],
        'com.apple.systemstatus.publisher.domains': ['media'],
    }))

    pagesize = str(int(os.environ.get('MUYU_PAGE_SIZE', '16384')))
    if Path(signer).name == 'codesign':
        subprocess.run([signer, '--force', '--sign', '-', '--pagesize', pagesize,
                        '--entitlements', str(entitlements), str(ext_bundle)], check=True)
    else:
        subprocess.run([signer, 'sign', '--config-file', '/dev/null',
                        '--entitlements-xml-file', str(entitlements),
                        str(ext_bundle)], check=True)
    binary.chmod(0o755)

    launch = root / 'Library/LaunchDaemons/org.muyu.camera.extension.plist'
    launch.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source / launch.name, launch)
    launch.chmod(0o644)


if __name__ == '__main__':
    build(Path(sys.argv[1]).resolve())
