#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Rebuild the macOS volatile Data seed with skip_setup while preserving NativeAdrenoMetalV2.

Unpacks the release scratch-data-nmv2-ram.img (DBRDISK1), applies the project's
skip_setup overlay from image/seed_settings.py inside the apfs_vm KVM guest
(read-write linux-apfs-rw inside the guest only), repacks DBRDISK1, and
assembles an 8 GB pure-RAM boot.img with the matching apple-gpu-nmv2.trustcache.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import sys
import tarfile
import tomllib

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'image'))
sys.path.insert(0, str(REPO / 'tools/build-support'))
import packed_ramdisk  # noqa: E402
import seed_settings  # noqa: E402
import apfs_vm  # noqa: E402
import build_volumes  # noqa: E402
import volumes  # noqa: E402

PAGE = 4096
HDR = 1040
# Proven 8 GB pure-RAM cmdline (matches boot16k3-cibase-ramcmd-touch.img).
CMD = (
    '-v sheng-smp=1 native-ufs-root=1 offline-apfs-load=1 rootauth=0 union-hide-lower=1 '
    'ca-triple-buffer=1 ca-free-wakeup=1 sm8750-bt=5 sm8750-bt-delay=5 data-persist=0 '
    'data-volatile-mib=1536 data-volatile-reserve-mib=256 armcpu-spi-ipi=1 '
    'pstore-console=0xa7000000 pstore-console-size=0x100000 droidvm-timebase-hz=24000000 '
    'k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/watchdogd '
    'acm_fastsim=1 panic_on_crash_disabled=1 piano-dpu=2 piano-rtc=1 piano-rtc-offset=1754727358 '
    'piano-cpuidle=3 muyu-cpufreq=65 muyu-cpufreq-perf=95 muyu-cpufreq-mid=48 '
    'muyu-cpufreq-prime=72 muyu-cpufreq-idle=15 muyu-cpufreq-hold-ms=300 muyu-bus-dcvs=1 '
    'muyu-rpmh-unproxy=2 vm_compression_limit=98304 piano-nvram-log=0 '
    'k27-deny-exec2=WallpaperAerials*,WallpaperVideo*,WallpaperSonoma*,WallpaperSequoia*,'
    'WallpaperDynamic* muyu-touch-irq=1 muyu-power=2 sheng-gpu-power=9 piano-wifi-iova=1 '
    'piano-dpu-flip=4 piano-dpu-ubwc=2 piano-dpu-cursor=1'
)
assert len(CMD) < 1024


def unpack_seed(blob: bytes, raw: Path) -> int:
    logical, extents = packed_ramdisk.regions(blob)
    with raw.open('wb') as out:
        out.truncate(logical)
        for offset, chunk in extents:
            out.seek(offset)
            out.write(chunk)
    return logical


def make_overlay(recipe: dict, path: Path) -> int:
    if path.exists():
        path.unlink()
    build_volumes.overlay(path, 'Data', recipe, recipe.get('settings', {}), {})
    with tarfile.open(path) as tar:
        names = [m.name for m in tar if m.isfile()]
    required = ('private/var/db/.AppleSetupDone',
                'Library/Managed Preferences/com.apple.SetupAssistant.managed.plist')
    for name in required:
        if name not in names:
            raise ValueError(f'overlay missing {name}')
    return len(names)


def apply_overlay(work: Path, inputs: Path, raw: Path, overlay: Path):
    tools_lock = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())
    os.environ['APFS_GUEST_ROOT'] = str(volumes.prepare_guest(work, inputs, tools_lock['guest']))
    tools = apfs_vm.Tools(work)
    script = '''mount -t apfs -o readwrite /dev/vda /m
cd /m
/usr/bin/tar -xpf /dev/vdb
cd /
umount /m
'''
    apfs_vm.job(tools, 'nmv2-skipsetup', script, [(raw, True), (overlay, False)], work / 'nmv2-skipsetup.log')
    tools.apfsck()


