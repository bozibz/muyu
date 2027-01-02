# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Native macOS APFS volume assembly and Mach-O inventory without QEMU/KVM.

Uses macOS's own raw disk image attachment (hdiutil), APFS formatter (newfs_apfs),
native kernel APFS mount (mount_apfs) and checker (fsck_apfs). Operations that
create root-owned APFS trees or read 0700 root:wheel template/dslocal paths
escalate only this helper via sudo so root:wheel ownership, user uid/gid (501:20)
and permissions are preserved on the target APFS volumes.
"""
import argparse
import base64
from contextlib import contextmanager
import errno
import filecmp
import fnmatch
import json
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import uuid

HERE = Path(__file__).resolve().parent
APFS_CONTAINER_HINT = 'EF57347C-0000-11AA-AA11-00306543ECAC'
APFS_VOLUME_HINT = '41504653-0000-11AA-AA11-00306543ECAC'
LAYOUT = tomllib.loads((HERE / 'system-macos.toml').read_text())
APFS = LAYOUT['apfs']
ARCHIVE = LAYOUT['archive']
SYSTEM = LAYOUT['system']
DATA_TEMPLATE_PATHS = (
    'private/var',
    'private/etc',
    'Library',
    'Users',
    'Applications',
    'Volumes',
    'cores',
    'opt',
    'pkg',
    'usr/local',
    'System/Library/Caches',
    'System/Volumes/Hardware',
)
LIBRARY_APPLE_MATERIALIZE_DEFAULT = False
DBRDISK1_HEADER_BYTES = 32
DBRDISK1_EXTENT_ENTRY_BYTES = 16
DBRDISK1_MAX_EXTENTS = 65536
MLA_MAX_ENTS = 4096
MLA_NAMES_SZ = 393216
UF_COMPRESSED = 0x20
SF_RESTRICTED = 0x00080000
LIBRARY_APPLE_SEED_IDENTITY_WARNING = (
    'Enabling host-side Library/Apple materialization changes data.img contents '
    'and therefore changes the SHNGSEED2 seedIdentity hash, causing existing '
    'macos_data stores to fall back to volatile mode until separately replaced. '
    'Default behavior remains symlinked (OFF); separate on-device capacity and '
    'compatibility acceptance is required before enabling it.'
)
_SPECIAL_SAMPLE_LIMIT = 16


def _run(command, **options):
    options.setdefault('stdout', sys.stderr)
    return subprocess.run([str(c) for c in command], check=True, **options)


def fletcher64(block):
    """Compute the 8-byte little-endian APFS Fletcher-64 checksum of a 4 KiB block."""
    s1 = 0
    s2 = 0
    for (val,) in struct.iter_unpack('<I', block[8:]):
        s1 = (s1 + val) % 0xffffffff
        s2 = (s2 + s1) % 0xffffffff
    c1 = 0xffffffff - ((s1 + s2) % 0xffffffff)
    c2 = 0xffffffff - ((s1 + c1) % 0xffffffff)
    return struct.pack('<II', c1, c2)


def _patch_volume_uuid(disk, target_uuid):
    """Set apfs_vol_uuid (offset 0xF0) on valid APSB blocks using SEEK_DATA so sparse disks stay sparse."""
    raw_uuid = uuid.UUID(str(target_uuid)).bytes
    logical = Path(disk).stat().st_size
    patched = 0
    fd = os.open(disk, os.O_RDWR)
    try:
        pos = 0
        while pos < logical:
            try:
                start = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError as exc:
                if exc.errno == errno.ENXIO:
                    break
                raise
            end = min(os.lseek(fd, start, os.SEEK_HOLE), logical)
            block_off = (start // 4096) * 4096
            while block_off < end:
                raw = os.pread(fd, 4096, block_off)
                if len(raw) == 4096 and raw[32:36] == b'APSB' and fletcher64(raw) == raw[:8]:
                    blk = bytearray(raw)
                    blk[0xF0:0x100] = raw_uuid
                    blk[:8] = fletcher64(blk)
                    if os.pwrite(fd, bytes(blk), block_off) != 4096:
                        raise RuntimeError(f'{disk}: short pwrite at {block_off:#x}')
                    patched += 1
                block_off += 4096
            pos = end
        os.fsync(fd)
    finally:
        os.close(fd)
    if patched < 1:
        raise RuntimeError(f'{disk}: no APFS volume superblock (APSB) found to stamp UUID')


@contextmanager
def _cleanup(action, *args):
    """Run cleanup even after failure, retaining the first exception and any cleanup diagnostics."""
    original = None
    try:
        yield
    except BaseException as exc:
        original = exc
        raise
    finally:
        try:
            action(*args)
        except Exception as exc:
            if original is None:
                raise
            original.add_note(f'cleanup failed: {exc}')


@contextmanager
def _mount_workspace(prefix):
    # A failed unmount may leave a live filesystem here. Never recursively remove it.
    # Under sudo the caller may own TMPDIR. Its parent must not permit replacing the private workspace.
    parent = '/private/tmp' if sys.platform == 'darwin' and os.geteuid() == 0 else None
    directory = Path(tempfile.mkdtemp(prefix=prefix, dir=parent))
    with _cleanup(directory.rmdir):
        yield directory


@contextmanager
def attach_raw(image, *, readonly=True, section=None):
    """Attach a raw APFS image (or byte window) without auto-mounting; yield (raw_dev, container_dev, vol_dev)."""
    cmd = ['hdiutil', 'attach', '-plist', '-imagekey', 'diskimage-class=CRawDiskImage',
           '-nomount', '-noverify']
    if readonly:
        cmd.append('-readonly')
    if section is not None:
        offset, size = section
        if offset % 512 or size % 512:
            raise ValueError(f'Section must be 512-byte aligned: offset={offset}, size={size}')
        cmd += ['-section', f'{offset // 512},{size // 512}']
    cmd.append(str(image))
    info = plistlib.loads(subprocess.check_output(cmd))
    entities = info.get('system-entities', [])
    raw_dev = next((e['dev-entry'] for e in entities if not e.get('content-hint')), None)
    if raw_dev is None and entities:
        raw_dev = entities[0]['dev-entry']
    if not raw_dev:
        raise RuntimeError(f'{image}: hdiutil returned no device')
    with _cleanup(_run, ['hdiutil', 'detach', raw_dev]):
        cont_dev = next((e['dev-entry'] for e in entities if e.get('content-hint') == APFS_CONTAINER_HINT), None)
        vol_dev = next((e['dev-entry'] for e in entities if e.get('content-hint') == APFS_VOLUME_HINT), None)
        yield raw_dev, cont_dev, vol_dev


@contextmanager
def mount_apfs_image(image, mountpoint, *, readonly=True, section=None):
    """Attach and mount a raw APFS image at mountpoint, detaching cleanly on exit."""
    mountpoint = Path(mountpoint)
    mountpoint.mkdir()

    def remove_mountpoint():
        if mountpoint.is_mount():
            raise RuntimeError(f'{mountpoint}: volume is still mounted')
        mountpoint.rmdir()

    with _cleanup(remove_mountpoint), attach_raw(image, readonly=readonly, section=section) as (_, _, vol_dev):
        if not vol_dev:
            raise RuntimeError(f'{image}: no APFS volume synthesized by hdiutil')
        opts = APFS['read_mount'] if readonly else APFS['write_mount']
        _run(['mount_apfs', '-o', opts, vol_dev, str(mountpoint)])
        with _cleanup(_run, ['umount', str(mountpoint)]):
            if readonly:
                yield mountpoint
            else:
                with _cleanup(_cleanup_daemon_clutter, mountpoint):
                    yield mountpoint


def _cleanup_daemon_clutter(mountpoint):
    for name in APFS['cleanup']:
        clutter = Path(mountpoint) / name
        if clutter.is_symlink() or clutter.is_file():
            clutter.unlink(missing_ok=True)
        elif clutter.is_dir():
            shutil.rmtree(clutter)


def format_volume(disk, label, vol_uuid):
    """Create a raw partitionless APFS container on disk with exact label and volume UUID."""
    with attach_raw(disk, readonly=False) as (raw_dev, _, _):
        _run(['newfs_apfs', '-v', label, *APFS['format_ownership'], raw_dev])
    _patch_volume_uuid(disk, vol_uuid)
    with attach_raw(disk, readonly=True) as (_, cont_dev, _):
        if not cont_dev:
            raise RuntimeError(f'{disk}: formatted image did not attach as an APFS container')
        apfs = plistlib.loads(subprocess.check_output(['diskutil', 'apfs', 'list', '-plist', cont_dev]))
        actual = apfs['Containers'][0]['Volumes'][0]['APFSVolumeUUID']
        if actual.upper() != str(vol_uuid).upper():
            raise RuntimeError(f'{disk}: expected volume UUID {vol_uuid}, got {actual}')


def check_volume(disk):
    """Run Apple's native fsck_apfs read-only check on a raw APFS container."""
    with attach_raw(disk, readonly=True) as (_, cont_dev, _):
        if not cont_dev:
            raise RuntimeError(f'{disk}: missing APFS container for fsck_apfs')
        _run(['fsck_apfs', '-n', '-l', cont_dev])


