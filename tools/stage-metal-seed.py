#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage NativeAdrenoMetalV2.bundle (and optional helper binaries) into scratch-data.img + trustcache without sudo."""
import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'image'))
import packed_ramdisk  # noqa: E402

LC_CODE_SIGNATURE = 0x1d
GPU_BUNDLES = 'Library/GPUBundles'


def cdhash(path: Path):
    data = path.read_bytes()
    if data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    count, = struct.unpack_from('<I', data, 16)
    at = 32
    for _ in range(count):
        command, size = struct.unpack_from('<II', data, at)
        if command == LC_CODE_SIGNATURE:
            offset, length = struct.unpack_from('<II', data, at + 8)
            blob = data[offset:offset + length]
            magic, _, blobs = struct.unpack_from('>III', blob, 0)
            if magic != 0xfade0cc0:
                raise SystemExit(f'{path}: no embedded signature')
            for index in range(blobs):
                _, start = struct.unpack_from('>II', blob, 12 + 8 * index)
                cd_magic, cd_length = struct.unpack_from('>II', blob, start)
                if cd_magic == 0xfade0c02 and blob[start + 37] == 2:
                    return hashlib.sha256(blob[start:start + cd_length]).digest()[:20]
            raise SystemExit(f'{path}: no SHA-256 CodeDirectory')
        at += size
    raise SystemExit(f'{path}: not signed')


