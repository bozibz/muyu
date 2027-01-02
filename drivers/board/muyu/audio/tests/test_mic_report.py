#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the production worker's synthetic output and locally generated WAVs."""
from pathlib import Path
import struct
import sys
import tempfile
import wave

from mic_report import isolation, report, separation


def write_wav(path, pattern):
    with wave.open(str(path), 'wb') as f:
        f.setparams((2, 2, 48000, 0, 'NONE', 'not compressed'))
        f.writeframes(b''.join(struct.pack('<hh', *row) for row in pattern) * (96000 // len(pattern)))


def main(log):
    raw = log.read_text()
    d = report(log)
    assert not d['issues'] and (d['stereo_frames'], d['samples']) == (96720, 193440)
    assert int(d['right']['rms']) == 26
    assert d['left']['nonzero'] == d['right']['nonzero'] == 96720
    assert -1 < d['correlation'] < 0
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'worker.log'
        for bad in (raw + raw, raw.replace('complete=1', 'complete=0'),
                    raw.replace('samples=193440', 'samples=96720'),
                    raw.replace('ch=R epoch=1', 'ch=R epoch=2'),
                    raw.replace('graphUndo=0 epoch=1', 'graphUndo=0 epoch=2'),
                    raw.replace('stamp=5002000', 'stamp=5002001', 1),
                    raw.replace('signal=different', 'signal=identical'),
                    raw.replace('product=-16143840', 'product=999999999999'),
                    raw.replace(' ch=L ', ' missing '), raw.replace('clipped=0', 'clipped=-2')):
            path.write_text(bad)
            try:
                report(path)
            except (KeyError, ValueError):
                continue
            raise AssertionError('bad report accepted')
        path = Path(tmp) / 'test.wav'
        for a, b, issue in ((0, 0, 'left-silent'), (90, 0, 'right-silent'),
                            (10, 10, 'identical'), (900, -900, 'linearly-dependent'),
                            (32767, 5, 'left-clipped')):
            write_wav(path, [(a, b), (-a, -b)])
            assert issue in report(path)['issues']
        write_wav(path, [(300, 30), (-300, 30), (300, -30), (-300, -30)])
        left = report(path)
        write_wav(path, [(30, 300), (30, -300), (-30, 300), (-30, -300)])
        right = report(path)
        assert not left['issues'] and left['correlation'] == 0
        assert separation(left, right, 19)['meets_margin']
        assert not separation(left, right, 21)['meets_margin']
        assert not separation(right, left, 5)['meets_margin']
        path.write_bytes(path.read_bytes()[:-4])
        try:
            report(path)
        except ValueError:
            pass
        else:
            raise AssertionError('truncated WAV accepted')
    print('mic_report: worker log, mixed epochs, clipped, mono, copied, inverted and labelled L/R WAVs passed')


def test_routing(log):
    d = isolation(log)
    assert d['route_confirmed'] and d['ac_rms'] == {'both': (1024, 950), 'amic1': (1024, 0), 'amic5': (0, 950)}
    assert len(d['transport']) == 3 and all(t['first'] == 960 and t['initial'] == 4 for t in d['transport'])
    raw = log.read_text()
    with tempfile.TemporaryDirectory() as tmp:
        test = Path(tmp)/'isolation.log'
        older = '\n'.join(line for line in raw.splitlines() if 'muyu mic-transport:' not in line)
        test.write_text(older)
        assert isolation(test)['route_confirmed'] and isolation(test)['transport'] == []
        for a, b in [('pass=1', 'pass=2'), ('epoch=5', 'epoch=3'), ('valid=1', 'valid=0'),
                     ('mic-transport: pass=1', 'unavailable'), ('initial=4', 'initial=5'),
                     ('first=960', 'first=576'), ('firstShort=0', 'firstShort=171'),
                     ('shortBytes=0', 'shortBytes=576'), ('stale=0', 'stale=1'),
                     ('bytes=386880', 'bytes=386496'), ('returned=403 bytes', 'returned=402 bytes'),
                     ('complete=1 stamp=', 'complete=1 stamp=8'),
                     ('stamp=7283000', 'stamp=5002000'), ('result=1', 'result=2'),
                     ('acL=1024 acR=0', 'acL=0 acR=0'), ('windows=3', 'windows=2')]:
            assert a in raw
            test.write_text(raw.replace(a, b))
            try:
                isolation(test)
            except (KeyError, ValueError):
                continue
            raise AssertionError('invalid isolation accepted: ' + a)
    print('mic isolation: transfer receipts, legacy worker fixture and rejection scenarios passed')


if __name__ == '__main__':
    main(Path(sys.argv[1]))
    if len(sys.argv) > 2:
        test_routing(Path(sys.argv[2]))