def _copy_members(source, rel, excludes, recursive):
    """Select the same members for bsdtar and for native flag restoration."""
    if any(fnmatch.fnmatchcase(rel.as_posix(), pattern) for pattern in excludes):
        return
    info = (source / rel).lstat()
    yield rel, info.st_flags & ARCHIVE['flags_mask']
    if recursive and stat.S_ISDIR(info.st_mode):
        for child in (source / rel).iterdir():
            yield from _copy_members(source, rel / child.name, excludes, recursive)


def _restore_flags(path, required):
    mask = ARCHIVE['flags_mask']
    actual = path.lstat().st_flags
    if actual & mask == required:
        return
    try:
        os.chflags(path, (actual & ~mask) | required, follow_symlinks=False)
    except OSError as exc:
        raise RuntimeError(f'{path}: cannot set required APFS flags {required:#x}: {exc}') from exc
    actual = path.lstat().st_flags & mask
    if actual != required:
        raise RuntimeError(f'{path}: APFS flags {actual:#x}, expected {required:#x}')


def _copy_tar(src_root, dst_root, target, *, excludes=(), rename_to=None, recursive=True):
    """Copy file contents and metadata, then apply and verify the APFS archive mask."""
    dst_root.mkdir(parents=True, exist_ok=True)
    members = list(_copy_members(src_root, Path(target), excludes, recursive))
    src_cmd = ['tar', '-C', src_root, *ARCHIVE['metadata'], '--no-recursion']
    if rename_to:
        # Only the stock mount executable is renamed, before its protection bits are restored.
        src_cmd += ['-s', f',^{target}$,{rename_to},']
    dst_cmd = ['tar', '-C', dst_root, *ARCHIVE['metadata'], '-xf', '-']
    with tempfile.TemporaryFile() as names:
        for rel, _ in members:
            names.write(os.fsencode(rel) + b'\0')
        names.seek(0)
        with subprocess.Popen([*src_cmd, '-cf', '-', '--null', '-T', '-'], stdin=names,
                              stdout=subprocess.PIPE) as archive:
            try:
                _run(dst_cmd, stdin=archive.stdout)
            finally:
                archive.stdout.close()
            if archive.wait():
                raise RuntimeError(f'tar copy failed: {src_root} -> {dst_root}')
    # Apply children before parents, including the directory entry of a non-recursive copy.
    for rel, flags in reversed(members):
        _restore_flags(dst_root / (rename_to or rel), flags)


