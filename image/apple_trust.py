# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Apple-only DarwinBoot sidecar from the pinned IPSW trust caches."""
import argparse
import hashlib
import struct
import tomllib
from pathlib import Path


def field(blob, at, tag):
    if at + 2 > len(blob) or blob[at] != tag:
        raise ValueError('unexpected DER field')
    size = blob[at + 1]
    at += 2
    if size >= 128:
        count = size - 128
        if not 1 <= count <= 4 or at + count > len(blob):
            raise ValueError('invalid DER length')
        size = int.from_bytes(blob[at:at + count], 'big')
        at += count
    if at + size > len(blob):
        raise ValueError('truncated DER field')
    return blob[at:at + size], at + size


def apple_bundle(cache, members):
    modules = []
    kinds = {'StaticTrustCache': b'trst', 'Cryptex1,SystemTrustCache': b'trcs', 'Cryptex1,AppTrustCache': b'trca'}
    for name, expected in kinds.items():
        pin, = (m for m in members if m['component'] == name)
        raw = (cache / pin['file']).read_bytes()
        if hashlib.sha256(raw).hexdigest() != pin['sha256']:
            raise ValueError(f'{name}: digest mismatch')
        seq, end = field(raw, 0, 0x30)
        magic, pos = field(seq, 0, 0x16)
        kind, pos = field(seq, pos, 0x16)
        _, pos = field(seq, pos, 0x16)
        data, _ = field(seq, pos, 4)
        if end != len(raw) or (magic, kind) != (b'IM4P', expected):
            raise ValueError(f'{name}: invalid IM4P')
        version, _, count = struct.unpack_from('<I16sI', data)
        if version != 2 or len(data) != 24 + count * 24:
            raise ValueError(f'{name}: invalid trust cache')
        print(f'{name}: {count} entries')
        modules.append(data)
    a, b, _ = map(len, modules)
    return struct.pack('<4I', 3, 16, 16+a, 16+a+b) + b''.join(modules)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cache', type=Path, help='directory named for the IPSW build')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    lock = Path(__file__).resolve().parents[1] / 'pins/apple.lock.toml'
    members = tomllib.loads(lock.read_text())['member']
    bundle = apple_bundle(args.cache, [m for m in members if m['source'] == args.cache.name])
    with args.output.open('xb') as output:
        output.write(bundle)
    print(hashlib.sha256(bundle).hexdigest())
