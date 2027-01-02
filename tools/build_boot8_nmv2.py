#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Rebuild a boot_8-based RAM boot image with the NativeAdrenoMetalV2 bundle from GitHub Releases.

Why boot_8 as the base:
  boot_8.img (KC ef59d3c9, ADT 391a6b45, cmdline 895 B, seed 5ed364b0, DTB 6c30d3dd)
  is the proven 8 GB stack that reaches the macOS desktop. Earlier 16K KC / linux-apfs-rw
  seed variants all fail (backlight only or reset), so we keep every boot_8 component
  byte-identical and only replace:
    1. the Data seed's /Library/GPUBundles/NativeAdrenoMetalV2.bundle with the signed
       bundle published in the GitHub release (skip_setup / .AppleSetupDone and all
       other seed files stay untouched), and
    2. the trustcache with the new bundle's CDHash merged into boot_8's trustcache
       (all Apple-signed modules and boot_8's own CDHashes are preserved).

APFS writes are performed by macOS hdiutil + diskutil mount (native apfs.kext), never
by linux-apfs-rw: the latter passes apfsck but is not mountable by macOS apfs.kext.

Usage (macOS host, sudo):
  sudo python3 tools/build_boot8_nmv2.py \
      --base inputs/boot_8.img \
      --bundle inputs/bundle/NativeAdrenoMetalV2.bundle \
      --out out/boot8-nmv2-github-driver.img \
      --work work

Offline self-test (any OS, no APFS writes):
  python3 tools/build_boot8_nmv2.py --self-test --base boot_8.img --bundle NativeAdrenoMetalV2.bundle
"""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid

HERE = Path(__file__).resolve().parent
if (HERE.parent / 'image/packed_ramdisk.py').is_file():
    SRC8G = HERE.parent                    # UniXNU-muyu repo root layout
elif (HERE.parent.parent / 'src8g/image/packed_ramdisk.py').is_file():
    SRC8G = HERE.parent.parent / 'src8g'   # local nmv2-macos-native/tools layout
else:
    SRC8G = HERE.parent
sys.path.insert(0, str(SRC8G / 'image'))
sys.path.insert(0, str(SRC8G / 'tools'))
import packed_ramdisk  # noqa: E402
import muyu_memory_dynamic  # noqa: E402

def load_memory_layout(path: Path) -> dict:
    """Load the 8GB FDT-derived memory map without inheriting our CLI argv."""
    saved = sys.argv
    sys.argv = [str(SRC8G / 'tools/muyu-memory.py')]
    try:
        return runpy.run_path(str(SRC8G / 'tools/muyu-memory.py'))['load'](path, sku_top_reserve='auto')
    finally:
        sys.argv = saved

PAGE = 4096
HDR = 1040
LC_CODE_SIGNATURE = 0x1D
GPU_BUNDLES = 'Library/GPUBundles'
BUNDLE_NAME = 'NativeAdrenoMetalV2.bundle'
DEFAULT_INSTALL_REL = f'{GPU_BUNDLES}/{BUNDLE_NAME}'


def run(*cmd, **kw):
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def cleanup(*cmd):
    pending = sys.exc_info()[1]
    try:
        run(*cmd, stdout=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError) as error:
        if pending is None:
            raise
        pending.add_note(f'Cleanup failed: {error}')


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def cdhash(path: Path) -> bytes | None:
    """SHA-256 CodeDirectory hash of a signed Mach-O (matches stage-metal-seed.py)."""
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


def bundle_hashes(bundle_dir: Path) -> list[bytes]:
    if not (bundle_dir / 'Contents/Info.plist').is_file():
        raise SystemExit(f'{bundle_dir}: missing Contents/Info.plist')
    return [h for f in sorted(bundle_dir.rglob('*')) if f.is_file() and (h := cdhash(f))]


def trust_bundle(hashes: list[bytes], original: bytes) -> bytes:
    """Merge CDHashes into boot_8's existing trustcache, preserving all original modules."""
    count, = struct.unpack_from('<I', original)
    starts = struct.unpack_from(f'<{count}I', original, 4)
    originals = [original[s:e] for s, e in zip(starts, list(starts[1:]) + [len(original)])]
    hashes = sorted(set(hashes))
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'xiaomipad7pro-macos-metal:' + ''.join(h.hex() for h in hashes))
    own = struct.pack('<I16sI', 2, identifier.bytes, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules = [own, *originals]
    offsets, cursor = [], 4 + 4 * len(modules)
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def parse_bundle(d: bytes):
    """Locate the DarwinBoot bundle header and return its six components."""
    ks = struct.unpack_from('<I', d, 8)[0]
    pos = 0
    while True:
        i = d.find(b'\xcf\xfa\xed\xfe', pos, 4_000_000)
        if i < 0:
            raise SystemExit('Darwin bundle not found')
        if i >= HDR and struct.unpack_from('<I', d, i + 12)[0] == 12:
            lens = struct.unpack_from('<4I', d, i - HDR)
            if all(lens) and (i - PAGE - HDR) + HDR + sum(lens) == ks:
                b = i - HDR
                break
        pos = i + 4
    cmd = d[b + 16:b + HDR].rstrip(b'\0').decode('ascii')
    o = b + HDR
    kc, tree, seed, trust = (d[o:o + lens[0]], d[o + lens[0]:o + lens[0] + lens[1]],
                             d[o + lens[0] + lens[1]:o + sum(lens[:3])],
                             d[o + sum(lens[:3]):o + sum(lens)])
    return b, lens, cmd, kc, tree, seed, trust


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


def apply_bundle_macos(raw: Path, bundle_dir: Path, install_rel: str):
    """Replace one bundle inside the 2 GiB APFS Data seed using macOS native apfs.kext."""
    if sys.platform != 'darwin':
        raise SystemExit('APFS overlay requires macOS (hdiutil + diskutil mount)')
    attached = plistlib.loads(run(
        'hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage',
        '-nomount', '-nobrowse', '-plist', raw, capture_output=True
    ).stdout)
    disks = [e['dev-entry'] for e in attached['system-entities']]
    whole = min(disks, key=len).removeprefix('/dev/')
    with tempfile.TemporaryDirectory(prefix='muyu-boot8-seed-') as td:
        mount = Path(td) / 'mnt'
        mount.mkdir()
        try:
            volume = data_volume(whole)
            run('diskutil', 'mount', '-mountPoint', mount, volume, stdout=subprocess.DEVNULL)
            try:
                dest = mount / install_rel
                if dest.is_symlink():
                    raise SystemExit(f'refusing symlink target {dest}')
                shutil.rmtree(dest, ignore_errors=True)
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.mkdir(parents=True, exist_ok=True)
                for src in sorted(bundle_dir.rglob('*')):
                    rel = src.relative_to(bundle_dir)
                    dst = dest / rel
                    if src.is_symlink():
                        os.symlink(os.readlink(src), dst)
                    elif src.is_dir():
                        dst.mkdir(parents=True, exist_ok=True)
                        os.chmod(dst, 0o755)
                    else:
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(src, dst)
                        os.chmod(dst, 0o755 if os.access(src, os.X_OK) else 0o644)
                subprocess.run(['xattr', '-cr', str(dest)], check=False)
                run('sync')
                print(f'APFS overlay: {install_rel} <- {bundle_dir.name}', flush=True)
            finally:
                cleanup('diskutil', 'unmount', mount)
        finally:
            cleanup('hdiutil', 'detach', '/dev/' + whole)


def assemble(base: bytes, b: int, lens: tuple[int, int, int, int],
             new_seed: bytes, new_trust: bytes, data_persist: int = 2) -> bytes:
    """Reassemble boot.img preserving shim/FD/KC/ADT/DTB/tail byte-for-byte."""
    new_lens = (lens[0], lens[1], len(new_seed), len(new_trust))
    bundle_end = b + HDR + sum(lens)
    tail_start = ((bundle_end + PAGE - 1) // PAGE) * PAGE
    new_bundle_end = b + HDR + sum(new_lens)
    new_tail_start = ((new_bundle_end + PAGE - 1) // PAGE) * PAGE
    if new_tail_start < tail_start:
        raise SystemExit('new bundle unexpectedly shorter than base; refusing to shift DTB backwards')
    new_ks = (b - PAGE) + HDR + sum(new_lens)
    tail = base[tail_start:]
    out = bytearray(base[:b + HDR])
    struct.pack_into('<4I', out, b, *new_lens)
    cmd = bytes(out[b + 16:b + HDR]).rstrip(b'\0').decode('ascii')
    old_tok, new_tok = f'data-persist={2 - data_persist}', f'data-persist={data_persist}'
    if data_persist == 2:
        assert 'data-persist=0' in cmd, 'expected data-persist=0 in boot_8 cmdline'
        assert len(old_tok) == len(new_tok), 'cmdline byte budget would change'
        cmd = cmd.replace(old_tok, new_tok)
        out[b + 16:b + HDR] = cmd.encode('ascii').ljust(HDR - 16, b'\0')
    out.extend(base[b + HDR:b + HDR + sum(lens[:2])])
    out.extend(new_seed)
    out.extend(new_trust)
    out.extend(b'\0' * (new_tail_start - new_bundle_end))
    out.extend(tail)
    struct.pack_into('<I', out, 8, new_ks)
    return bytes(out)


def verify_output(output: bytes, base: bytes, hashes: list[bytes], install_rel: str,
                  memory_map: Path | None = None, data_persist: int = 2):
    b0, lens0, cmd0, kc0, tree0, seed0, trust0 = parse_bundle(base)
    b1, lens1, cmd1, kc1, tree1, seed1, trust1 = parse_bundle(output)
    assert kc1 == kc0 and tree1 == tree0, 'KC/ADT changed'
    assert f'data-persist={data_persist}' in cmd1 and len(cmd1) == len(cmd0), 'cmdline persistence patch failed'
    assert cmd1.replace(f'data-persist={data_persist}', 'data-persist=0') == cmd0, 'unexpected cmdline change'
    tail0 = ((b0 + HDR + sum(lens0) + PAGE - 1) // PAGE) * PAGE
    tail1 = ((b1 + HDR + sum(lens1) + PAGE - 1) // PAGE) * PAGE
    assert output[tail1:] == base[tail0:], 'DTB/tail changed'
    assert output[:8] == base[:8] and output[b0:b0 + 12] == base[b0:b0 + 12], 'header/shim changed'
    assert all(h in trust1 for h in hashes), 'new CDHash missing in trustcache'
    logical, extents = packed_ramdisk.regions(seed1)
    raw = bytearray(logical)
    for off, chunk in extents:
        raw[off:off + len(chunk)] = chunk
    for needle in (b'.AppleSetupDone', b'SkipSetupItems', b'NativeAdrenoMetalV2.publish',
                   b'autoLoginUser', b'kcpassword'):
        assert raw.count(needle) > 0, f'seed lost {needle.decode()}'
    mem = None
    if memory_map is not None:
        layout = load_memory_layout(memory_map)
        mem = muyu_memory_dynamic.verify_boot_bundle_memory(output, layout)
        assert mem['dram_size'] == '0x200000000' and mem['bank_count'] == 2, \
            f'not an 8 GB FDT layout: {mem}'
    print(f'VERIFY OK: len={len(output)} sha256={sha256(output)}', flush=True)
    print(f'  lens={lens1} cmdlen={len(cmd1)} seed={sha256(seed1)[:16]} trust={sha256(trust1)[:16]}', flush=True)
    print(f'  tail identical ({len(output) - tail1} B), trust contains {[h.hex()[:8] for h in hashes]}', flush=True)
    if mem is not None:
        print(f'  8G FDT memory: {mem}', flush=True)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--base', type=Path, required=True, help='boot_8.img base boot image')
    p.add_argument('--bundle', type=Path, required=True, help='NativeAdrenoMetalV2.bundle directory')
    p.add_argument('--out', type=Path, default=None, help='Output boot image path')
    p.add_argument('--work', type=Path, default=None, help='Scratch directory')
    p.add_argument('--install-rel', default=DEFAULT_INSTALL_REL, help='Seed-relative bundle path')
    p.add_argument('--memory-map', type=Path, default=SRC8G / 'inputs/muyu-memory.json',
                   help='8 GB FDT-derived memory map for offline /chosen verification')
    p.add_argument('--data-persist', type=int, choices=(0, 2), default=2,
                   help='Persistent Data mode in cmdline (default: 2 -> macos_data store)')
    p.add_argument('--self-test', action='store_true',
                   help='Offline check on any OS: trust merge + assembly math, no APFS write')
    args = p.parse_args()

    base = args.base.read_bytes()
    b, lens, cmd, kc, tree, seed, trust = parse_bundle(base)
    hashes = bundle_hashes(args.bundle)
    print(f'BASE {len(base)} B sha256={sha256(base)} lens={lens} cmdlen={len(cmd)}', flush=True)
    print(f'DRIVER {args.bundle.name} CDHash(es)={[h.hex() for h in hashes]}', flush=True)

    new_trust = trust_bundle(hashes, trust)
    print(f'TRUST {len(trust)} -> {len(new_trust)} B sha256={sha256(new_trust)[:16]}', flush=True)

    if args.self_test:
        out = assemble(base, b, lens, seed, new_trust, args.data_persist)
        verify_output(out, base, hashes, args.install_rel, args.memory_map, args.data_persist)
        if args.out:
            args.out.write_bytes(out)
            print(f'SELF-TEST IMAGE {args.out}', flush=True)
        return 0

    work = args.work or Path('work')
    work.mkdir(parents=True, exist_ok=True)
    raw = work / 'seed.raw'
    logical, extents = packed_ramdisk.regions(seed)
    print(f'SEED logical={logical} extents={len(extents)} encoded={len(seed)}', flush=True)
    with raw.open('wb') as handle:
        handle.truncate(logical)
        for off, chunk in extents:
            handle.seek(off)
            handle.write(chunk)
    apply_bundle_macos(raw, args.bundle, args.install_rel)
    meta = packed_ramdisk.pack(raw, work / 'seed-new.bin')
    new_seed = (work / 'seed-new.bin').read_bytes()
    print(f'SEED NEW {meta["encoded_bytes"]} B sha256={meta["sha256"][:16]}', flush=True)
    out = assemble(base, b, lens, new_seed, new_trust, args.data_persist)
    verify_output(out, base, hashes, args.install_rel, args.memory_map, args.data_persist)
    dst = args.out or work / 'boot8-nmv2-github-driver.img'
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(out)
    print(f'WROTE {dst}', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