def _extract_overlay(overlay_tar, dst_root):
    # build_volumes.overlay emits recipe modes and owners, with no source inode flags.
    _run(['tar', '-C', dst_root, *ARCHIVE['metadata'], '-xf', overlay_tar])


def _verify_overlay(overlay_tar, mounted_root):
    """Verify every member of overlay.tar is present on the mounted volume with matching content/link/mode."""
    mounted_root = Path(mounted_root)
    with tarfile.open(overlay_tar) as tar:
        for member in tar.getmembers():
            rel = member.name.removeprefix('./').lstrip('/')
            if not rel:
                continue
            target = mounted_root / rel
            st = target.lstat()
            if member.issym():
                if not stat.S_ISLNK(st.st_mode):
                    raise RuntimeError(f'verify: expected symlink at {rel}')
                if os.readlink(target) != member.linkname:
                    raise RuntimeError(f'verify: symlink target mismatch at {rel}')
            elif member.isfile():
                if not stat.S_ISREG(st.st_mode):
                    raise RuntimeError(f'verify: expected regular file at {rel}')
                expected = tar.extractfile(member).read()
                if target.read_bytes() != expected:
                    raise RuntimeError(f'verify: content mismatch at {rel}')
                if stat.S_IMODE(st.st_mode) != (member.mode & 0o7777):
                    raise RuntimeError(f'verify: mode mismatch at {rel}')
                if st.st_uid != member.uid or st.st_gid != member.gid:
                    raise RuntimeError(f'verify: owner mismatch at {rel}: {st.st_uid}:{st.st_gid} != {member.uid}:{member.gid}')


def _read_original_settings(os_image):
    """Read stock macOS template preference files from the pinned OS image (must run as root for 0700 dslocal)."""
    sys.path.insert(0, str(HERE))
    import seed_settings as seed
    sources = (seed.STAFF, seed.ADMIN, seed.LOGIN, seed.DISABLED, seed.SETUP)
    result = {}
    with _mount_workspace(prefix='muyu-prefs-') as tmp:
        with mount_apfs_image(os_image, Path(tmp) / 'os', readonly=True) as mnt:
            template = mnt / 'System/Library/Templates/Data'
            for rel in sources:
                p = template / rel
                if p.is_file():
                    result[rel] = p.read_bytes()
            for account in (template / seed.USERS).rglob('*.plist'):
                if account.is_file() and not account.is_symlink():
                    result[str(account.relative_to(template))] = account.read_bytes()
            tpl_dir = template / seed.TEMPLATE
            if tpl_dir.is_dir():
                for child in sorted(tpl_dir.iterdir()):
                    global_plist = child / seed.GLOBAL
                    if global_plist.is_file():
                        result[str(global_plist.relative_to(template))] = global_plist.read_bytes()
    missing = [rel for rel in (seed.ADMIN, seed.STAFF) if rel not in result]
    if missing:
        raise RuntimeError(f'{os_image}: missing required template group plists: {", ".join(missing)}')
    return result


