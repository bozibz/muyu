# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract a Debian .deb archive on hosts without dpkg-deb (e.g. macOS).

A .deb package is a standard GNU/BSD ar archive containing debian-binary,
control.tar.* and data.tar.*. When dpkg-deb is installed (Linux), it is used
directly; otherwise the data.tar.* member is parsed from the ar container and
extracted with tar.
"""
from pathlib import Path
import io
import tarfile
import shutil
import subprocess


def _ar_data_member(path):
    """Return (offset, size, name) of the data.tar.* member in a .deb ar archive."""
    with Path(path).open('rb') as stream:
        if stream.read(8) != b'!<arch>\n':
            raise ValueError(f'{path}: not a Debian ar archive')
        while True:
            header = stream.read(60)
            if not header:
                break
            if len(header) != 60 or header[58:60] != b'`\n':
                raise ValueError(f'{path}: truncated or invalid ar member header')
            name = header[:16].decode('ascii', errors='replace').strip().rstrip('/')
            size = int(header[48:58].decode('ascii').strip())
            if size < 0:
                raise ValueError(f'{path}: negative ar member size')
            offset = stream.tell()
            if name.startswith('data.tar'):
                return offset, size, name
            stream.seek(offset + size + (size & 1))
    raise ValueError(f'{path}: missing data.tar.* member')


def extract(package, destination):
    """Extract the payload of a .deb package into destination."""
    package = Path(package)
    destination = Path(destination)
    destination.mkdir(parents=True, exist_ok=True)
    dpkg_deb = shutil.which('dpkg-deb')
    if dpkg_deb:
        subprocess.run([dpkg_deb, '-x', package, destination], check=True)
        return
    offset, size, name = _ar_data_member(package)
    with package.open('rb') as stream:
        stream.seek(offset)
        payload = stream.read(size)
    if len(payload) != size:
        raise ValueError(f'{package}: truncated {name} member')
    if name == 'data.tar.zst':
        # Inspect names before extraction because tar's path sanitization differs by host.
        names = subprocess.run(['tar', '--zstd', '-tf', '-'], input=payload, check=True,
                               stdout=subprocess.PIPE).stdout.decode('utf-8').splitlines()
        for member in names:
            path = Path(member)
            if path.is_absolute() or '..' in path.parts:
                raise ValueError(f'{package}: unsafe tar path {member!r}')
        subprocess.run(['tar', '--zstd', '--no-same-owner', '--no-same-permissions', '-xf', '-', '-C', destination], input=payload, check=True)
    else:
        with tarfile.open(fileobj=io.BytesIO(payload), mode='r:*') as archive:
            archive.extractall(destination, filter='data')
