# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The macOS this version carries (pins/), and how a system is told from another one."""
import hashlib
import json
from pathlib import Path
import tomllib

PINS = Path(__file__).resolve().parents[1] / 'pins'
_NON_SYSTEM_PREFIXES = ('/image/Data/', '/image/Project/')


def system_code(records):
    """The identity of a macOS system: SHA-256 of the Mach-O records (path, architecture, code directory hash) of its
    system volumes (OS/SystemOS or System/Preboot), from the inventory of a root/system disk. They are Apple's, so every
    build of one macOS has the same. Data and Project volume records are excluded: recipes add files there."""
    system = sorted((r for r in records if not r['path'].startswith(_NON_SYSTEM_PREFIXES)),
                    key=lambda r: (r['path'], r['cpu'], r['subtype']))
    return hashlib.sha256(json.dumps(system, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def release(pins_dir=PINS):
    """The pinned macOS: its build, human-readable version with build, and optional root_code_sha256 identity."""
    pins_path = Path(pins_dir)
    pin = tomllib.loads((pins_path / 'kernel-build.lock.toml').read_text())
    build = pin['desktop_collection']['build']
    product = tomllib.loads((pins_path / 'apple.lock.toml').read_text())['source'][build]['product']
    root_code = pin.get('macos_system', {}).get('root_code_sha256')
    return dict(
        build=build,
        macos=f'{product.removeprefix("macOS ")} ({build})',
        root_code_sha256=root_code,
    )


def check_release(records, pins_dir=PINS, *, expected=None, require_pin=False):
    """Verify a system disk inventory against the pinned macOS root_code_sha256 (or EXPECTED when supplied).

    When [macos_system].root_code_sha256 is not yet populated in pins/kernel-build.lock.toml (for example on 26C5035r
    before a root_code_sha256 pin is recorded) and EXPECTED is None, returns the computed digest unless REQUIRE_PIN=True.
    """
    pinned = release(pins_dir)
    code = system_code(records)
    target = expected if expected is not None else pinned['root_code_sha256']
    if target is None:
        if require_pin:
            raise ValueError(
                f'macOS {pinned["macos"]} has no [macos_system].root_code_sha256 pin in '
                f'{Path(pins_dir) / "kernel-build.lock.toml"} (computed {code})'
            )
        return code
    if code != target:
        raise ValueError(
            f'the system disk of macOS {pinned["macos"]} has root_code_sha256 {code}, but [macos_system] in '
            f'pins/kernel-build.lock.toml says {target}: with a new macOS, change them together'
        )
    return code


def version_record(version, records, disk_bytes, project_image=None, pins_dir=PINS):
    """EFI/DARWIN/VERSION record of a system disk of DISK_BYTES whose inventory is RECORDS, and optional project image."""
    record = dict(
        version=version,
        macos=release(pins_dir)['macos'],
        disk_bytes=disk_bytes,
        root_code_sha256=system_code(records),
    )
    if project_image is not None:
        record['project_sha256'] = hashlib.sha256(project_image).hexdigest()
    return record