def trust_bundle(hashes, original: bytes) -> bytes:
    count, = struct.unpack_from('<I', original)
    starts = struct.unpack_from(f'<{count}I', original, 4)
    originals = [original[start:end] for start, end in zip(starts, list(starts[1:]) + [len(original)])]
    hashes = sorted(set(hashes))
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'xiaomipad7pro-macos-metal:' + ''.join(h.hex() for h in hashes))
    own = struct.pack('<I16sI', 2, identifier.bytes, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules = [own, *originals]
    offsets, cursor = [], 4 + 4 * len(modules)
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def cleanup(*cmd):
    pending = sys.exc_info()[1]
    try:
        run(*cmd, stdout=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError) as error:
        if pending is None:
            raise
        pending.add_note(f'Cleanup failed: {error}')


def run(*cmd, **kw):
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def data_volume(container_disk: str) -> str:
    listing = plistlib.loads(run('diskutil', 'apfs', 'list', '-plist', capture_output=True).stdout)
    for container in listing.get('Containers', []):
        stores = [s.get('DeviceIdentifier', '') for s in container.get('PhysicalStores', [])]
        if (any(s == container_disk or s.startswith(container_disk + 's') for s in stores)
                or container.get('ContainerReference') == container_disk):
            volumes = container.get('Volumes', [])
            for volume in volumes:
                if volume.get('Name') == 'Data':
                    return volume['DeviceIdentifier']
            if volumes:
                return volumes[0]['DeviceIdentifier']
    raise SystemExit(f'no APFS container on {container_disk}')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--seed', type=Path, required=True)
    p.add_argument('--trust', type=Path, required=True)
    p.add_argument('--bundle', type=Path, action='append', required=True,
                   help='Bundle to copy into Library/GPUBundles (repeatable)')
    p.add_argument('--out-seed', type=Path, required=True)
    p.add_argument('--out-trust', type=Path, required=True)
    p.add_argument('--extra-bin', metavar='SRC:DEST', action='append', default=[])
    p.add_argument('--publish-marker', metavar='NAME', action='append', default=[],
                   help='Empty marker filename to create inside Library/GPUBundles (repeatable)')
    p.add_argument('--remove-bundle', metavar='NAME', action='append', default=[],
                   help='Bundle directory to remove from Library/GPUBundles before staging (repeatable)')
    args = p.parse_args()

    for name in args.remove_bundle:
        if '/' in name or not name:
            raise SystemExit(f'Invalid --remove-bundle {name!r}')

    bundles = [b.resolve() for b in args.bundle]
    hashes = []
    for bundle in bundles:
        if not (bundle / 'Contents/Info.plist').is_file():
            raise SystemExit(f'{bundle}: missing Contents/Info.plist')
        hashes.extend(h for f in sorted(bundle.rglob('*')) if f.is_file() and (h := cdhash(f)))
    extras = []
    for spec in args.extra_bin:
        src_s, _, dst_s = spec.partition(':')
        src = Path(src_s).resolve()
        dst = dst_s.lstrip('/')
        if not src.is_file() or not dst:
            raise SystemExit(f'Invalid --extra-bin {spec}')
        h = cdhash(src)
        if h:
            hashes.append(h)
        extras.append((src, dst))

    args.out_trust.parent.mkdir(parents=True, exist_ok=True)
    args.out_trust.write_bytes(trust_bundle(hashes, args.trust.read_bytes()))
    print(f'{args.out_trust}: +{len(set(hashes))} CDHash(es): ' + ' '.join(h.hex() for h in sorted(set(hashes))))

    logical, extents = packed_ramdisk.regions(args.seed.read_bytes())
    args.out_seed.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='muyu-seed-', dir=str(args.out_seed.parent)) as scratch:
        raw = Path(scratch) / 'seed.raw'
        with raw.open('wb') as handle:
            handle.truncate(logical)
            for offset, data in extents:
                handle.seek(offset)
                handle.write(data)
        attached = plistlib.loads(run(
            'hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage',
            '-nomount', '-nobrowse', '-plist', raw, capture_output=True
        ).stdout)
        disks = [e['dev-entry'] for e in attached['system-entities']]
        whole = min(disks, key=len).removeprefix('/dev/')
        mount = Path(scratch) / 'mnt'
        mount.mkdir()
        try:
            volume = data_volume(whole)
            run('diskutil', 'mount', '-mountPoint', mount, volume, stdout=subprocess.DEVNULL)
            try:
                target = mount / GPU_BUNDLES
                target.mkdir(parents=True, exist_ok=True)
                st_lib = (mount / 'Library').stat()
                for name in args.remove_bundle:
                    shutil.rmtree(target / name, ignore_errors=True)
                    print(f'removed bundle {name}')
                for bundle in bundles:
                    dest_bundle = target / bundle.name
                    shutil.rmtree(dest_bundle, ignore_errors=True)
                    dest_bundle.mkdir(parents=True, exist_ok=True)
                    for src in sorted(bundle.rglob('*')):
                        rel = src.relative_to(bundle)
                        dst = dest_bundle / rel
                        if src.is_symlink():
                            os.symlink(os.readlink(src), dst)
                        elif src.is_dir():
                            dst.mkdir(parents=True, exist_ok=True)
                            os.chmod(dst, 0o755)
                        else:
                            dst.parent.mkdir(parents=True, exist_ok=True)
                            shutil.copyfile(src, dst)
                            os.chmod(dst, 0o755 if os.access(src, os.X_OK) else 0o644)
                    subprocess.run(['xattr', '-cr', str(dest_bundle)], check=False)
                    info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
                    exe_name = info['CFBundleExecutable']
                    st_b = (dest_bundle / 'Contents/MacOS' / exe_name).stat()
                    print(f'staged {bundle.name} ({exe_name}) uid={st_b.st_uid} gid={st_b.st_gid} mode={oct(st_b.st_mode)} (Library uid={st_lib.st_uid})')
                for marker_name in args.publish_marker:
                    if '/' in marker_name or not marker_name:
                        raise SystemExit(f'Invalid --publish-marker {marker_name!r}')
                    marker = target / marker_name
                    marker.write_bytes(b'')
                    os.chmod(marker, 0o644)
                    print(f'staged publish marker {marker.relative_to(mount)}')
                for src, dst in extras:
                    dest_file = mount / dst
                    dest_file.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(src, dest_file)
                    os.chmod(dest_file, 0o755 if os.access(src, os.X_OK) else 0o644)
                    subprocess.run(['xattr', '-c', str(dest_file)], check=False)
            finally:
                cleanup('diskutil', 'unmount', mount)
        finally:
            cleanup('hdiutil', 'detach', '/dev/' + whole)
        args.out_seed.unlink(missing_ok=True)
        meta = packed_ramdisk.pack(raw, args.out_seed)
    print(f'{args.out_seed}: {meta["encoded_bytes"]} bytes packed (logical {meta["bytes"]}), id {meta["sha256"][:16]}')


if __name__ == '__main__':
    main()
