#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic protocol, file-policy and output tests for the offline executable."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

START = 987654321098765
MARKER = b'PRIVATE-TEST-INPUT'


def packet(counter=1, *, pen=True, peak=True, ring=True, hover=False, shape=12, quarter=1):
    h = bytearray(5176)
    struct.pack_into('<H', h, 2, counter)
    h[24] = 4
    h[56] = 29 if pen else 0
    h[71:76] = bytes([shape, 40, 60, 8, quarter])
    struct.pack_into('<H', h, 76, 1200)
    h[80] = int(hover)
    if peak:
        # Two independent lanes and an offset ring. The fourth (finger)
        # quarter and offset/event region never supply position.
        for i, node in enumerate((15 * 12 + 3, 2 * 60 + 20, 16 * 12 + 3, 2 * 60 + 19)):
            if i < 2 or ring:
                struct.pack_into('<h', h, 100 + 960 * i + 2 * node, 2000)
    words = 0x509 if pen else 0x4bf
    checksum = -sum(struct.unpack_from('<%dH' % (words * 2), h, 20)) & 0xffff
    struct.pack_into('<IIII', h, 4, checksum, words, checksum ^ 0xffffffff, words ^ 0xffffffff)
    return b'\0' + MARKER.ljust(256, b'.') + h


def archive(frames, *, controls=False, short_peek=False, changed=False, mixed=False,
            old_fw=False, repeated_time=False):
    output = bytearray()
    previous = 0
    for i, f in enumerate(frames):
        peek = b'' if short_peek and i == 0 else f[257:321]
        if changed and i == len(frames) - 1:
            peek = peek[:2] + bytes([peek[2] ^ 1]) + peek[3:]
        stamp = START + (0 if repeated_time else i * 4172000)
        epoch = 33 + int(mixed and i > 0)
        body = struct.pack('<QIHBBBBBBHBBQII', stamp, len(f), 0x598f, 16 if old_fw else 17, 1,
                           i + 1, len(frames), len(peek), int(controls),
                           int.from_bytes(f[259:261], 'little'), f[281], f[313],
                           START-100, epoch, previous) + peek + f
        previous = 2166136261
        for octet in body:
            previous = ((previous ^ octet) * 16777619) & 0xffffffff
        output += b'MPN2' + struct.pack('<I', previous) + body
    return bytes(output)


