# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install a root image on its designated GPT partition, then verify every written byte."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess

APFS = '7c3457ef-0000-11aa-aa11-00306543ecac'
BLOCK = 8 << 20


def partition_ok(entry):
    return entry.get('type', '').lower() == APFS and entry.get('name') == 'macos_root'


def check_target(fd):
    st = os.fstat(fd)
    if not stat.S_ISBLK(st.st_mode):
        raise ValueError('target must be a block partition')
    major, minor = os.major(st.st_rdev), os.minor(st.st_rdev)
    sys = Path(f'/sys/dev/block/{major}:{minor}').resolve(strict=True)
    if not (sys / 'partition').is_file():
        raise ValueError('target must be a partition')
    parent = Path('/dev/block') / (sys.parent / 'dev').read_text().strip()
    table = json.loads(subprocess.check_output(['sfdisk', '--json', parent]))['partitiontable']
    if table['label'] != 'gpt' or table['unit'] != 'sectors':
        raise ValueError('expected a GPT partition table')
    entry, = (e for e in table['partitions'] if os.stat(e['node']).st_rdev == st.st_rdev)
    if not partition_ok(entry):
        raise ValueError('refusing partition: expected GPT Apple APFS and macos_root')
    for key in ('start', 'size'):
        if entry[key] * table['sectorsize'] != int((sys / key).read_text()) * 512:
            raise ValueError('kernel and on-disk partition geometry disagree')
    return entry['size'] * table['sectorsize']


def install(image, target, expected):
    with image.open('rb') as source:
        st = os.fstat(source.fileno())
        if not stat.S_ISREG(st.st_mode) or st.st_size == 0 or st.st_size % 4096:
            raise ValueError('expected a nonempty, aligned regular image')
        if source.read(8) != b'SHNGROOT':
            raise ValueError('missing root manifest')
        source.seek(0)
        if hashlib.file_digest(source, 'sha256').hexdigest() != expected:
            raise ValueError('image digest mismatch')
        source.seek(0)
        fd = os.open(target, os.O_RDWR | os.O_EXCL)
        with os.fdopen(fd, 'r+b', buffering=0) as disk:
            if check_target(fd) < st.st_size:
                raise ValueError('partition is too small')
            remaining = st.st_size
            while remaining:
                buf = source.read(min(BLOCK, remaining))
                if not buf or disk.write(buf) != len(buf):
                    raise OSError('short image read or partition write')
                remaining -= len(buf)
            os.fsync(fd)
            os.posix_fadvise(fd, 0, st.st_size, os.POSIX_FADV_DONTNEED)
            disk.seek(0)
            remaining = st.st_size
            digest = hashlib.sha256()
            while remaining:
                buf = disk.read(min(BLOCK, remaining))
                if not buf:
                    raise OSError('short readback')
                digest.update(buf)
                remaining -= len(buf)
            if digest.hexdigest() != expected:
                raise OSError('partition readback digest mismatch')
            print(f'{st.st_size} bytes verified: {expected}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('partition', type=Path)
    parser.add_argument('sha256')
    args = parser.parse_args()
    install(args.image, args.partition, args.sha256)
