# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build SystemOS, the packed Data seed or the packed project image from the pinned raw IPSW members.

Use a separate work directory for each concurrent invocation. An optional TOML recipe
has a [settings] table (user, password, auto_login, accessibility_keyboard,
disable_fskitd, skip_setup, language, locale), plus [[file]] entries with volume ("Data",
"SystemOS" or "Project"), source (regular file, relative to the recipe), path (volume-relative), optional uid,
gid and mode (integer). FSKit uses the system default unless disable_fskitd is
explicitly true. With Setup Assistant skipped, language (default "zh-Hans") and locale
(default "zh_CN" for it, "en_US" for "en"; required for other languages) set the system's and the
account's language and region. Keep recipes containing credentials private.

The project image holds the project's own components. The boot bundle carries it, and at boot
each directory listed in the recipe's project_mounts is shown read-only over the directory of
the same path: System/... of the system, every other of the Data volume. Such a view makes the
whole directory read-only, so list only directories nobody else writes. Every Project file lies
below one of those directories; the image records them in /.project-mounts for the kernel.
"""
import argparse
import io
from pathlib import Path, PurePosixPath
import sys
import tarfile
import tempfile
import tomllib

from apfs_vm import HERE, Tools, job, q, run
from packed_ramdisk import pack
import seed_settings as seed

UUID = {'SystemOS': '8846FE78-2910-4297-AF97-D59BB6F8FC16', 'Data': '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6',
        'Project': '5E1D2B7C-93A4-4F06-8C2E-6B0F4D9A71C3'}
MOUNTS = '.project-mounts'


# File data is copied decompressed. APFS compression and link representation
# stay with the source inode; policy flags and ordinary Apple xattrs travel.
ARCHIVE_OPTIONS = """export TAR_OPTIONS='--xattrs --xattrs-include=trusted.apfs.archive_flags --xattrs-include=osx.* --xattrs-exclude=osx.com.apple.decmpfs --xattrs-exclude=osx.com.apple.fs.symlink --xattrs-exclude=osx.com.apple.fs.firmlink --xattrs-exclude=osx.com.apple.ResourceFork'
"""


def empty(path, size):
    with path.open('xb') as dest:
        dest.truncate(size)


def project_mounts(recipe):
    """The directories the project image provides, validated against its files."""
    mounts = [PurePosixPath(m) for m in recipe.get('project_mounts', [])]
    files = [PurePosixPath(i['path']) for i in recipe.get('file', []) if i['volume'] == 'Project']
    for mount in mounts:
        if mount.is_absolute() or '..' in mount.parts or not mount.parts or len(str(mount)) > 200:
            raise ValueError(f'invalid project mount: {mount}')
        if any(other != mount and other.is_relative_to(mount) for other in mounts):
            raise ValueError(f'project mount contains another: {mount}')
        if not any(file.is_relative_to(mount) and file != mount for file in files):
            raise ValueError(f'project mount without files: {mount}')
    for file in files:
        if not any(file.is_relative_to(mount) for mount in mounts):
            raise ValueError(f'project file outside the project mounts: {file}')
    listing = ''.join(f'{mount}\n' for mount in mounts).encode()
    if len(listing) > 4000:
        raise ValueError('too many project mounts for the kernel to read')
    return listing


def overlay(path, volume, recipe, settings, originals):
    with tarfile.open(path, 'x') as tar:
        has_launchd_overrides = False
        if volume == 'Project':
            listing = project_mounts(recipe)
            entry = tarfile.TarInfo(MOUNTS)
            entry.mode, entry.size = 0o644, len(listing)
            tar.addfile(entry, io.BytesIO(listing))
        for item in recipe.get('file', []):
            if item['volume'] not in UUID:
                raise ValueError('invalid overlay volume')
            if item['volume'] != volume:
                continue
            dest = PurePosixPath(item['path'])
            if dest.is_absolute() or '..' in dest.parts or not dest.parts:
                raise ValueError('expected a relative destination within the volume')
            if 'link' in item:
                entry = tarfile.TarInfo(str(dest))
                entry.type, entry.linkname, entry.mode = tarfile.SYMTYPE, item['link'], 0o755
                tar.addfile(entry)
                continue
            src = recipe['base'] / item['source']
            if not src.is_file():
                raise ValueError(f'expected a regular file: {src}')
            entry = tarfile.TarInfo(str(dest))
            entry.size = src.stat().st_size
            entry.uid, entry.gid = item.get('uid', 0), item.get('gid', 0)
            entry.mode = item.get('mode', src.stat().st_mode & 0o777)
            if volume == 'Data' and str(dest) == seed.DISABLED:
                data = seed.launchd_overrides(settings, src.read_bytes())
                entry.size = len(data)
                tar.addfile(entry, io.BytesIO(data))
                has_launchd_overrides = True
            else:
                with src.open('rb') as file:
                    tar.addfile(entry, file)
        if volume == 'Data':
            for dest, data, mode, uid, gid in seed.files(settings, originals):
                if dest == seed.DISABLED and has_launchd_overrides:
                    continue
                entry = tarfile.TarInfo(dest)
                if mode == seed.SYMLINK:
                    entry.type, entry.linkname, entry.mode, entry.uid, entry.gid = tarfile.SYMTYPE, data.decode(), 0o755, uid, gid
                    tar.addfile(entry)
                    continue
                entry.mode, entry.uid, entry.gid, entry.size = mode, uid, gid, len(data)
                tar.addfile(entry, io.BytesIO(data))


def original_settings(tools, os_image, tmp):
    archive = tmp / 'originals.tar'
    empty(archive, 16 << 20)
    sources = ' '.join(map(q, (seed.USERS, seed.STAFF, seed.ADMIN, seed.LOGIN, seed.DISABLED, seed.SETUP)))
    script = f'''mount -t apfs -o ro /dev/vda /m
cd /m/System/Library/Templates/Data
set --
for path in {sources} {q(seed.TEMPLATE)}/*/{q(seed.GLOBAL)}; do
    if test -e "$path"; then set -- "$@" "$path"; fi
done
test "$#" -gt 0
/usr/bin/tar -cf /dev/vdb "$@"
cd /
umount /m
'''
    job(tools, 'preferences', script, [(os_image, False), (archive, True)], tmp.parent/'preferences.log')
    with tarfile.open(archive) as tar:
        return {e.name: tar.extractfile(e).read() for e in tar if e.isfile()}


def stage(tools, volume, disk, os_image, tmp, recipe):
    work = tmp.parent
    archive = tmp / 'overlay.tar'
    settings = recipe.get('settings', {})
    originals = original_settings(tools, os_image, tmp) if volume == 'Data' else {}
    overlay(archive, volume, recipe, settings, originals)
    scriptfile = 'system-template.sh' if volume == 'SystemOS' else 'data-template.sh'
    script = (HERE / scriptfile).read_text()
    if volume == 'Data':
        script = ('SEED_USER=' + q(settings.get('user', '')) + '\nSEED_TEMPLATES='
                  + q(' '.join(seed.user_templates(settings))) + '\n' + script)
        board = tomllib.loads((HERE.parent / 'boards/muyu/board.toml').read_text())
        root_uuid = board['payload']['adt']['root_match_volume_uuid']
        systemos_uuid = board['adt']['chosen']['string']['owner-systemos-uuid']
        script = 'PREMOUNTED_UUIDS=' + q(root_uuid + ' ' + systemos_uuid) + '\n' + script
    disks = [(disk, True), (os_image, False), (archive, False)]
    job(tools, volume, ARCHIVE_OPTIONS + script, disks, work/f'{volume}.log')
    run([tools.apfsck(), disk])
    verify = '''mount -t apfs -o ro /dev/vda /m
cd /m
ls -ld *
/usr/bin/tar -df /dev/vdc
'''
    if volume == 'SystemOS':
        verify += '''mount -t apfs -o ro /dev/vdb /tmp
cmp sbin/mount.real /tmp/sbin/mount
test -x sbin/mount
test -x sbin/fsck
for name in var etc tmp; do test "$(readlink "$name")" = "private/$name"; done
test "$(readlink System/Volumes/Preboot/Cryptexes/OS)" = /
ls -l sbin/fsck sbin/mount sbin/mount.real var etc tmp
ls System/Volumes/Preboot/Cryptexes/App/System/Applications/
ls -l System/Library/dyld/dyld_shared_cache_arm64e
umount /tmp
'''
    else:
        verify += '''test -d private/var/db/dslocal/nodes/Default/users
ls -l Library/Apple System/Cryptexes
'''
    verify += 'cd /\numount /m\n'
    job(tools, volume+'-verify', verify, [(p, False) for p, _ in disks], work/f'{volume}-verify.log')


def project(tools, disk, tmp, recipe):
    work = tmp.parent
    archive = tmp / 'overlay.tar'
    overlay(archive, 'Project', recipe, {}, {})
    script = '''mount -t apfs -o readwrite /dev/vda /m
cd /m
/usr/bin/tar -xpf /dev/vdb
cd /
umount /m
'''
    disks = [(disk, True), (archive, False)]
    job(tools, 'Project', ARCHIVE_OPTIONS + script, disks, work/'Project.log')
    run([tools.apfsck(), disk])
    verify = f'''mount -t apfs -o ro /dev/vda /m
cd /m
/usr/bin/tar -df /dev/vdb
cat {MOUNTS}
cd /
umount /m
'''
    job(tools, 'Project-verify', verify, [(p, False) for p, _ in disks], work/'Project-verify.log')


def project_size_mib(recipe):
    """Room for the files with a third to spare for APFS metadata, and never below the smallest container mkapfs lays out well."""
    content = sum((recipe['base'] / i['source']).stat().st_size for i in recipe.get('file', []) if i['volume'] == 'Project')
    return max(64, (content * 4 // 3 >> 20) + 32)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('volume', choices=UUID)
    parser.add_argument('cache', type=Path, help='IPSW cache directory named for the build')
    parser.add_argument('work', type=Path)
    parser.add_argument('--recipe', type=Path)
    parser.add_argument('--release', help='installed guest kernel release with matching headers')
    parser.add_argument('--kernel', type=Path, help='readable kernel image for that release')
    parser.add_argument('--size-mib', type=int)
    args = parser.parse_args()
    work = args.work.resolve()
    vol = args.volume
    members = tomllib.loads((HERE.parent/'pins/apple.lock.toml').read_text())['member']
    def image(name):
        member, = (m for m in members if m['component'] == name and m['source'] == args.cache.name)
        file = args.cache / member.get('plain', member['file'])
        return file
    os_image = None if vol == 'Project' else image('OS')
    recipe = tomllib.loads(args.recipe.read_text()) if args.recipe else {}
    if args.recipe:
        recipe['base'] = args.recipe.parent
    macos = sys.platform == 'darwin'
    tools = None if macos else Tools(work, args.release, args.kernel)
    with tempfile.TemporaryDirectory(dir=work) as tmpdir:
        tmp = Path(tmpdir)
        disk = tmp / {'SystemOS': 'systemos.img', 'Data': 'data.img', 'Project': 'project.img'}[vol]
        default_mib = 16384 if vol == 'SystemOS' else project_size_mib(recipe) if vol == 'Project' else 2048
        empty(disk, (args.size_mib or default_mib) << 20)
        if macos:
            import apfs_macos
            apfs_macos.format_volume(disk, vol, UUID[vol])
            if vol == 'SystemOS':
                apfs_macos.stage_cryptex(disk, image('Cryptex1,SystemOS'), image('Cryptex1,AppOS'), work / 'cryptex.log')
            archive = tmp / 'overlay.tar'
            if vol == 'Project':
                overlay(archive, 'Project', recipe, {}, {})
                apfs_macos.stage_project(disk, archive, MOUNTS, work / 'Project.log')
            else:
                settings = recipe.get('settings', {})
                originals = apfs_macos.original_settings(os_image) if vol == 'Data' else {}
                overlay(archive, vol, recipe, settings, originals)
                if vol == 'SystemOS':
                    apfs_macos.stage_system(disk, os_image, archive, work / 'SystemOS.log')
                else:
                    apfs_macos.stage_data(disk, os_image, archive, settings, work / 'Data.log')
        else:
            run([tools.mkapfs(), '-L', vol, '-u', UUID[vol], disk])
            if vol == 'SystemOS':
                disks = [(disk, True), (image('Cryptex1,SystemOS'), False), (image('Cryptex1,AppOS'), False)]
                job(tools, 'cryptex', ARCHIVE_OPTIONS + (HERE/'system-cryptex.sh').read_text(), disks, work/'cryptex.log')
            if vol == 'Project':
                project(tools, disk, tmp, recipe)
            else:
                stage(tools, vol, disk, os_image, tmp, recipe)
        if vol != 'SystemOS':
            packed = tmp / ('scratch-data.img' if vol == 'Data' else 'scratch-project.img')
            print(pack(disk, packed))
            packed.chmod(0o600)
            packed.replace(work / packed.name)
        disk.chmod(0o600)
        disk.replace(work / disk.name)


if __name__ == '__main__':
    main()