def main(exe):
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch, 'sensitive-fixture')
        path.touch(mode=0o600)
        path.chmod(0o600)

        def run(*args, code=0, reason=None):
            proc = subprocess.run([exe, *args], text=True, capture_output=True, timeout=8)
            if proc.returncode != code:
                raise RuntimeError(f'expected exit {code}, got {proc.returncode}')
            report = proc.stdout + proc.stderr
            # Never print input files, bytes, absolute time or hardware identifiers.
            for secret in (path.name, str(START), str(START-100), MARKER.decode(), MARKER.hex(),
                           '598f', 'pid=', 'sequence=', 'counter=', 'epoch=', 'timestamp='):
                assert secret.lower() not in report.lower()
            if '--details' not in args or code:
                for key in (' x=', ' y=', 'tilt_x=', 'tilt_y=', 'elapsed_us=', 'sample='):
                    assert key not in report
            if code:
                assert not proc.stdout
                if reason:
                    assert proc.stderr == f'rejected={reason}\n'
            else:
                assert not proc.stderr
            return proc.stdout

        def sample(fmt, data=None, *, model='M80p', details=False, src=path, **expect):
            if data is not None:
                path.write_bytes(data)
            opts = ['--details'] if details else []
            return run('--model', model, '--file', str(src), '--format', fmt, *opts, **expect)

        assert '--format' in run('--help')
        run(code=2)
        run('--format', 'spi', '--file', str(path), code=2)
        run('--format', 'spi', '--model', 'M80p', '--file', str(path), '--details', '--details', code=2)
        sample('guess', code=2)
        sample('thp', model='1', code=2)
        f = packet()
        raw = [('spi', f), ('thp', f[257:]), ('android', MARKER.ljust(24, b'.') + f[257:])]
        for fmt, data in raw:
            text = sample(fmt, data)
            assert 'firmware=assumed frames=1' in text and 'pen=1 positions=1 tilts=1' in text
            normal = sample(fmt, details=True)
            pro = sample(fmt, details=True, model='P81c')
            assert 'Single-frame estimates' in normal and ' valid=1 x=' in normal
            assert ' tilt_valid=1 tilt_x=' in normal and ' tilt_y=-' in normal
            assert normal != pro
            for bad in (data[:-1], data + b'\0', data * 2):
                sample(fmt, bad, code=1, reason='bad-length')
        sample('spi', f[:5417], code=1, reason='bad-length')
        sample('thp', f, code=1, reason='bad-length')
        sample('android', f[257:], code=1, reason='bad-length')
        for fmt, data in [('spi-short', f[:5417]), ('mpn2', archive([f[:5417]]))]:
            text = sample(fmt, data, details=True)
            assert 'diagnostic_only=1' in text and 'positions=0' in text and 'sample=' not in text
        sample('spi-short', f, code=1, reason='bad-length')
        assert 'non_pen=1 pen=0' in sample('spi', packet(pen=False))
        assert ' valid=0' in sample('spi', packet(peak=False), details=True)
        for missing in (packet(hover=True), packet(ring=False)):
            text = sample('spi', missing, details=True)
            assert 'tilt_valid=0' in text and 'tilt_x=' not in text
        bad = f[:-1] + bytes([f[-1] ^ 1])
        sample('spi', bad, code=1, reason='bad-checksum')
        sample('spi', b'\1'+f[1:], code=1, reason='bad-header')
        sample('spi', packet(shape=11), code=1, reason='bad-shape')
        sample('spi', packet(quarter=5), code=1, reason='bad-quarter')

        frames = [packet((65534+i) & 65535) for i in range(8)]
        window = archive(frames)
        assert 'firmware=matched frames=8' in sample('mpn2', window)
        assert 'elapsed_us=4172' in sample('mpn2', archive(frames[:2], short_peek=True), details=True)
        mixed = [f, packet(2, pen=False)]
        assert 'non_pen=1 pen=1' in sample('mpn2', archive(mixed, controls=True))
        sample('mpn2', archive(mixed), code=1, reason='unexpected-control')
        for data, reason in [
            (archive(frames[:2], changed=True), 'header-changed'),
            (archive(frames[:2], mixed=True), 'mixed-window'),
            (archive([f, packet(2)[:5417]]), 'mixed-window'),
            (archive([f], old_fw=True), 'unsupported-firmware'),
            (archive(frames[:2], repeated_time=True), 'archive-inconsistent'),
            (archive([f, f]), 'archive-inconsistent'),
            (archive([f, packet(2)[:-1] + b'\1']), 'bad-checksum'),
            (window[:-1], 'incomplete-window'),
            (window[:48+64+len(f)], 'incomplete-window'),
            (archive([f]) + b'junk', 'incomplete-window'),
            (b'MPN1' + window[4:], 'bad-archive-header'),
            (window[:-1] + b'\1', 'archive-checksum'),
            (window+b'\0', 'bad-length'),
            (b'', 'bad-length')
        ]:
            sample('mpn2', data, details=True, code=1, reason=reason)
        path.write_bytes(f)
        denied = dict(code=2, reason='private-regular-file-required')
        sample('spi', src=path.parent, **denied)
        alias = path.with_suffix('.link')
        alias.symlink_to(path)
        sample('spi', src=alias, **denied)
        alias.unlink()
        os.link(path, alias)
        sample('spi', **denied)
        alias.unlink()
        os.mkfifo(alias, mode=0o600)
        sample('spi', src=alias, **denied)
        alias.unlink()
        sample('spi', src=alias, **denied)
        for mode in (0o640, 0o604, 0o700):
            path.chmod(mode)
            sample('spi', **denied)
        path.chmod(0o400)
        sample('spi')
    print('O81 offline replay passed for both models, five input formats, window integrity and redaction')


if __name__ == '__main__':
    main(sys.argv[1])