def original_settings(os_image):
    """Read stock macOS template preference files from the pinned OS image (escalating via sudo for 0700 dslocal)."""
    if os.geteuid() != 0:
        proc = _run(_helper_command('prefs', os_image), stdout=subprocess.PIPE)
        return {k: base64.b64decode(v) for k, v in json.loads(proc.stdout).items()}
    return _read_original_settings(os_image)


def _stage_cryptex_root(disk, sys_cryptex, app_cryptex):
    with _mount_workspace(prefix='muyu-cryptex-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt:
            with mount_apfs_image(sys_cryptex, tmp / 'sys', readonly=True) as src:
                _copy_tar(src, mnt, '.', excludes=LAYOUT['cryptex']['exclude'])
            with mount_apfs_image(app_cryptex, tmp / 'app', readonly=True) as src:
                app = mnt / LAYOUT['cryptex']['app']
                app.mkdir(parents=True, exist_ok=True)
                os_link = mnt / LAYOUT['cryptex']['os_link']
                if not os_link.is_symlink():
                    os.symlink(LAYOUT['cryptex']['os_target'], os_link)
                _copy_tar(src, app, '.')


def _stage_system_root(disk, os_image, overlay_tar):
    with _mount_workspace(prefix='muyu-sys-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            template = os_mnt / SYSTEM['template']
            if not (template / 'private/var').is_dir():
                raise RuntimeError(f'{os_image}: missing {template}/private/var')
            for paths, destination in ((SYSTEM['copy'], mnt), (SYSTEM['data_copy'], mnt / SYSTEM['data_root'])):
                for rel in paths:
                    if (template / rel).exists() or (template / rel).is_symlink():
                        _copy_tar(template, destination, rel)
            for rel in SYSTEM['directories']:
                (mnt / rel).mkdir(parents=True, exist_ok=True)
            _copy_tar(os_mnt, mnt, Path(SYSTEM['mount']).parent, recursive=False)
            _copy_tar(os_mnt, mnt, SYSTEM['mount'], rename_to=SYSTEM['stock_mount'])
            for rel, content in SYSTEM['wrappers'].items():
                (mnt / rel).write_text(content, encoding='ascii')
                os.chmod(mnt / rel, SYSTEM['wrapper_mode'])
            for name, target in SYSTEM['private_links'].items():
                (mnt / target).mkdir(parents=True, exist_ok=True)
                if not (mnt / name).is_symlink():
                    os.symlink(target, mnt / name)
            _extract_overlay(overlay_tar, mnt)


def _stage_data_root(disk, os_image, overlay_tar, seed_user, seed_templates, premounted_uuids):
    with _mount_workspace(prefix='muyu-data-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            template = os_mnt / 'System/Library/Templates/Data'
            if not (template / 'private/var').is_dir():
                raise RuntimeError(f'{os_image}: missing {template}/private/var')
            for rel in DATA_TEMPLATE_PATHS:
                if (template / rel).is_dir():
                    _copy_tar(template, mnt, rel, excludes=SYSTEM['data_copy'])
                else:
                    (mnt / rel).mkdir(parents=True, exist_ok=True)
            for rel in SYSTEM['data_copy']:
                if (template / rel).exists() or (template / rel).is_symlink():
                    dest = mnt / rel
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    if not dest.is_symlink():
                        os.symlink(f'/{SYSTEM["data_root"]}/{rel}', dest)
            for sub in ('tmp', 'log', 'run', 'vm', 'folders', 'db/dslocal/nodes/Default'):
                (mnt / 'private/var' / sub).mkdir(parents=True, exist_ok=True)
            (mnt / 'private/tmp').mkdir(parents=True, exist_ok=True)
            for sticky in ('private/var/tmp', 'private/tmp', 'Volumes'):
                os.chmod(mnt / sticky, 0o1777)
            cryptex_link = mnt / 'System/Cryptexes'
            cryptex_link.parent.mkdir(parents=True, exist_ok=True)
            if not cryptex_link.is_symlink():
                os.symlink('/System/Cryptexes', cryptex_link)
            fstab = mnt / 'private/etc/fstab'
            if premounted_uuids and not fstab.exists():
                fstab.parent.mkdir(parents=True, exist_ok=True)
                fstab.write_text(
                    ''.join(f'UUID={u} none apfs ro,noauto 0 0\n' for u in premounted_uuids),
                    encoding='ascii',
                )
                os.chmod(fstab, 0o644)
            if seed_user:
                home = mnt / 'Users' / seed_user
                (home / 'Library/Preferences').mkdir(parents=True, exist_ok=True)
                localized = 'English.lproj'
                for part in seed_templates:
                    if (template / 'Library/User Template' / part).is_dir():
                        localized = part
                        break
                for part in ('Non_localized', localized):
                    src = template / 'Library/User Template' / part
                    if src.is_dir():
                        _copy_tar(src, home, '.')
            _extract_overlay(overlay_tar, mnt)
            if seed_user:
                home = mnt / 'Users' / seed_user
                _run(['chown', '-R', '501:20', str(home)])
                os.chmod(home, 0o750)


def _stage_project_root(disk, overlay_tar):
    with _mount_workspace(prefix='muyu-proj-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=False) as mnt:
            _extract_overlay(overlay_tar, mnt)


def _helper_command(subcommand, *args):
    cmd = [sys.executable, '-I', str(Path(__file__).resolve()), subcommand, *(str(a) for a in args)]
    return ['sudo', *cmd] if os.geteuid() != 0 else cmd


def _run_privileged(subcommand, *args, log_path=None):
    cmd = _helper_command(subcommand, *args)
    if log_path is not None:
        with Path(log_path).open('wb') as log:
            proc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT)
        if proc.returncode:
            tail = '\n'.join(Path(log_path).read_text(errors='replace').splitlines()[-30:])
            raise RuntimeError(f'apfs_macos {subcommand} failed ({proc.returncode}); see {log_path}\n{tail}')
    else:
        _run(cmd)


def stage_cryptex(disk, sys_cryptex, app_cryptex, log_path):
    _run_privileged('cryptex', disk, sys_cryptex, app_cryptex, log_path=log_path)


def _verify_system_root(disk, os_image, overlay_tar):
    with _mount_workspace(prefix='muyu-sys-verify-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=True) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            _verify_overlay(overlay_tar, mnt)
            copied = mnt / SYSTEM['stock_mount']
            original = os_mnt / SYSTEM['mount']
            if not filecmp.cmp(copied, original, shallow=False):
                raise RuntimeError('verify: sbin/mount.real differs from OS sbin/mount')
            if (copied.lstat().st_flags ^ original.lstat().st_flags) & ARCHIVE['flags_mask']:
                raise RuntimeError(f'verify: {copied} has different APFS protection or visibility flags than {original}')
            for exe in SYSTEM['wrappers']:
                if not os.access(mnt / exe, os.X_OK):
                    raise RuntimeError(f'verify: {exe} is not executable')
            for name, target in SYSTEM['private_links'].items():
                if os.readlink(mnt / name) != target:
                    raise RuntimeError(f'verify: {name} symlink differs')
            if os.readlink(mnt / LAYOUT['cryptex']['os_link']) != LAYOUT['cryptex']['os_target']:
                raise RuntimeError('verify: System/Volumes/Preboot/Cryptexes/OS symlink differs')
            if not (mnt / 'System/Library/dyld/dyld_shared_cache_arm64e').is_file():
                raise RuntimeError('verify: missing dyld_shared_cache_arm64e')


def _verify_data_root(disk, overlay_tar):
    with _mount_workspace(prefix='muyu-data-verify-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=True) as mnt:
            _verify_overlay(overlay_tar, mnt)
            if not (mnt / 'private/var/db/dslocal/nodes/Default/users').is_dir():
                raise RuntimeError('verify: missing dslocal users directory')


def _verify_project_root(disk, overlay_tar, mounts_file):
    with _mount_workspace(prefix='muyu-proj-verify-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=True) as mnt:
            _verify_overlay(overlay_tar, mnt)
            if not (mnt / mounts_file).is_file():
                raise RuntimeError(f'verify: missing {mounts_file}')


def stage_system(disk, os_image, overlay_tar, log_path):
    _run_privileged('system', disk, os_image, overlay_tar, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-system', disk, os_image, overlay_tar,
                    log_path=Path(log_path).with_name('SystemOS-verify.log'))


def stage_data(disk, os_image, overlay_tar, settings, log_path):
    sys.path.insert(0, str(HERE))
    import seed_settings as seed
    board = tomllib.loads((HERE.parent / 'boards/muyu/board.toml').read_text())
    premounted = [
        board['payload']['adt']['root_match_volume_uuid'],
        board['adt']['chosen']['string']['owner-systemos-uuid'],
    ]
    meta = json.dumps({
        'seed_user': settings.get('user', ''),
        'seed_templates': seed.user_templates(settings),
        'premounted_uuids': premounted,
    })
    _run_privileged('data', disk, os_image, overlay_tar, meta, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-data', disk, overlay_tar,
                    log_path=Path(log_path).with_name('Data-verify.log'))


def stage_project(disk, overlay_tar, mounts_file, log_path):
    _run_privileged('project', disk, overlay_tar, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-project', disk, overlay_tar, mounts_file,
                    log_path=Path(log_path).with_name('Project-verify.log'))


def _rewrite_inventory_prefix(raw_path, dest_path, strip_prefix):
    """Rewrite MACHINV1 record paths by stripping strip_prefix so paths match /image/<label>/..."""
    prefix_bytes = strip_prefix.encode('utf-8', 'surrogateescape')
    with Path(raw_path).open('rb') as src, Path(dest_path).open('wb') as dst:
        magic = src.read(8)
        if magic != b'MACHINV1':
            raise ValueError(f'{raw_path}: incomplete Mach-O inventory')
        dst.write(magic)
        while True:
            hdr = src.read(20)
            if len(hdr) != 20:
                raise ValueError(f'{raw_path}: truncated inventory')
            length, cpu, sub, kind, size = struct.unpack('<5I', hdr)
            if not length:
                dst.write(hdr)
                break
            name = src.read(length)
            blob = src.read(size)
            if len(name) != length or len(blob) != size:
                raise ValueError(f'{raw_path}: truncated inventory record')
            if name.startswith(prefix_bytes):
                name = name[len(prefix_bytes):]
            dst.write(struct.pack('<5I', len(name), cpu, sub, kind, size))
            dst.write(name)
            dst.write(blob)


def _scan_volume(image, section, label):
    # Only the repository scanner runs here. Its executable stays in the helper's
    # private directory; stdout and stderr were opened by the invoking user.
    with _mount_workspace(prefix='muyu-scan-') as work:
        scanner = work / 'macho-inventory'
        with _cleanup(scanner.unlink, True):
            _run(['/usr/bin/cc', '-O2', HERE / 'macho_inventory.c', '-o', scanner],
                 cwd=work, env={'PATH': '/usr/bin:/bin', 'TMPDIR': str(work)})
            parent = work / 'image'
            parent.mkdir()
            with _cleanup(parent.rmdir), mount_apfs_image(image, parent / label, section=section):
                _run([scanner, './image/' + label], cwd=work, stdout=sys.stdout)


def _load_packed_ramdisk_limits():
    if str(HERE) not in sys.path:
        sys.path.insert(0, str(HERE))
    import packed_ramdisk
    return packed_ramdisk.PAGE, packed_ramdisk.MAX_INPUT, DBRDISK1_MAX_EXTENTS


def _special_kind(mode):
    if stat.S_ISFIFO(mode):
        return 'fifo'
    if stat.S_ISSOCK(mode):
        return 'socket'
    if stat.S_ISCHR(mode):
        return 'char'
    if stat.S_ISBLK(mode):
        return 'block'
    return 'other'


def measure_library_apple(
    source,
    *,
    base_packed_bytes=0,
    base_extents=0,
    max_ents=MLA_MAX_ENTS,
    max_names_bytes=MLA_NAMES_SZ,
    max_packed_bytes=None,
    max_extents=None,
):
    """Read-only evaluation helper for a template Library/Apple tree.

    This helper is strictly off-path and never modifies default staging,
    symlink creation, or SHNGSEED2 seedIdentity computation. It walks `source`
    without following symlinks, counts entries and special files, estimates
    uncompressed 4 KiB-aligned payload growth against DBRDISK1 limits, and
    checks the MLA_MAX_ENTS / MLA_NAMES_SZ limits from UniXNU 6ee8c56.
    """
    page, default_max_packed, default_max_extents = _load_packed_ramdisk_limits()
    if max_packed_bytes is None:
        max_packed_bytes = default_max_packed
    if max_extents is None:
        max_extents = default_max_extents
    for name, value in (
        ('base_packed_bytes', base_packed_bytes),
        ('base_extents', base_extents),
        ('max_ents', max_ents),
        ('max_names_bytes', max_names_bytes),
        ('max_packed_bytes', max_packed_bytes),
        ('max_extents', max_extents),
    ):
        if value < 0:
            raise ValueError(f'{name} must be non-negative, got {value}')

    root = Path(source)
    root_st = root.lstat()
    if not stat.S_ISDIR(root_st.st_mode):
        raise ValueError(f'{root}: expected a real directory (not a symlink or non-directory)')

    archive_mask = ARCHIVE['flags_mask']
    file_count = 0
    nonempty_file_count = 0
    dir_count = 0
    symlink_count = 0
    special_count = 0
    special_types = {}
    special_samples = []
    regular_bytes = 0
    unique_regular_bytes = 0
    hardlink_extra_entries = 0
    allocated_4k_bytes = 0
    disk_bytes = 0
    symlink_target_bytes = 0
    compressed_file_count = 0
    restricted_count = 0
    archive_flagged_count = 0
    max_path_bytes = 0
    max_name_bytes = 0
    total_name_bytes = 0
    total_basename_bytes = 0
    seen_inodes = set()

    stack = [(root, '')]
    while stack:
        current, rel_prefix = stack.pop()
        with os.scandir(current) as it:
            entries = sorted(it, key=lambda e: os.fsencode(e.name))
        for entry in entries:
            entry_path = Path(entry.path)
            st = entry.stat(follow_symlinks=False)
            name_bytes = os.fsencode(entry.name)
            rel = f'{rel_prefix}/{entry.name}' if rel_prefix else entry.name
            rel_bytes = os.fsencode(rel)
            if len(name_bytes) > max_name_bytes:
                max_name_bytes = len(name_bytes)
            if len(rel_bytes) > max_path_bytes:
                max_path_bytes = len(rel_bytes)
            total_name_bytes += len(rel_bytes) + 1
            total_basename_bytes += len(name_bytes) + 1

            flags = getattr(st, 'st_flags', 0)
            if flags & SF_RESTRICTED:
                restricted_count += 1
            if flags & archive_mask:
                archive_flagged_count += 1

            if stat.S_ISDIR(st.st_mode):
                dir_count += 1
                stack.append((entry_path, rel))
            elif stat.S_ISREG(st.st_mode):
                file_count += 1
                size = st.st_size
                regular_bytes += size
                inode_key = (st.st_dev, st.st_ino)
                if inode_key in seen_inodes:
                    hardlink_extra_entries += 1
                else:
                    seen_inodes.add(inode_key)
                    unique_regular_bytes += size
                if size > 0:
                    nonempty_file_count += 1
                    allocated_4k_bytes += ((size + page - 1) // page) * page
                disk_bytes += getattr(st, 'st_blocks', 0) * 512
                if flags & UF_COMPRESSED:
                    compressed_file_count += 1
            elif stat.S_ISLNK(st.st_mode):
                symlink_count += 1
                symlink_target_bytes += len(os.fsencode(os.readlink(entry_path)))
            else:
                special_count += 1
                kind = _special_kind(st.st_mode)
                special_types[kind] = special_types.get(kind, 0) + 1
                if len(special_samples) < _SPECIAL_SAMPLE_LIMIT:
                    special_samples.append(rel)

    entry_count = file_count + dir_count + symlink_count + special_count
    header_overhead = 0 if base_packed_bytes > 0 else DBRDISK1_HEADER_BYTES
    estimated_added_extents = nonempty_file_count
    estimated_packed_bytes_min = (
        base_packed_bytes
        + (header_overhead + DBRDISK1_EXTENT_ENTRY_BYTES + allocated_4k_bytes if allocated_4k_bytes > 0 else 0)
    )
    estimated_packed_bytes_upper = (
        base_packed_bytes
        + header_overhead
        + DBRDISK1_EXTENT_ENTRY_BYTES * estimated_added_extents
        + allocated_4k_bytes
    )
    projected_extents = base_extents + estimated_added_extents

    exceeds_dbrd_bytes = regular_bytes > max_packed_bytes or estimated_packed_bytes_upper > max_packed_bytes
    exceeds_dbrd_extents = projected_extents > max_extents
    exceeds_mla_ents = entry_count > max_ents
    exceeds_mla_names = total_name_bytes > max_names_bytes
    fits_dbrd_budget = not (exceeds_dbrd_bytes or exceeds_dbrd_extents)
    fits_mla_limits = not (exceeds_mla_ents or exceeds_mla_names)
    has_special_files = special_count > 0

    return {
        'source': str(root),
        'materialize_default': LIBRARY_APPLE_MATERIALIZE_DEFAULT,
        'entry_count': entry_count,
        'file_count': file_count,
        'nonempty_file_count': nonempty_file_count,
        'dir_count': dir_count,
        'symlink_count': symlink_count,
        'special_count': special_count,
        'special_types': dict(sorted(special_types.items())),
        'special_samples': special_samples,
        'regular_bytes': regular_bytes,
        'unique_regular_bytes': unique_regular_bytes,
        'hardlink_extra_entries': hardlink_extra_entries,
        'allocated_4k_bytes': allocated_4k_bytes,
        'disk_bytes': disk_bytes,
        'symlink_target_bytes': symlink_target_bytes,
        'compressed_file_count': compressed_file_count,
        'restricted_count': restricted_count,
        'archive_flagged_count': archive_flagged_count,
        'max_path_bytes': max_path_bytes,
        'max_name_bytes': max_name_bytes,
        'total_name_bytes': total_name_bytes,
        'total_basename_bytes': total_basename_bytes,
        'base_packed_bytes': base_packed_bytes,
        'base_extents': base_extents,
        'estimated_added_extents': estimated_added_extents,
        'estimated_packed_bytes_min': estimated_packed_bytes_min,
        'estimated_packed_bytes_upper': estimated_packed_bytes_upper,
        'projected_extents': projected_extents,
        'limits': {
            'dbrd_page_bytes': page,
            'dbrd_max_packed_bytes': max_packed_bytes,
            'dbrd_max_extents': max_extents,
            'mla_max_ents': max_ents,
            'mla_names_sz': max_names_bytes,
        },
        'exceeds_dbrd_bytes': exceeds_dbrd_bytes,
        'exceeds_dbrd_extents': exceeds_dbrd_extents,
        'exceeds_mla_ents': exceeds_mla_ents,
        'exceeds_mla_names': exceeds_mla_names,
        'fits_dbrd_budget': fits_dbrd_budget,
        'fits_mla_limits': fits_mla_limits,
        'has_special_files': has_special_files,
        'eligible_for_evaluation': fits_dbrd_budget and fits_mla_limits and not has_special_files,
        'extent_estimate_note': (
            'estimated_added_extents counts one extent per non-empty regular file '
            'and excludes APFS metadata or fragmentation overhead.'
        ),
        'seed_identity_warning': LIBRARY_APPLE_SEED_IDENTITY_WARNING,
    }


def scan_images(targets, outputs, log_path):
    with Path(log_path).open('wb') as log, tempfile.TemporaryDirectory() as tmp:
        raw = Path(tmp) / 'inventory'
        for (image, section, label), destination in zip(targets, outputs, strict=True):
            command = _helper_command('scan', image, label, *(section or ()))
            with raw.open('wb') as out:
                _run(command, stdout=out, stderr=log)
            _rewrite_inventory_prefix(raw, destination, '.')


def main():
    if os.geteuid() == 0:
        os.environ['PATH'] = '/usr/bin:/bin:/usr/sbin:/sbin'
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='cmd', required=True)

    p_cryptex = sub.add_parser('cryptex')
    p_cryptex.add_argument('disk', type=Path)
    p_cryptex.add_argument('sys_cryptex', type=Path)
    p_cryptex.add_argument('app_cryptex', type=Path)

    p_sys = sub.add_parser('system')
    p_sys.add_argument('disk', type=Path)
    p_sys.add_argument('os_image', type=Path)
    p_sys.add_argument('overlay_tar', type=Path)

    p_data = sub.add_parser('data')
    p_data.add_argument('disk', type=Path)
    p_data.add_argument('os_image', type=Path)
    p_data.add_argument('overlay_tar', type=Path)
    p_data.add_argument('meta_json')

    p_proj = sub.add_parser('project')
    p_proj.add_argument('disk', type=Path)
    p_proj.add_argument('overlay_tar', type=Path)

    p_vsys = sub.add_parser('verify-system')
    p_vsys.add_argument('disk', type=Path)
    p_vsys.add_argument('os_image', type=Path)
    p_vsys.add_argument('overlay_tar', type=Path)

    p_vdata = sub.add_parser('verify-data')
    p_vdata.add_argument('disk', type=Path)
    p_vdata.add_argument('overlay_tar', type=Path)

    p_vproj = sub.add_parser('verify-project')
    p_vproj.add_argument('disk', type=Path)
    p_vproj.add_argument('overlay_tar', type=Path)
    p_vproj.add_argument('mounts_file')

    p_scan = sub.add_parser('scan')
    p_scan.add_argument('image', type=Path)
    p_scan.add_argument('label', choices=('OS', 'SystemOS', 'Data', 'Project'))
    p_scan.add_argument('section', type=int, nargs='*')

    p_prefs = sub.add_parser('prefs')
    p_prefs.add_argument('os_image', type=Path)

    p_measure = sub.add_parser(
        'measure-library-apple',
        help='Read-only budget evaluation for a template Library/Apple directory (default staging stays symlinked).',
    )
    p_measure.add_argument('source', type=Path)
    p_measure.add_argument('--base-packed-bytes', type=int, default=0)
    p_measure.add_argument('--base-extents', type=int, default=0)
    p_measure.add_argument('--fail-on-exceed', action='store_true')
    args = parser.parse_args()
    if args.cmd == 'cryptex':
        _stage_cryptex_root(args.disk, args.sys_cryptex, args.app_cryptex)
    elif args.cmd == 'system':
        _stage_system_root(args.disk, args.os_image, args.overlay_tar)
    elif args.cmd == 'data':
        meta = json.loads(args.meta_json)
        _stage_data_root(args.disk, args.os_image, args.overlay_tar,
                         meta['seed_user'], meta['seed_templates'], meta['premounted_uuids'])
    elif args.cmd == 'project':
        _stage_project_root(args.disk, args.overlay_tar)
    elif args.cmd == 'verify-system':
        _verify_system_root(args.disk, args.os_image, args.overlay_tar)
    elif args.cmd == 'verify-data':
        _verify_data_root(args.disk, args.overlay_tar)
    elif args.cmd == 'verify-project':
        _verify_project_root(args.disk, args.overlay_tar, args.mounts_file)
    elif args.cmd == 'scan':
        _scan_volume(args.image, args.section or None, args.label)
    elif args.cmd == 'prefs':
        raw = _read_original_settings(args.os_image)
        encoded = {k: base64.b64encode(v).decode('ascii') for k, v in raw.items()}
        print(json.dumps(encoded))
    elif args.cmd == 'measure-library-apple':
        report = measure_library_apple(
            args.source,
            base_packed_bytes=args.base_packed_bytes,
            base_extents=args.base_extents,
        )
        print(json.dumps(report, indent=2, sort_keys=True))
        if args.fail_on_exceed and not report['eligible_for_evaluation']:
            sys.exit(2)


if __name__ == '__main__':
    main()
