#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check MPN2 parsing and redaction with an independently serialized synthetic fixture."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def fixture():
    frame = bytearray(5417)
    frame[1], frame[66], frame[321] = 7, 0xa1, 0xa2
    struct.pack_into('<HHHHIHHI', frame, 257, 0, 1, 0x892b, 0, 0x509, 0x76d4, 0, 0xfffffaf6)
    frame[257 + 24], frame[257 + 56] = 17, 29
    body = struct.pack('<QIHBBBBBBHBBQII', 42, len(frame), 0x1234, 1, 0, 1, 1,
                       64, 0, 1, 17, 29, 11, 6, 0) + frame[257:321] + frame
    check = 2166136261
    for byte in body:
        check = ((check ^ byte) * 16777619) & 0xffffffff
    return b'MPN2' + struct.pack('<I', check) + body


def main(exe):
    def run(path, *args, code=0):
        result = subprocess.run([exe, str(path), *args], text=True, capture_output=True)
        if result.returncode != code:
            raise RuntimeError(f'expected {code}, got {result.returncode}: {result.stderr}')
        return result.stdout

    with tempfile.TemporaryDirectory() as scratch:
        src = Path(scratch, 'sample')
        with os.fdopen(os.open(src, os.O_CREAT | os.O_WRONLY | os.O_EXCL, 0o600), 'wb') as f:
            f.write(fixture())
        text = run(src)
        assert 'frames=1' in text and not any(key in text for key in ('hdr=', 'pay=', 'event='))
        raw = run(src, '--raw')
        assert 'pay=a2' in raw and 'event=07' in raw and 'a1' in raw.split('event=')[1]
        link = src.with_suffix('.link')
        link.symlink_to(src)
        assert not run(link, '--raw', code=2)
        src.chmod(0o640)
        assert not run(src, '--raw', code=2)
        src.chmod(0o600)
        src.write_bytes(fixture()[:-1])
        assert not run(src, '--raw', code=1)
        src.write_bytes(b'MPN1' + fixture()[4:])
        assert not run(src, code=1)
    print('MPN2 file replay: summary redacted, explicit raw only, permissions and truncation PASS')


if __name__ == '__main__':
    main(sys.argv[1])