def assemble(base_boot: Path, seed: bytes, trust: bytes, out: Path):
    d = bytearray(base_boot.read_bytes())
    if d[:8] != b'ANDROID!':
        raise ValueError('base boot image is not ANDROID!')
    ks = struct.unpack_from('<I', d, 8)[0]
    page = struct.unpack_from('<I', d, 36)[0]
    assert page == PAGE
    pos = 0
    bundle = None
    while True:
        i = d.find(b'\xcf\xfa\xed\xfe', pos, 4_000_000)
        if i < 0:
            break
        if i >= HDR and struct.unpack_from('<I', d, i + 12)[0] == 12:
            lens = struct.unpack_from('<4I', d, i - HDR)
            if all(lens) and (i - PAGE - HDR) + HDR + sum(lens) == ks:
                bundle = i - HDR
                break
        pos = i + 4
    if bundle is None:
        raise ValueError('embedded Darwin boot bundle not found')
    kc_len, tree_len, old_seed_len, old_trust_len = struct.unpack_from('<4I', d, bundle)
    seed_off = bundle + HDR + kc_len + tree_len
    old_seed = bytes(d[seed_off:seed_off + old_seed_len])
    old_trust = bytes(d[seed_off + old_seed_len:seed_off + old_seed_len + old_trust_len])
    tail = bytes(d[((ks + PAGE - 1) // PAGE) * PAGE:])

    new_lens = (kc_len, tree_len, len(seed), len(trust))
    new_ks = (bundle - PAGE) + HDR + sum(new_lens)
    aligned = ((new_ks + PAGE - 1) // PAGE) * PAGE
    result = bytearray(d[:bundle + HDR])
    struct.pack_into('<4I', result, bundle, *new_lens)
    result[bundle + 16:bundle + HDR] = CMD.encode('ascii').ljust(1024, b'\0')
    result.extend(d[bundle + HDR:bundle + HDR + kc_len + tree_len])
    result.extend(seed)
    result.extend(trust)
    result.extend(b'\0' * (aligned - new_ks))
    result.extend(tail)
    struct.pack_into('<I', result, 8, new_ks)

    out.write_bytes(result)
    v = out.read_bytes()
    assert struct.unpack_from('<I', v, 8)[0] == new_ks
    assert struct.unpack_from('<4I', v, bundle) == new_lens
    assert v[seed_off:seed_off + len(seed)] == seed
    assert v[seed_off + len(seed):seed_off + len(seed) + len(trust)] == trust
    assert v[PAGE + aligned:] == tail

    dyn = runpy.run_path(str(REPO / 'tools/muyu_memory_dynamic.py'))
    mem = runpy.run_path(str(REPO / 'tools/muyu-memory.py'))
    layout = mem['load'](str(REPO / 'inputs/muyu-memory.json'), sku_top_reserve='auto')
    verified = dyn['verify_boot_bundle_memory'](v, layout)
    print('8G memory verify PASS', verified, flush=True)
    print(f'boot.img: {out} {len(v)} B sha256 {hashlib.sha256(v).hexdigest()}', flush=True)
    print(f'old seed {old_seed_len} -> {len(seed)}, old trust {old_trust_len} -> {len(trust)}', flush=True)
    print('cmdlen', len(CMD), flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--inputs', type=Path, required=True, help='pinned guest debs/archives cache')
    p.add_argument('--seed', type=Path, required=True, help='scratch-data-nmv2-ram.img')
    p.add_argument('--trust', type=Path, required=True, help='apple-gpu-nmv2.trustcache')
    p.add_argument('--base-boot', type=Path, required=True, help='8 GB boot-16k.img')
    p.add_argument('--recipe', type=Path, required=True)
    p.add_argument('--work', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--skip-apfs', action='store_true', help='testing only: skip the KVM overlay step')
    args = p.parse_args()
    args.work = args.work.resolve()
    args.inputs = args.inputs.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    recipe = tomllib.loads(args.recipe.read_text())
    settings = recipe.get('settings', {})
    if not settings.get('skip_setup') or not settings.get('user') or not settings.get('password'):
        raise ValueError('recipe must enable skip_setup with a local user/password')

    seed = args.seed.read_bytes()
    raw = args.work / 'data.raw'
    logical = unpack_seed(seed, raw)
    print(f'unpacked seed logical {logical} B', flush=True)

    overlay = args.work / 'overlay.tar'
    count = make_overlay(recipe, overlay)
    print(f'overlay files {count}', flush=True)

    if not args.skip_apfs:
        apply_overlay(args.work, args.inputs, raw, overlay)
    new_seed = args.work / 'scratch-data-nmv2-skipsetup-ram.img'
    if new_seed.exists():
        new_seed.unlink()
    packed_ramdisk.pack(raw, new_seed)
    print(f'new seed {new_seed} {new_seed.stat().st_size} B sha256 {hashlib.sha256(new_seed.read_bytes()).hexdigest()}', flush=True)

    assemble(args.base_boot, new_seed.read_bytes(), args.trust.read_bytes(), args.out)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
