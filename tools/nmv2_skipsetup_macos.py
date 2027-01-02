#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inject the skip_setup overlay into the official NMV2 Data seed using macOS-native APFS.

Why: linux-apfs-rw inside a KVM guest produces an APFS container that passes apfsck
but macOS apfs.kext refuses to mount ("cannot connect disk").  Attaching the raw
seed with hdiutil and writing through mount_apfs on a macOS runner produces
checkpoints/omap history that macOS itself accepts.

Only stdlib + image/packed_ramdisk.py + image/seed_settings.py + their small data
files are needed; no KVM/apfs_vm dependency.
"""
import argparse
import hashlib
import io
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'image'))
import packed_ramdisk  # noqa: E402
import seed_settings  # noqa: E402
sys.path.insert(0, str(REPO / 'tools'))
import muyu_memory_dynamic as dyn  # noqa: E402

PAGE = 4096
HDR = 1040
CDHASH_NEW = bytes.fromhex('7320e8530eb6c106638ba42530974eabb0a3768d')

# Proven 8 GB cmdline from boot16k3-cibase-ramcmd-touch-persist2-setuptouch.img
# (CI16k KC + official NMV2 seed + apple-gpu-nmv2.trustcache, stable >60s), extended
# with the 8 GB memory baseline from docs/boot-args.md + boot-args-golden.toml:
#   vm_compressor=4 (replaces vm_compression_limit=98304),
#   k27-deny-exec2=Wallpaper* (no dynamic wallpapers on an 8 GB machine),
#   data-store-flatten=1 (docs persistent-data pair data-persist=2 data-store-flatten=1:
#   the store on macos_data is flattened self-contained and resumed by any seed).
# Dropped relative to the old string: piano-dpu-ubwc/piano-dpu-cursor (driver defaults),
# piano-nvram-log=0 (driver default 0). CMD is 1008 B, RESET_CMD 1023 B (field is 1024 B).
# muyu-sensors=0 is REQUIRED on the mixed16k build: 16k compiles MuyuSensors with
# MUYU_SENSORS_DEFAULT=1, and with it enabled ADSP never comes up, so MuyuPower
# (battery / AppleSmartBattery) and the audio backend (AW88261 / GPR / output) stay dead.
# Verified live 2026-12-30: without the flag -> speaker device exists, no sound, no battery;
# with muyu-sensors=0 -> battery + sound restored. muyu-touch-delay=0 was dropped to
# make room (driver default is 1 s before touch registers).
CMD_BASE = (
    'sheng-smp=1 native-ufs-root=1 offline-apfs-load=1 rootauth=0 union-hide-lower=1 '
    'sm8750-bt=5 sm8750-bt-delay=5 data-persist=2 '
    'data-volatile-mib=1536 data-volatile-reserve-mib=256 armcpu-spi-ipi=1 '
    'droidvm-timebase-hz=24000000 '
    'k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/watchdogd '
    'piano-dpu=2 piano-rtc=1 piano-rtc-offset=1754727358 '
    'piano-cpuidle=3 muyu-cpufreq=65 muyu-cpufreq-perf=95 muyu-cpufreq-mid=48 '
    'muyu-cpufreq-prime=72 muyu-cpufreq-idle=15 muyu-cpufreq-hold-ms=300 muyu-bus-dcvs=1 '
    'muyu-rpmh-unproxy=2 muyu-touch-irq=1 muyu-power=2 sheng-gpu-power=9 piano-wifi-iova=1 '
    'piano-dpu-flip=4 native-gop-display-builtin=1 native-gop-display-120=1 '
    'piano-video=0 vm_compressor=4 vm_compressor_validation=0 '
    'k27-deny-exec2=WallpaperAerials*,WallpaperVideo*,WallpaperSonoma*,WallpaperSequoia*,WallpaperDynamic*,MuyuIsland* '
    'kc-segment-release=1 kernel_stack_pages=2 vm_compression_limit=98304 '
    'piano-llcc-island-live=1'
)
CMD = '' + CMD_BASE + ' data-store-flatten=1 muyu-sensors=0'
# One-time recovery boot: also starts over a store that was flattened (self-contained)
# and therefore would otherwise be resumed for any seed of the same size. Boot it once,
# then keep using the normal image (same seed digest resumes the fresh store).
RESET_CMD = CMD_BASE + ' data-store-replace=1 sheng-data-reset=1 muyu-sensors=0'
assert len(CMD) < 1024, len(CMD)
assert len(RESET_CMD) < 1024, len(RESET_CMD)


def run(cmd, **kwargs):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    return subprocess.run([str(c) for c in cmd], check=True, **kwargs)


def unpack_seed(blob: bytes, raw: Path) -> int:
    logical, extents = packed_ramdisk.regions(blob)
    with raw.open('wb') as out:
        out.truncate(logical)
        for offset, chunk in extents:
            out.seek(offset)
            out.write(chunk)
    return logical


def add_extras(tar: tarfile.TarFile, extras: Path, count: int) -> int:
    """Append a directory tree (paths relative to the Data volume root) to the overlay tar.

    Used for the MuyuIsland app bundle (/Applications/MuyuIsland.app) and its
    launchd agent (/Library/LaunchAgents/org.muyu.island.plist) built on the runner.
    """
    extras = extras.resolve()
    if not extras.is_dir():
        raise ValueError(f'extras directory missing: {extras}')
    for root, dirs, files in os.walk(extras):
        dirs.sort()
        files.sort()
        rel_root = Path(root).relative_to(extras).as_posix()
        entries = [(d, 'dir') for d in dirs] + [(f, 'file') for f in files]
        for name, kind in entries:
            full = Path(root) / name
            rel = name if rel_root == '.' else f'{rel_root}/{name}'
            entry = tarfile.TarInfo(rel)
            entry.uid, entry.gid, entry.mtime = 0, 0, int(full.stat().st_mtime)
            if kind == 'dir':
                entry.type, entry.mode = tarfile.DIRTYPE, 0o755
                tar.addfile(entry)
            elif full.is_symlink():
                entry.type, entry.mode, entry.linkname = tarfile.SYMTYPE, 0o755, os.readlink(full)
                tar.addfile(entry)
            else:
                data = full.read_bytes()
                entry.type, entry.size = tarfile.REGTYPE, len(data)
                entry.mode = 0o755 if os.access(full, os.X_OK) and full.suffix == '' else (full.stat().st_mode & 0o777) or 0o644
                tar.addfile(entry, io.BytesIO(data))
            count += 1
    return count


def make_overlay(recipe: dict, path: Path, extras: Path | None = None) -> int:
    if path.exists():
        path.unlink()
    settings = recipe.get('settings', {})
    count = 0
    with tarfile.open(path, 'x') as tar:
        for dest, data, mode, uid, gid in seed_settings.files(settings, {}):
            entry = tarfile.TarInfo(dest)
            if mode == seed_settings.SYMLINK:
                entry.type, entry.linkname, entry.mode = tarfile.SYMTYPE, data.decode(), 0o755
                entry.uid, entry.gid = uid, gid
                tar.addfile(entry)
            else:
                entry.mode, entry.uid, entry.gid, entry.size = mode, uid, gid, len(data)
                tar.addfile(entry, io.BytesIO(data))
            count += 1
        if extras is not None:
            count = add_extras(tar, extras, count)
    names = [m.name for m in tarfile.open(path) if m.isfile()]
    for name in ('private/var/db/.AppleSetupDone',
                 'Library/Managed Preferences/com.apple.SetupAssistant.managed.plist'):
        if name not in names:
            raise ValueError(f'overlay missing {name}')
    for name in names:
        if name.startswith('/'):
            raise ValueError(f'overlay path must be relative: {name}')
    return count


def volume_for_data(disk):
    """Find the Data volume device inside the APFS container backed by physical store disk.

    hdiutil attach returns the physical store (e.g. disk2); diskutil/apfs then exposes
    the container as a synthetic disk (e.g. disk3) with the volume as disk3s1.
    """
    out = subprocess.check_output(['diskutil', 'apfs', 'list', '-plist'], text=True)
    pl = plistlib.loads(out.encode())
    disk_name = disk.rsplit('/', 1)[-1]
    for container in pl.get('Containers', []):
        stores = [(s.get('DeviceIdentifier') or '').rsplit('/', 1)[-1]
                  for s in container.get('PhysicalStores') or []]
        cdev = (container.get('ContainerReference') or '').rsplit('/', 1)[-1]
        print('container', cdev, 'stores', stores,
              'vols', [(v.get('Name'), v.get('Roles'), v.get('DeviceIdentifier'))
                       for v in container.get('Volumes', [])], flush=True)
        if stores and disk_name not in stores:
            continue
        for vol in container.get('Volumes', []):
            name = vol.get('Name', '')
            dev = vol.get('DeviceIdentifier', '')
            if dev and (name == 'Data' or 'Data' in (vol.get('Roles') or [])):
                vol_dev = dev if dev.startswith('/dev/') else f'/dev/{dev}'
                con_dev = f'/dev/{cdev}' if cdev else vol_dev
                return vol_dev, con_dev
    print('--- diskutil list ---', flush=True)
    subprocess.run(['diskutil', 'list'], check=False)
    print('--- diskutil apfs list ---', flush=True)
    subprocess.run(['diskutil', 'apfs', 'list'], check=False)
    raise RuntimeError(f'Data volume not found for {disk}')


def seed_user_home(mnt: Path, settings: dict):
    """Populate /Users/<user> from the Data volume's User Template, like data-template.sh does.

    The skip_setup overlay only ships a handful of files in the home; without the full template
    the seeded account has no Library/Keychains and no login keychain (macOS reports the missing
    keychain after login).
    """
    name = settings['user']
    home = mnt / 'Users' / name
    template = mnt / 'Library/User Template'
    candidates = seed_settings.user_templates(settings)
    localized = next((t for t in candidates if (template / t).is_dir()), 'English.lproj')
    copied = []
    for part in ('Non_localized', localized):
        src = template / part
        if src.is_dir():
            shutil.copytree(src, home, symlinks=True, dirs_exist_ok=True)
            copied.append(part)
    print('user template', copied, '->', home, 'exists', home.is_dir(), flush=True)
    run(['chown', '-R', '501:20', str(home)])
    return home


def install_login_keychain(work: Path, home: Path, settings: dict):
    """Create a real login keychain (password = account password) and install it in the home."""
    if not settings.get('password'):
        return
    keychain = work / 'login.keychain-db'
    if keychain.exists():
        keychain.unlink()
    run(['security', 'create-keychain', '-p', settings['password'], str(keychain)])
    # No -l / -u: do not lock on sleep and never lock after an idle timeout.
    run(['security', 'set-keychain-settings', str(keychain)])
    dest_dir = home / 'Library/Keychains'
    dest_dir.mkdir(parents=True, exist_ok=True)
    dest = dest_dir / 'login.keychain-db'
    shutil.copyfile(keychain, dest)
    os.chown(dest, 501, 20)
    os.chmod(dest, 0o600)
    print('login keychain', dest, dest.stat().st_size, 'B', flush=True)


def grow_raw_macos(work: Path, raw: Path, gib: int):
    """Grow the raw APFS Data container file to `gib` GiB before the APFS overlay runs
    (docs/known-issues.md: a larger sparse Data seed for desktop persistence). The seed
    is a whole-disk APFS container (no partition table), so ftruncate extends the physical
    store and diskutil apfs resizeContainer grows the container to fill it."""
    target = int(gib) * 1024**3
    size = raw.stat().st_size
    if target <= size:
        print('grow: raw already', size, 'B >=', target, flush=True)
        return
    print('grow: step 1 truncate raw', size, '->', target, 'B', flush=True)
    with raw.open('r+b') as f:
        f.truncate(target)
    print('grow: step 2 attach', flush=True)
    out = subprocess.check_output(
        ['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nomount', str(raw)],
        text=True, timeout=120)
    disks = re.findall(r'(/dev/disk\d+)', out)
    print('grow: attach out', out.strip().replace('\n', ' | '), 'disks', disks, flush=True)
    if not disks:
        raise RuntimeError(f'hdiutil attach returned no disk: {out}')
    disk = disks[0]
    dn = disk.rsplit('/', 1)[-1]
    try:
        print('grow: step 3 unmountDisk', disk, flush=True)
        subprocess.run(['diskutil', 'unmountDisk', disk], timeout=60)
        print('grow: step 4 apfs list', flush=True)
        pl = plistlib.loads(subprocess.check_output(['diskutil', 'apfs', 'list', '-plist'], text=True, timeout=60).encode())
        con = None
        for c in pl.get('Containers', []):
            stores = [(s.get('DeviceIdentifier') or '').rsplit('/', 1)[-1]
                      for s in c.get('PhysicalStores') or []]
            if dn in stores:
                con = (c.get('ContainerReference') or '').rsplit('/', 1)[-1]
                print('grow: container', con, 'stores', stores, 'vols',
                      [v.get('Name') for v in c.get('Volumes', [])], flush=True)
                break
        if not con:
            subprocess.run(['diskutil', 'list'], timeout=30)
            raise RuntimeError(f'no APFS container on {disk}')
        last = None
        for ref in (disk, f'/dev/{con}'):
            print('grow: step 5 resizeContainer', ref, '0', flush=True)
            p = subprocess.run(['diskutil', 'apfs', 'resizeContainer', ref, '0'], text=True,
                               capture_output=True, timeout=300)
            print('grow: resize rc', p.returncode, 'out', p.stdout[-500:], 'err', p.stderr[-500:], flush=True)
            if p.returncode == 0:
                last = ref
                break
        if last is None:
            raise RuntimeError('diskutil apfs resizeContainer failed')
        print('grow: step 6 apfs list after resize', flush=True)
        subprocess.run(['diskutil', 'apfs', 'list'], check=False, timeout=60)
        print('grow: step 7 fsck_apfs -n', con, flush=True)
        subprocess.run(['fsck_apfs', '-n', f'/dev/{con}'], check=True, timeout=300)
        print('grow: step 8 fsck ok', flush=True)
    finally:
        print('grow: step 9 detach', disk, flush=True)
        run(['hdiutil', 'detach', disk], timeout=120)
    print('grow: done raw now', raw.stat().st_size, 'B', flush=True)


def ensure_admin_groups(mnt: Path, settings: dict):
    """The offline Data template lists only root in staff/admin. Add the desktop account
    (and its GeneratedUID) so it is an administrator and can approve installs in GUI."""
    name = settings.get('user')
    if not name:
        return
    nodes = mnt / 'private/var/db/dslocal/nodes/Default'
    up = nodes / 'users' / f'{name}.plist'
    if not up.is_file():
        print('ensure_admin_groups: user record missing', up, flush=True)
        return
    user = plistlib.loads(up.read_bytes())
    guid = (user.get('generateduid') or [None])[0]
    for gname in ('staff', 'admin'):
        gp = nodes / 'groups' / f'{gname}.plist'
        if not gp.is_file():
            print('ensure_admin_groups: group missing', gp, flush=True)
            continue
        group = plistlib.loads(gp.read_bytes())
        users = group.setdefault('users', [])
        if name not in users:
            users.append(name)
        if guid:
            gm = group.setdefault('groupmembers', [])
            if guid not in gm:
                gm.append(guid)
        gp.write_bytes(plistlib.dumps(group, fmt=plistlib.FMT_BINARY))
        os.chmod(gp, 0o600)
        try:
            os.chown(gp, 0, 0)
        except PermissionError:
            pass
        print('ensure_admin_groups:', gname, 'users', group.get('users'),
              'groupmembers', group.get('groupmembers'), flush=True)


def apply_overlay_macos(work: Path, raw: Path, overlay: Path, settings: dict,
                        extras: Path | None = None):
    mnt = work / 'data-mount'
    if mnt.exists():
        shutil.rmtree(mnt)
    mnt.mkdir(parents=True)

    out = subprocess.check_output(
        ['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage',
         '-nomount', str(raw)], text=True)
    disks = re.findall(r'(/dev/disk\d+)', out)
    if not disks:
        raise RuntimeError(f'hdiutil attach returned no disk: {out}')
    disk = disks[0]
    vol = None
    try:
        vol, con_dev = volume_for_data(disk)
        # diskutil may auto-mount the Data volume; unmount before rw mount.
        subprocess.run(['umount', vol], check=False)
        run(['mount_apfs', '-o', 'rw', vol, str(mnt)])
        home = seed_user_home(mnt, settings)
        run(['tar', '-xpf', str(overlay), '-C', str(mnt)])
        run(['chown', '-R', '501:20', str(home)])
        if extras is not None:
            # Verify extras landed on the mounted Data volume (the packed seed
            # only stores APFS tree nodes, so path strings are not contiguous).
            for src in sorted(p for p in extras.rglob('*') if p.is_file()):
                dest = mnt / src.relative_to(extras)
                if not dest.is_file() or dest.stat().st_size != src.stat().st_size:
                    raise RuntimeError(f'extras not installed: {dest}')
            installed = [str(mnt / rel) for rel in (
                'Applications/MuyuIsland.app/Contents/MacOS/MuyuIsland',
                'Applications/MuyuIsland.app/Contents/Info.plist',
                'Library/LaunchAgents/org.muyu.island.plist')
                if (mnt / rel).is_file()]
            print('extras installed', installed, flush=True)
        install_login_keychain(work, home, settings)
        ensure_admin_groups(mnt, settings)
        run(['sync'])
        for path in (mnt / 'Users', home, home / 'Library', home / 'Library/Preferences',
                     home / 'Library/Keychains'):
            print('--- ls', path, flush=True)
            subprocess.run(['ls', '-la', str(path)], check=False)
        run(['umount', str(mnt)])
        # fsck can only run once the container is no longer mounted read/write.
        run(['fsck_apfs', '-n', con_dev])
        vol = None
    finally:
        if vol is not None:
            subprocess.run(['umount', str(mnt)], check=False)
            subprocess.run(['umount', vol], check=False)
        run(['hdiutil', 'detach', disk])
        shutil.rmtree(mnt, ignore_errors=True)


def parse_bundle(d: bytes):
    if d[:8] != b'ANDROID!':
        raise ValueError('not an ANDROID! boot image')
    ks = struct.unpack_from('<I', d, 8)[0]
    pos = 0
    while True:
        i = d.find(b'\xcf\xfa\xed\xfe', pos, 4_000_000)
        if i < 0:
            raise ValueError('embedded Darwin boot bundle not found')
        if i >= HDR and struct.unpack_from('<I', d, i + 12)[0] == 12:
            lens = struct.unpack_from('<4I', d, i - HDR)
            if all(lens) and (i - PAGE - HDR) + HDR + sum(lens) == ks:
                b = i - HDR
                break
        pos = i + 4
    off = b + HDR
    parts = []
    for n in lens:
        parts.append(d[off:off + n])
        off += n
    # DTB/tail sits at align(original kernel_size); boot-16k.img has one extra
    # non-DTB page before it, which assemble() strips.
    old_toff = ((ks + PAGE - 1) // PAGE) * PAGE
    return b, lens, parts, off, d[old_toff:]


def assemble(base_boot: Path, seed: bytes, trust: bytes, out: Path, cmd: str = CMD):
    d = base_boot.read_bytes()
    b, lens, parts, bundle_end, tail_raw = parse_bundle(d)
    dtb_size, dtb_field = struct.unpack_from('<2I', d, 1648)
    tail = tail_raw
    if len(tail_raw) == dtb_size + PAGE:
        print('stripping extra 4096 B non-DTB page before tail', flush=True)
        tail = tail_raw[PAGE:]
    assert len(tail) == dtb_size, (len(tail), dtb_size)
    kc_len, tree_len = lens[0], lens[1]
    new_lens = (kc_len, tree_len, len(seed), len(trust))
    new_ks = (b - PAGE) + HDR + sum(new_lens)
    new_bundle_end = b + HDR + sum(new_lens)
    aligned = ((new_bundle_end + PAGE - 1) // PAGE) * PAGE
    result = bytearray(d[:b + HDR])
    struct.pack_into('<4I', result, b, *new_lens)
    result[b + 16:b + HDR] = cmd.encode('ascii').ljust(1024, b'\0')
    result.extend(parts[0])
    result.extend(parts[1])
    result.extend(seed)
    result.extend(trust)
    result.extend(b'\0' * (aligned - new_bundle_end))
    result.extend(tail)
    struct.pack_into('<I', result, 8, new_ks)
    struct.pack_into('<2I', result, 1648, dtb_size, dtb_field)
    out.write_bytes(result)

    v = out.read_bytes()
    b1, l1, p1, be1, ta1 = parse_bundle(v)
    assert l1 == new_lens and p1 == [parts[0], parts[1], seed, trust]
    assert be1 == new_bundle_end
    assert struct.unpack_from('<I', v, 8)[0] == new_ks
    assert len(v) == aligned + len(tail) and v[aligned:] == tail
    assert CDHASH_NEW in trust, 'new NMV2 CDHash missing from trustcache'

    import runpy
    saved = sys.argv
    sys.argv = [str(REPO / 'tools/muyu-memory.py')]
    try:
        layout = runpy.run_path(str(REPO / 'tools/muyu-memory.py'))['load'](
            REPO / 'inputs/muyu-memory.json', sku_top_reserve='auto')
    finally:
        sys.argv = saved
    mem = dyn.verify_boot_bundle_memory(v, layout)
    assert mem['dram_size'] == '0x200000000' and mem['bank_count'] == 2
    print('8G memory verify PASS', mem, flush=True)
    print('boot.img', out, len(v), 'sha256', hashlib.sha256(v).hexdigest(), flush=True)
    print('kc', hashlib.sha256(parts[0]).hexdigest()[:16],
          'adt', hashlib.sha256(parts[1]).hexdigest()[:16],
          'seed', hashlib.sha256(seed).hexdigest()[:16],
          'trust', hashlib.sha256(trust).hexdigest()[:16],
          'dtb', len(tail), 'cmdlen', len(cmd), flush=True)
    print('cmdline:', cmd, flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--seed', type=Path, required=True, help='official scratch-data-nmv2-ram.img')
    p.add_argument('--trust', type=Path, required=True, help='apple-gpu-nmv2.trustcache')
    p.add_argument('--base-boot', type=Path, required=True, help='8 GB CI boot-16k.img')
    p.add_argument('--recipe', type=Path, required=True)
    p.add_argument('--work', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--extras', type=Path, help='directory tree (relative to the Data volume root) added to the overlay')
    p.add_argument('--out-reset', type=Path, help='also write the one-time store-reset cmdline variant of the image')
    p.add_argument('--skip-apfs', action='store_true', help='testing only: skip macOS APFS write')
    p.add_argument('--grow-gib', type=int, default=0, help='grow the raw Data disk image to N GiB before APFS overlay')
    args = p.parse_args()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    recipe = tomllib.loads(args.recipe.read_text())
    settings = recipe.get('settings', {})
    if not settings.get('skip_setup') or not settings.get('user') or settings.get('password') is None:
        raise ValueError('recipe must enable skip_setup with a local user and a password string')

    seed = args.seed.read_bytes()
    raw = args.work / 'data.raw'
    print('unpacked seed logical', unpack_seed(seed, raw), 'B', flush=True)

    overlay = args.work / 'overlay.tar'
    print('overlay files', make_overlay(recipe, overlay, args.extras), flush=True)
    if not args.skip_apfs:
        if args.grow_gib:
            grow_raw_macos(args.work, raw, args.grow_gib)
        apply_overlay_macos(args.work, raw, overlay, settings, args.extras)
    new_seed = args.work / 'scratch-data-nmv2-skipsetup-ram.img'
    print('packing raw', raw.stat().st_size, 'B ->', new_seed, flush=True)
    packed_ramdisk.pack(raw, new_seed)
    print('packed', new_seed.stat().st_size, 'B', flush=True)
    seed_bytes = new_seed.read_bytes()
    if not args.skip_apfs:
        logical, extents = packed_ramdisk.regions(seed_bytes)
        # Do not materialize the whole logical disk (e.g. 28 GiB for a grown seed); the
        # packed extents hold every nonzero byte, which is all the needle counts need.
        check = b''.join(chunk for _, chunk in extents)
        print('verify seed logical', logical, 'B, extents', len(extents), 'packed bytes', len(check), flush=True)
        for needle in (b'.AppleSetupDone', b'SkipSetupItems', b'autoLoginUser', b'kcpassword',
                       b'autoLoginUserScreenLocked', b'NativeAdrenoMetalV2.publish', b'NativeAdrenoMetalV2.bundle'):
            assert check.count(needle) > 0, f'seed lost {needle}'
        if settings.get('accessibility_keyboard'):
            assert check.count(b'virtualKeyboardOnOff') > 0, 'virtual keyboard missing'
        if args.extras is not None:
            for needle in (b'MuyuIsland', b'org.muyu.island'):
                assert check.count(needle) > 0, f'extras missing from seed: {needle!r}'
        print('skip_setup marks verified', {n.decode(): check.count(n) for n in (
            b'.AppleSetupDone', b'SkipSetupItems', b'autoLoginUser', b'kcpassword',
            b'virtualKeyboardOnOff', b'autoLoginUserScreenLocked', b'askForPassword',
            b'MuyuIsland', b'org.muyu.island')}, flush=True)
    print('new seed', new_seed, new_seed.stat().st_size, 'B sha256',
          hashlib.sha256(seed_bytes).hexdigest(), flush=True)
    trust_bytes = args.trust.read_bytes()
    assemble(args.base_boot, seed_bytes, trust_bytes, args.out)
    if args.out_reset is not None:
        assemble(args.base_boot, seed_bytes, trust_bytes, args.out_reset, cmd=RESET_CMD)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
