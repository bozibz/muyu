# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble the two APFS windows and their little-endian SHNGROOT v1 manifest."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import tomllib

MIB = 1 << 20


def assemble(os_image, systemos, outdir):
    lock = Path(__file__).resolve().parents[1] / 'pins/apple.lock.toml'
    version = tomllib.loads((lock.parent / 'kernel-build.lock.toml').read_text())['desktop_collection']['build']
    pin, = (m for m in tomllib.loads(lock.read_text())['member'] if m['component'] == 'OS' and m['source'] == version)
    entries = []
    cursor = MIB
    header = bytearray(4096)
    outdir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=outdir) as tmp:
        image = Path(tmp) / 'root.img'
        with image.open('wb') as dest:
            for name, path in [('OS', os_image), ('SystemOS', systemos)]:
                offset = cursor
                digest = hashlib.sha256()
                dest.seek(offset)
                with path.open('rb') as src:
                    start = src.read(4096)
                    if start[32:36] != b'NXSB':
                        raise ValueError(f'{name}: missing APFS container')
                    src.seek(0)
                    zero = bytes(8 * MIB)
                    while block := src.read(len(zero)):
                        digest.update(block)
                        if block == zero:
                            dest.seek(len(block), 1)
                        else:
                            dest.write(block)
                size = dest.tell() - offset
                if size % 4096 or (name == 'OS' and digest.hexdigest() != pin['plain_sha256']):
                    raise ValueError(f'{name}: invalid window size or digest')
                struct.pack_into('<32sQQII32s40x', header, 24 + 128 * len(entries), name.encode(),
                                 offset, size, 512, 1, digest.digest())
                entries.append(dict(name=name, offset=offset, size=size, sha256=digest.hexdigest()))
                cursor += (size + MIB - 1) // MIB * MIB
            struct.pack_into('<8sIIQ', header, 0, b'SHNGROOT', 1, len(entries), cursor)
            header[-32:] = hashlib.sha256(header[:-32]).digest()
            dest.truncate(cursor)
            dest.seek(0)
            dest.write(header)
        with image.open('rb') as src:
            root_sha = hashlib.file_digest(src, 'sha256').hexdigest()
        record = dict(image_bytes=cursor, image_sha256=root_sha, windows=entries,
                      manifest_sha256=hashlib.sha256(header).hexdigest())
        meta = Path(tmp) / 'root.json'
        meta.write_text(json.dumps(record, indent=2) + '\n')
        image.chmod(0o600)
        image.replace(outdir / image.name)
        meta.replace(outdir / meta.name)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('os_image', 'systemos', 'outdir'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    assemble(args.os_image, args.systemos, args.outdir)
