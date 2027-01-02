# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Project version and attribution shared by the boot and image builders."""
import os
from pathlib import Path
import subprocess
import tomllib

ROOT = Path(__file__).resolve().parents[1]
NAME = 'xiaomipad7pro-macos'
DARWINBOOT = '8544957e04bdc43e2aac9243764ac16979f15c42'


def version():
    return (ROOT / 'VERSION').read_text().strip()


def revision():
    if os.environ.get('PROJECT_REVISION'):
        return os.environ['PROJECT_REVISION']
    try:
        return subprocess.check_output(
            ['git', '-C', ROOT, 'rev-parse', '--short=12', 'HEAD'],
            text=True, stderr=subprocess.DEVNULL).strip()
    except (subprocess.CalledProcessError, FileNotFoundError):
        return 'dev'


def firmware():
    uefi = tomllib.loads((ROOT / 'pins/firmware.lock.toml').read_text())
    loader = f"DarwinBoot {DARWINBOOT[:12]} / UEFI {uefi['tree'][0]['commit'][:12]}"
    values = {'system-firmware-version': f'{NAME} {version()} ({revision()})',
              'firmware-version': loader}
    if any(len(v.encode()) >= 128 for v in values.values()):
        raise ValueError('Firmware identity exceeds the XNU 128-byte buffer')
    return values


def bundle(info, descriptor):
    authors = descriptor['copyright']
    if not isinstance(authors, str):
        raise ValueError('Bundle copyright must be a string')
    info['CFBundleVersion'] = info['CFBundleShortVersionString'] = version()
    prefix = f'{authors}; ' if authors else ''
    info['NSHumanReadableCopyright'] = prefix + 'xiaomipad7pro-macos'
    return info


def kext_entries(entries, descriptors):
    for entry in entries:
        identifier = entry.get('CFBundleIdentifier')
        if identifier in descriptors:
            bundle(entry, descriptors[identifier])
            if 'OSBundleCompatibleVersion' in entry:
                entry['OSBundleCompatibleVersion'] = version()
        for dependency in entry.get('OSBundleLibraries', {}):
            if dependency in descriptors:
                entry['OSBundleLibraries'][dependency] = version()
